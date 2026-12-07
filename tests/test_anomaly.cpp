// AnomalyDetector: latches, debouncing, cooldowns and every detector.
//
// All scenarios run on the synthetic 100 Hz grid produced by ct_test::Harness, so
// "N frames" is exactly N * 10 ms of detector time.

#include <cstdint>
#include <cstring>
#include <vector>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "test_support.hpp"

using namespace ct_test;
using namespace chronotrace::proto;
using Catch::Approx;

namespace {

template <typename T, typename V>
void assign(T& dst, V value) noexcept {
  dst = static_cast<T>(value);
}

// ---- GPU throttle-reason helpers (derived from the masks, not hard-coded bit values) ----------------
constexpr std::uint16_t kHwThermalBits =
    static_cast<std::uint16_t>((kGpuThrottleHwThermal | kGpuThrottleHwSlowdown) & kGpuThermalMask);
constexpr std::uint16_t kSoftThermalBits = static_cast<std::uint16_t>(kGpuThermalMask & ~kHwThermalBits);
constexpr std::uint16_t kHwPowerBits = static_cast<std::uint16_t>(kGpuThrottleHwPowerBrake & kGpuPowerMask);
constexpr std::uint16_t kSoftPowerBits = static_cast<std::uint16_t>(kGpuPowerMask & ~kHwPowerBits);

static_assert(kHwThermalBits != 0, "hardware thermal reasons must be part of the thermal mask");
static_assert(kSoftThermalBits != 0, "the thermal mask must contain a software reason");
static_assert(kHwPowerBits != 0, "the hardware power brake must be part of the power mask");
static_assert(kSoftPowerBits != 0, "the power mask must contain a software reason");

[[nodiscard]] constexpr std::uint16_t lowest_bit(std::uint16_t v) noexcept {
  return static_cast<std::uint16_t>(v & static_cast<std::uint16_t>(~v + 1u));
}

constexpr std::uint16_t kSoftThermal = lowest_bit(kSoftThermalBits);
constexpr std::uint16_t kSoftPower = lowest_bit(kSoftPowerBits);
constexpr std::uint16_t kHwThermal = static_cast<std::uint16_t>(kGpuThrottleHwThermal);
constexpr std::uint16_t kHwSlowdown = static_cast<std::uint16_t>(kGpuThrottleHwSlowdown);
constexpr std::uint16_t kHwPowerBrake = static_cast<std::uint16_t>(kGpuThrottleHwPowerBrake);
constexpr std::uint16_t kIdle = static_cast<std::uint16_t>(kGpuThrottleIdle);

struct GpuState {
  std::uint16_t reasons = 0;
  int temp_c = 80;
  int util_pct = 90;
  std::uint32_t power_mw = 200'000;
};

void apply_gpu(TelemetryFrame& f, const GpuState& g) {
  f.flags |= kFrameGpuPowerValid;
  f.flags |= kFrameGpuPresent;
  assign(f.gpu_throttle_flags, g.reasons);
  assign(f.gpu_temp_c, g.temp_c);
  assign(f.gpu_util_pct, g.util_pct);
  assign(f.gpu_power_mw, g.power_mw);
  assign(f.gpu_sm_clock_mhz, 1800);
  assign(f.gpu_core_clock_mhz, 1750);
}

void gpu_run(Harness& h, std::uint64_t frames, const GpuState& g) {
  h.run(frames, [&g](TelemetryFrame& f, std::uint64_t) { apply_gpu(f, g); });
}

// Runs `frames` frames of `g` in a fresh harness and returns the events produced.
[[nodiscard]] std::vector<AnomalyEvent> gpu_events(const GpuState& g, std::uint64_t frames = 20) {
  Harness h;
  gpu_run(h, frames, g);
  return h.events;
}

void cpu_run(Harness& h, std::uint64_t frames, std::uint32_t freq_mhz, double load_pct) {
  h.run(frames, [=](TelemetryFrame& f, std::uint64_t) {
    f.flags |= kFrameCpuFreqValid;
    assign(f.cpu_freq_mhz, freq_mhz);
    f.cpu_total_x100 = x100_from_pct(load_pct);
  });
}

void faults_run(Harness& h, std::uint64_t frames, std::uint32_t per_sec) {
  h.run(frames, [=](TelemetryFrame& f, std::uint64_t) {
    f.flags |= kFrameFaultsValid;
    assign(f.hard_faults_ps, per_sec);
  });
}

void vram_run(Harness& h, std::uint64_t frames, std::uint32_t used_mb, std::uint32_t total_mb = 16'384) {
  h.run(frames, [=](TelemetryFrame& f, std::uint64_t) {
    f.flags |= kFrameGpuPresent;
    assign(f.gpu_vram_total_mb, total_mb);
    assign(f.gpu_vram_used_mb, used_mb);
  });
}

void saturate_core(Harness& h, std::uint64_t frames, std::size_t core, double pct) {
  h.run(frames, [=](TelemetryFrame& f, std::uint64_t) { set_core(f, core, pct); });
}

}  // namespace

// =====================================================================================================
// CPU core saturation + the hysteresis latch
// =====================================================================================================

TEST_CASE("core saturation fires once the debounce window is full", "[anomaly][cpu]") {
  Harness h;
  saturate_core(h, 49, 2, 100.0);
  CHECK(h.events.empty());

  saturate_core(h, 1, 2, 100.0);
  REQUIRE(h.events.size() == 1);
  const AnomalyEvent& e = h.events[0];
  CHECK(e.kind == AnomalyKind::CpuCoreSaturation);
  CHECK(e.severity == Severity::Warning);
  CHECK(e.core_index == 2);
  CHECK(e.duration_ms == 500);
  CHECK(e.event_id == 1);
  CHECK(e.sequence == 49);
  CHECK(e.timestamp_ns == 49 * kPeriodNsU);
  CHECK(e.value == Approx(100.0f).margin(0.5));
  CHECK(e.threshold == Approx(97.0f));
}

TEST_CASE("a saturation episode is a single marker, not one per frame", "[anomaly][cpu]") {
  Harness h;
  saturate_core(h, 500, 0, 100.0);
  CHECK(h.events.size() == 1);
}

TEST_CASE("an interrupted run never reaches the debounce threshold", "[anomaly][cpu]") {
  Harness h;
  saturate_core(h, 49, 1, 100.0);
  saturate_core(h, 1, 1, 0.0);
  saturate_core(h, 49, 1, 100.0);
  CHECK(h.events.empty());
}

TEST_CASE("load just below the trigger never fires", "[anomaly][cpu]") {
  Harness h;
  saturate_core(h, 400, 0, 90.0);
  CHECK(h.events.empty());
}

TEST_CASE("hysteresis: the latch re-arms only after load falls below the clear level", "[anomaly][cpu]") {
  Harness h;
  saturate_core(h, 50, 0, 100.0);
  REQUIRE(h.events.size() == 1);

  // Hovering between the clear level (85 %) and the trigger (97 %) keeps the latch held ...
  saturate_core(h, 100, 0, 90.0);
  saturate_core(h, 100, 0, 100.0);
  CHECK(h.events.size() == 1);

  // ... fully releasing it needs 20 frames below 85 % ...
  saturate_core(h, 19, 0, 10.0);
  saturate_core(h, 100, 0, 100.0);
  CHECK(h.events.size() == 1);  // only 19 clear frames so far: still latched

  saturate_core(h, 20, 0, 10.0);
  CHECK(h.events.size() == 1);

  // ... after which a new 50-frame episode produces a second marker.
  saturate_core(h, 49, 0, 100.0);
  CHECK(h.events.size() == 1);
  saturate_core(h, 1, 0, 100.0);
  REQUIRE(h.events.size() == 2);
  CHECK(h.events[1].event_id == 2);
}

TEST_CASE("different cores latch independently", "[anomaly][cpu]") {
  Harness h;
  h.run(50, [](TelemetryFrame& f, std::uint64_t) {
    set_core(f, 0, 100.0);
    set_core(f, 3, 100.0);
  });
  REQUIRE(h.events.size() == 2);
  CHECK(h.events[0].core_index == 0);
  CHECK(h.events[1].core_index == 3);
}

TEST_CASE("all-core saturation uses the aggregate load and reports kNoCore", "[anomaly][cpu]") {
  Harness h;
  h.run(50, [](TelemetryFrame& f, std::uint64_t) { f.cpu_total_x100 = x100_from_pct(96.0); });
  REQUIRE(h.events.size() == 1);
  const AnomalyEvent& e = h.events[0];
  CHECK(e.kind == AnomalyKind::CpuCoreSaturation);
  CHECK(e.core_index == kNoCore);
  CHECK(e.value == Approx(96.0f).margin(0.05));
  CHECK(e.threshold == Approx(95.0f));
}

TEST_CASE("a zero-frame debounce is treated as one frame", "[anomaly][cpu]") {
  AnomalyConfig cfg;
  cfg.core_saturation_frames = 0;
  Harness h(cfg);
  saturate_core(h, 1, 0, 100.0);
  REQUIRE(h.events.size() == 1);
  CHECK(h.events[0].duration_ms == 10);
}

// =====================================================================================================
// CPU thermal throttling
// =====================================================================================================

TEST_CASE("frequency collapse under load raises a CPU throttle warning", "[anomaly][cpu_throttle]") {
  Harness h;
  cpu_run(h, 300, 4000, 80.0);  // warm-up establishes the 4000 MHz peak
  cpu_run(h, 49, 2000, 80.0);
  CHECK(h.events.empty());
  cpu_run(h, 1, 2000, 80.0);

  REQUIRE(h.events.size() == 1);
  const AnomalyEvent& e = h.events[0];
  CHECK(e.kind == AnomalyKind::CpuThermalThrottle);
  CHECK(e.severity == Severity::Warning);
  CHECK(e.core_index == kNoCore);
  CHECK(e.duration_ms == 500);
  CHECK(e.value == Approx(2000.0f));
  CHECK(e.threshold == Approx(3000.0f));  // 0.75 * peak
  CHECK(e.baseline == Approx(4000.0f));
}

TEST_CASE("a frequency drop on an idle CPU is not throttling", "[anomaly][cpu_throttle]") {
  Harness h;
  cpu_run(h, 300, 4000, 80.0);
  cpu_run(h, 200, 800, 20.0);  // power saving, load below the 60 % gate
  CHECK(h.events.empty());
}

TEST_CASE("the frequency peak is not trusted before the warm-up completes", "[anomaly][cpu_throttle]") {
  Harness h;
  cpu_run(h, 10, 4000, 80.0);
  cpu_run(h, 100, 2000, 80.0);
  CHECK(h.events.empty());
}

TEST_CASE("the CPU throttle latch clears and re-arms", "[anomaly][cpu_throttle]") {
  Harness h;
  cpu_run(h, 300, 4000, 80.0);
  cpu_run(h, 50, 2000, 80.0);
  REQUIRE(h.events.size() == 1);
  cpu_run(h, 50, 4000, 80.0);
  CHECK(h.events.size() == 1);
  cpu_run(h, 50, 2000, 80.0);
  CHECK(h.events.size() == 2);
}

TEST_CASE("exceeding the CPU temperature limit is critical", "[anomaly][cpu_throttle]") {
  Harness h;
  h.run(50, [](TelemetryFrame& f, std::uint64_t) {
    f.flags |= kFrameCpuTempValid;
    assign(f.cpu_temp_x10, 960);
  });
  REQUIRE(h.events.size() == 1);
  const AnomalyEvent& e = h.events[0];
  CHECK(e.kind == AnomalyKind::CpuThermalThrottle);
  CHECK(e.severity == Severity::Critical);
  CHECK(e.value == Approx(96.0f));
  CHECK(e.threshold == Approx(95.0f));
}

TEST_CASE("a CPU temperature below the limit stays quiet", "[anomaly][cpu_throttle]") {
  Harness h;
  h.run(200, [](TelemetryFrame& f, std::uint64_t) {
    f.flags |= kFrameCpuTempValid;
    assign(f.cpu_temp_x10, 949);
  });
  CHECK(h.events.empty());
}

// =====================================================================================================
// GPU thermal / power throttling (NVML clocks-event reasons)
// =====================================================================================================

TEST_CASE("hardware thermal slowdown is critical and fires unconditionally", "[anomaly][gpu]") {
  GpuState g;
  g.reasons = kHwThermal;

  SECTION("hot, loaded GPU") {
    Harness h;
    gpu_run(h, 4, g);
    CHECK(h.events.empty());  // 5-frame debounce
    gpu_run(h, 1, g);
    REQUIRE(h.events.size() == 1);
    const AnomalyEvent& e = h.events[0];
    CHECK(e.kind == AnomalyKind::GpuThermalThrottle);
    CHECK(e.severity == Severity::Critical);
    CHECK(e.duration_ms == 50);
    CHECK(e.value == Approx(80.0f));
    CHECK(e.threshold == Approx(static_cast<float>(kHwThermal)));
    CHECK(e.baseline == Approx(1800.0f));  // SM clock
  }
  SECTION("even when the GPU is cool, idle and unloaded") {
    g.temp_c = 53;
    g.util_pct = 0;
    g.reasons = static_cast<std::uint16_t>(kHwThermal | kIdle);
    const auto events = gpu_events(g);
    REQUIRE(events.size() == 1);
    CHECK(events[0].kind == AnomalyKind::GpuThermalThrottle);
    CHECK(events[0].severity == Severity::Critical);
  }
}

TEST_CASE("hardware slowdown is reported as a critical thermal event", "[anomaly][gpu]") {
  GpuState g;
  g.reasons = kHwSlowdown;
  g.temp_c = 50;
  g.util_pct = 1;
  const auto events = gpu_events(g);
  REQUIRE(events.size() == 1);
  CHECK(events[0].kind == AnomalyKind::GpuThermalThrottle);
  CHECK(events[0].severity == Severity::Critical);
}

TEST_CASE("hardware power brake is critical and fires unconditionally", "[anomaly][gpu]") {
  GpuState g;
  g.reasons = kHwPowerBrake;
  g.power_mw = 11'000;  // 11 W
  g.temp_c = 53;
  g.util_pct = 0;

  const auto events = gpu_events(g);
  REQUIRE(events.size() == 1);
  CHECK(events[0].kind == AnomalyKind::GpuPowerThrottle);
  CHECK(events[0].severity == Severity::Critical);
  CHECK(events[0].value == Approx(11.0f));
}

TEST_CASE("software thermal slowdown fires only on a busy, hot GPU", "[anomaly][gpu]") {
  GpuState g;
  g.reasons = kSoftThermal;
  g.temp_c = 75;  // exactly at the gate
  g.util_pct = 20;

  SECTION("at the boundary it is a warning") {
    const auto events = gpu_events(g);
    REQUIRE(events.size() == 1);
    CHECK(events[0].kind == AnomalyKind::GpuThermalThrottle);
    CHECK(events[0].severity == Severity::Warning);
    CHECK(events[0].value == Approx(75.0f));
    CHECK(events[0].threshold == Approx(static_cast<float>(kSoftThermal)));
  }
  SECTION("below the temperature gate") {
    g.temp_c = 74;
    CHECK(gpu_events(g).empty());
  }
  SECTION("below the utilisation gate") {
    g.util_pct = 19;
    CHECK(gpu_events(g).empty());
  }
  SECTION("while the GPU reports the idle reason") {
    g.reasons = static_cast<std::uint16_t>(kSoftThermal | kIdle);
    g.temp_c = 90;
    g.util_pct = 100;
    CHECK(gpu_events(g).empty());
  }
}

TEST_CASE("software power cap fires only on a busy GPU drawing real power", "[anomaly][gpu]") {
  GpuState g;
  g.reasons = kSoftPower;
  g.temp_c = 60;
  g.util_pct = 20;
  g.power_mw = 25'000;  // exactly at the gate

  SECTION("at the boundary it is a warning") {
    const auto events = gpu_events(g);
    REQUIRE(events.size() == 1);
    CHECK(events[0].kind == AnomalyKind::GpuPowerThrottle);
    CHECK(events[0].severity == Severity::Warning);
    CHECK(events[0].value == Approx(25.0f));
    CHECK(events[0].threshold == Approx(static_cast<float>(kSoftPower)));
  }
  SECTION("below the power gate") {
    g.power_mw = 24'999;
    CHECK(gpu_events(g).empty());
  }
  SECTION("below the utilisation gate") {
    g.util_pct = 19;
    CHECK(gpu_events(g).empty());
  }
  SECTION("while the GPU reports the idle reason") {
    g.reasons = static_cast<std::uint16_t>(kSoftPower | kIdle);
    g.power_mw = 250'000;
    g.util_pct = 100;
    CHECK(gpu_events(g).empty());
  }
}

TEST_CASE("an idle GPU at 11 W / 53 C produces no throttle events", "[anomaly][gpu]") {
  // The classic false positive: an idle card parks its clocks and NVML reports the
  // software power cap / thermal reasons alongside the idle reason.
  GpuState g;
  g.reasons = static_cast<std::uint16_t>(kSoftPower | kSoftThermal | kIdle);
  g.power_mw = 11'000;
  g.temp_c = 53;
  g.util_pct = 1;

  Harness h;
  gpu_run(h, 1000, g);
  CHECK(h.events.empty());

  // The same reasons without the idle bit but with idle-level readings are gated out as well.
  g.reasons = static_cast<std::uint16_t>(kSoftPower | kSoftThermal);
  Harness h2;
  gpu_run(h2, 1000, g);
  CHECK(h2.events.empty());
}

TEST_CASE("a hardware reason wins when software reasons are gated out", "[anomaly][gpu]") {
  GpuState g;
  g.reasons = static_cast<std::uint16_t>(kSoftThermal | kHwThermal | kIdle);
  g.temp_c = 53;
  g.util_pct = 0;
  const auto events = gpu_events(g);
  REQUIRE(events.size() == 1);
  CHECK(events[0].severity == Severity::Critical);
}

TEST_CASE("GPU throttle reasons must persist for the debounce window", "[anomaly][gpu]") {
  GpuState on;
  on.reasons = kHwThermal;
  GpuState off;
  off.reasons = 0;

  Harness h;
  gpu_run(h, 4, on);
  gpu_run(h, 1, off);
  gpu_run(h, 4, on);
  CHECK(h.events.empty());
}

TEST_CASE("GPU throttling re-arms after the reasons clear", "[anomaly][gpu]") {
  GpuState on;
  on.reasons = kHwThermal;
  GpuState off;
  off.reasons = 0;

  Harness h;
  gpu_run(h, 100, on);
  CHECK(h.events.size() == 1);
  gpu_run(h, 5, off);
  gpu_run(h, 5, on);
  CHECK(h.events.size() == 2);
}

TEST_CASE("the SM clock falls back to the core clock when absent", "[anomaly][gpu]") {
  Harness h;
  GpuState g;
  g.reasons = kHwThermal;
  h.run(5, [&g](TelemetryFrame& f, std::uint64_t) {
    apply_gpu(f, g);
    f.gpu_sm_clock_mhz = 0;
  });
  REQUIRE(h.events.size() == 1);
  CHECK(h.events[0].baseline == Approx(1750.0f));
}

TEST_CASE("frames without a GPU never produce GPU events", "[anomaly][gpu]") {
  Harness h;
  h.run(100, [](TelemetryFrame& f, std::uint64_t) {
    assign(f.gpu_throttle_flags, kHwThermal | kHwPowerBrake);
    assign(f.gpu_vram_total_mb, 16'384);
    assign(f.gpu_vram_used_mb, 16'000);
  });
  CHECK(h.events.empty());
}

// =====================================================================================================
// Hard page-fault bursts
// =====================================================================================================

TEST_CASE("the first fault sample only seeds the baseline", "[anomaly][faults]") {
  Harness h;
  faults_run(h, 1, 100'000);
  faults_run(h, 10, 100'000);
  CHECK(h.events.empty());
}

TEST_CASE("a burst well above the baseline raises an event", "[anomaly][faults]") {
  Harness h;
  faults_run(h, 100, 10);
  faults_run(h, 1, 1000);
  REQUIRE(h.events.size() == 1);
  const AnomalyEvent& e = h.events[0];
  CHECK(e.kind == AnomalyKind::HardFaultBurst);
  CHECK(e.severity == Severity::Warning);
  CHECK(e.value == Approx(1000.0f));
  CHECK(e.threshold == Approx(500.0f));
  CHECK(e.baseline == Approx(10.0f).margin(0.01));
}

TEST_CASE("a burst four times over the trigger is critical", "[anomaly][faults]") {
  Harness h;
  faults_run(h, 100, 10);
  faults_run(h, 1, 3000);
  REQUIRE(h.events.size() == 1);
  CHECK(h.events[0].severity == Severity::Critical);
}

TEST_CASE("the fault trigger adapts to a busy baseline", "[anomaly][faults]") {
  SECTION("700/s over a 100/s baseline is below 8x") {
    Harness h;
    faults_run(h, 200, 100);
    faults_run(h, 1, 700);
    CHECK(h.events.empty());
  }
  SECTION("900/s over a 100/s baseline fires, with the adaptive threshold reported") {
    Harness h;
    faults_run(h, 200, 100);
    faults_run(h, 1, 900);
    REQUIRE(h.events.size() == 1);
    CHECK(h.events[0].threshold == Approx(800.0f).margin(0.01));
    CHECK(h.events[0].baseline == Approx(100.0f).margin(0.01));
  }
}

TEST_CASE("fault bursts respect the one-second cooldown", "[anomaly][faults]") {
  Harness h;
  faults_run(h, 100, 10);
  faults_run(h, 1, 1000);   // tick 100: fires
  faults_run(h, 49, 10);
  faults_run(h, 1, 1000);   // tick 150: 500 ms later, suppressed
  faults_run(h, 49, 10);
  CHECK(h.events.size() == 1);
  faults_run(h, 1, 1000);   // tick 200: exactly 1000 ms after the first
  CHECK(h.events.size() == 2);
}

TEST_CASE("frames without fault counters never raise a burst", "[anomaly][faults]") {
  Harness h;
  h.run(200, [](TelemetryFrame& f, std::uint64_t) { assign(f.hard_faults_ps, 50'000); });
  CHECK(h.events.empty());
}

// =====================================================================================================
// VRAM allocation spikes
// =====================================================================================================

TEST_CASE("a VRAM jump inside the sliding window is reported", "[anomaly][vram]") {
  Harness h;
  vram_run(h, 100, 2000);  // fills the one-second history
  CHECK(h.events.empty());
  vram_run(h, 1, 3000);

  REQUIRE(h.events.size() == 1);
  const AnomalyEvent& e = h.events[0];
  CHECK(e.kind == AnomalyKind::VramSpike);
  CHECK(e.severity == Severity::Warning);
  CHECK(e.duration_ms == 1000);
  CHECK(e.value == Approx(1000.0f));
  CHECK(e.threshold == Approx(819.2f).margin(0.5));  // 5 % of 16 GiB beats the 512 MB floor
  CHECK(e.baseline == Approx(2000.0f));
}

TEST_CASE("a spike that nearly fills VRAM is critical", "[anomaly][vram]") {
  Harness h;
  vram_run(h, 100, 2000);
  vram_run(h, 1, 16'000);
  REQUIRE(h.events.size() == 1);
  CHECK(h.events[0].severity == Severity::Critical);
}

TEST_CASE("VRAM spikes are rate limited by the two-second cooldown", "[anomaly][vram]") {
  Harness h;
  vram_run(h, 100, 2000);
  vram_run(h, 1, 3000);
  vram_run(h, 99, 3000);  // the window still sees +1000 MB for the next second
  CHECK(h.events.size() == 1);
}

TEST_CASE("slow VRAM growth does not look like a spike", "[anomaly][vram]") {
  Harness h;
  h.run(300, [](TelemetryFrame& f, std::uint64_t i) {
    f.flags |= kFrameGpuPresent;
    assign(f.gpu_vram_total_mb, 16'384);
    assign(f.gpu_vram_used_mb, 2000 + 5 * i);  // +500 MB per window
  });
  CHECK(h.events.empty());
}

TEST_CASE("nothing is reported until the history window has filled", "[anomaly][vram]") {
  Harness h;
  vram_run(h, 50, 2000);
  vram_run(h, 1, 9000);
  CHECK(h.events.empty());
}

TEST_CASE("small cards use the absolute 512 MB floor", "[anomaly][vram]") {
  SECTION("+400 MB is below the floor") {
    Harness h;
    vram_run(h, 100, 1000, 4096);
    vram_run(h, 1, 1400, 4096);
    CHECK(h.events.empty());
  }
  SECTION("+600 MB triggers, reporting the floor as threshold") {
    Harness h;
    vram_run(h, 100, 1000, 4096);
    vram_run(h, 1, 1600, 4096);
    REQUIRE(h.events.size() == 1);
    CHECK(h.events[0].threshold == Approx(512.0f));
    CHECK(h.events[0].severity == Severity::Warning);
  }
}

// =====================================================================================================
// Micro-stutter
// =====================================================================================================

TEST_CASE("stutter severity tiers follow the jitter thresholds", "[anomaly][stutter]") {
  const auto [stall_ms, expected] = GENERATE(table<double, int>({
      {4.9, -1},   // below the 5 ms trigger
      {5.0, 0},    // Info
      {9.9, 0},
      {10.0, 1},   // 2x trigger: Warning
      {49.0, 1},
      {50.0, 2},   // critical level
  }));
  const double ms = stall_ms;
  const int want = expected;
  INFO("jitter " << ms << " ms");

  Harness h;
  h.run(2, [ms](TelemetryFrame& f, std::uint64_t i) {
    if (i == 1) assign(f.sample_jitter_ns, ms * 1e6);
  });

  if (want < 0) {
    CHECK(h.events.empty());
  } else {
    REQUIRE(h.events.size() == 1);
    CHECK(h.events[0].kind == AnomalyKind::MicroStutter);
    CHECK(static_cast<int>(h.events[0].severity) == want);
    CHECK(h.events[0].value == Approx(static_cast<float>(ms)).margin(0.01));
    CHECK(h.events[0].threshold == Approx(5.0f));
    CHECK(h.events[0].baseline == Approx(10.0f));
  }
}

TEST_CASE("the very first frame cannot be a stutter", "[anomaly][stutter]") {
  Harness h;
  h.run(1, [](TelemetryFrame& f, std::uint64_t) { f.sample_jitter_ns = 80'000'000; });
  CHECK(h.events.empty());
}

TEST_CASE("a gap in the timestamps counts as a stall even with zero reported jitter", "[anomaly][stutter]") {
  Harness h;
  h.idle(5);
  h.skew_ns = 30'000'000;  // the sampler "slept" 30 ms too long
  h.idle(1);
  REQUIRE(h.events.size() == 1);
  CHECK(h.events[0].kind == AnomalyKind::MicroStutter);
  CHECK(h.events[0].severity == Severity::Warning);
  CHECK(h.events[0].value == Approx(30.0f).margin(0.01));
  h.idle(5);  // the grid is back to normal spacing
  CHECK(h.events.size() == 1);
}

TEST_CASE("stutter events respect the 250 ms cooldown", "[anomaly][stutter]") {
  Harness h;
  h.run(60, [](TelemetryFrame& f, std::uint64_t i) {
    if (i == 1 || i == 11 || i == 40) f.sample_jitter_ns = 20'000'000;
  });
  // i = 1 fires; i = 11 is only 100 ms later (suppressed); i = 40 is 390 ms later (fires).
  REQUIRE(h.events.size() == 2);
  CHECK(h.events[0].sequence == 1);
  CHECK(h.events[1].sequence == 40);
}

TEST_CASE("a restarted clock bypasses the cooldown", "[anomaly]") {
  AnomalyDetector det;
  std::vector<AnomalyEvent> out;
  auto frame = [](std::uint64_t ts_ms, std::uint64_t jitter_ms) {
    TelemetryFrame f = make_frame(0);
    f.timestamp_ns = ts_ms * 1'000'000ULL;
    f.sample_jitter_ns = static_cast<decltype(f.sample_jitter_ns)>(jitter_ms * 1'000'000ULL);
    return f;
  };

  det.process(frame(10'000, 0), out);
  det.process(frame(10'010, 20), out);
  REQUIRE(out.size() == 1);

  det.process(frame(1'000, 0), out);   // a new session: timestamps jump backwards
  det.process(frame(1'010, 20), out);  // would be inside the cooldown if the clock were monotonic
  CHECK(out.size() == 2);
}

// =====================================================================================================
// Engine-level behaviour
// =====================================================================================================

TEST_CASE("process appends to the output vector and returns the number appended", "[anomaly][engine]") {
  AnomalyDetector det;
  std::vector<AnomalyEvent> out(1);  // pre-existing content must survive
  std::size_t appended = 0;
  for (std::uint64_t i = 0; i < 50; ++i) {
    TelemetryFrame f = make_frame(i);
    set_core(f, 0, 100.0);
    appended += det.process(f, out);
  }
  CHECK(appended == 1);
  REQUIRE(out.size() == 2);
  CHECK(out[1].kind == AnomalyKind::CpuCoreSaturation);
  CHECK(det.events_emitted() == 1);
}

TEST_CASE("the VRAM window length is clamped to at least one frame", "[anomaly][engine]") {
  AnomalyConfig cfg;
  cfg.vram_window_frames = 0;
  AnomalyDetector det(cfg);
  CHECK(det.config().vram_window_frames == 1);
}

namespace {

void run_mixed_scenario(Harness& h) {
  h.run(400, [](TelemetryFrame& f, std::uint64_t i) {
    if (i >= 20 && i < 80) set_core(f, 1, 100.0);
    if (i == 100) f.sample_jitter_ns = 20'000'000;
    f.flags |= kFrameFaultsValid;
    f.flags |= kFrameGpuPresent;
    assign(f.hard_faults_ps, i == 150 ? 1500u : 5u);
    assign(f.gpu_vram_total_mb, 16'384);
    assign(f.gpu_vram_used_mb, i >= 300 ? 6000u : 2000u);
  });
}

}  // namespace

TEST_CASE("event ids are unique and monotonic across detectors", "[anomaly][engine]") {
  Harness h;
  run_mixed_scenario(h);
  REQUIRE(h.events.size() == 4);
  CHECK(h.events[0].kind == AnomalyKind::CpuCoreSaturation);
  CHECK(h.events[1].kind == AnomalyKind::MicroStutter);
  CHECK(h.events[2].kind == AnomalyKind::HardFaultBurst);
  CHECK(h.events[3].kind == AnomalyKind::VramSpike);
  for (std::size_t i = 0; i < h.events.size(); ++i) CHECK(h.events[i].event_id == i + 1);
  CHECK(h.detector().events_emitted() == 4);
}

TEST_CASE("the detector is deterministic: identical input gives bit-identical output", "[anomaly][engine]") {
  Harness a;
  Harness b;
  run_mixed_scenario(a);
  run_mixed_scenario(b);
  REQUIRE(a.events.size() == b.events.size());
  for (std::size_t i = 0; i < a.events.size(); ++i) CHECK(same_bytes(a.events[i], b.events[i]));
}

TEST_CASE("reset forgets all state but keeps the configuration", "[anomaly][engine]") {
  AnomalyConfig cfg;
  cfg.core_saturation_frames = 10;
  Harness h(cfg);
  saturate_core(h, 10, 0, 100.0);
  REQUIRE(h.events.size() == 1);
  CHECK(h.detector().events_emitted() == 1);

  h.detector().reset();
  CHECK(h.detector().events_emitted() == 0);
  CHECK(h.detector().config().core_saturation_frames == 10);

  saturate_core(h, 10, 0, 100.0);  // the latch was cleared, so this is a fresh episode
  REQUIRE(h.events.size() == 2);
  CHECK(h.events[1].event_id == 1);  // ids restart with the session
}
