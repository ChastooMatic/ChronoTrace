// ChronoTrace - real-time anomaly & micro-stutter engine.
//
// A deterministic, allocation-light state machine that consumes TelemetryFrames
// in order and emits AnomalyEvents. It only looks at the frames' own
// timestamps (never the wall clock), so it behaves identically live, on
// replayed .ctrace files and in unit tests.
//
// Detectors
//   * CPU core saturation   per-core load held above a threshold for N frames
//                           (plus an all-core variant), hysteresis-latched
//   * CPU thermal throttle  effective frequency collapsing under load, or the
//                           CPU temperature limit being exceeded
//   * GPU thermal / power   NVML throttle-reason transitions, debounced
//   * Hard page-fault burst hard faults/s far above an adaptive baseline
//   * VRAM allocation spike VRAM jump inside a short sliding window
//   * Micro-stutter         sampler wake-up jitter / gaps (the machine stalled)
//
// State-based detectors fire once on the rising edge and re-arm only after the
// condition has cleared, so a long throttling episode is one marker, not
// thousands. Rate-based detectors use per-kind cooldowns.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "chronotrace/frame.hpp"
#include "chronotrace/protocol.hpp"

namespace chronotrace {

struct AnomalyConfig {
  // --- CPU core saturation -------------------------------------------------------
  float core_saturation_pct = 97.0f;         // trigger level for a single core
  float core_saturation_clear_pct = 85.0f;   // must fall below this to re-arm
  std::uint32_t core_saturation_frames = 50;       // 500 ms at 100 Hz
  std::uint32_t core_saturation_clear_frames = 20;
  float all_core_saturation_pct = 95.0f;     // aggregate CPU level (core_index = kNoCore)

  // --- CPU thermal throttling ----------------------------------------------------
  float cpu_throttle_freq_ratio = 0.75f;     // freq < ratio * session peak ...
  float cpu_throttle_min_load_pct = 60.0f;   // ... while the CPU is at least this busy
  float cpu_temp_limit_c = 95.0f;            // or temperature >= this
  std::uint32_t cpu_throttle_frames = 50;
  std::uint32_t cpu_throttle_clear_frames = 50;
  std::uint32_t cpu_freq_warmup_frames = 300;  // frames before the peak is trusted

  // --- GPU throttling ------------------------------------------------------------
  std::uint32_t gpu_throttle_frames = 5;     // reason bits must persist this long

  // --- Hard page-fault bursts ----------------------------------------------------
  std::uint32_t hard_fault_abs_per_sec = 500;
  float hard_fault_baseline_ratio = 8.0f;    // and >= ratio * EMA baseline
  float hard_fault_baseline_tau_s = 5.0f;    // EMA time constant
  std::uint32_t hard_fault_cooldown_ms = 1000;

  // --- VRAM spikes ---------------------------------------------------------------
  std::uint32_t vram_spike_mb = 512;         // trigger = max(vram_spike_mb, fraction*total)
  float vram_spike_fraction = 0.05f;
  std::uint32_t vram_window_frames = 100;    // 1 s
  std::uint32_t vram_cooldown_ms = 2000;

  // --- Micro-stutter -------------------------------------------------------------
  float stutter_jitter_ms = 5.0f;            // wake-up lateness / gap excess that counts
  float stutter_critical_ms = 50.0f;
  std::uint32_t stutter_cooldown_ms = 250;
};

class AnomalyDetector {
 public:
  explicit AnomalyDetector(const AnomalyConfig& config = {});

  // Feeds one frame (frames must arrive in order). Appends zero or more events
  // to `out` and returns how many were appended.
  std::size_t process(const TelemetryFrame& frame, std::vector<proto::AnomalyEvent>& out);

  // Forgets all state (used when a new session / replay starts).
  void reset();

  [[nodiscard]] const AnomalyConfig& config() const noexcept { return cfg_; }
  [[nodiscard]] std::uint64_t events_emitted() const noexcept { return next_event_id_ - 1; }

 private:
  // Debounced on/off latch: fires once on the rising edge.
  struct Latch {
    std::uint32_t on_run = 0;
    std::uint32_t off_run = 0;
    bool active = false;
    bool update(bool trigger, bool release, std::uint32_t on_frames, std::uint32_t off_frames) noexcept;
  };

  void emit(std::vector<proto::AnomalyEvent>& out, const TelemetryFrame& frame, proto::AnomalyKind kind,
            proto::Severity severity, std::uint8_t core, std::uint32_t duration_ms, float value,
            float threshold, float baseline);
  [[nodiscard]] bool cooled_down(proto::AnomalyKind kind, std::uint64_t now_ns,
                                 std::uint32_t cooldown_ms) const noexcept;

  AnomalyConfig cfg_;

  bool have_prev_ = false;
  std::uint64_t prev_ts_ = 0;
  std::uint64_t next_event_id_ = 1;
  std::array<std::uint64_t, 16> last_emit_ns_{};
  std::array<bool, 16> ever_emitted_{};

  std::array<Latch, kMaxCores> cores_{};
  Latch all_cores_{};

  Latch cpu_throttle_{};
  float freq_peak_mhz_ = 0.0f;
  std::uint32_t freq_samples_ = 0;

  Latch gpu_thermal_{};
  Latch gpu_power_{};

  bool faults_init_ = false;
  float faults_baseline_ = 0.0f;

  std::vector<std::uint32_t> vram_hist_;
  std::size_t vram_pos_ = 0;
  std::size_t vram_filled_ = 0;
};

}  // namespace chronotrace
