// ChronoTrace - the fixed-size telemetry frame produced 100 times per second.
//
// The frame is a plain-old-data struct of exactly 192 bytes (three cache
// lines). The same bytes are stored in the ring buffer, sent over the wire and
// written to .ctrace files - there is no per-frame serialization step, which
// is what makes the protocol "zero-copy". All integers are little-endian
// (enforced by a static_assert in protocol.hpp).
//
// Units are chosen so that every field fits its integer type with room to
// spare while keeping useful resolution:
//   *_x100   percent * 100        (0..10000 == 0.00%..100.00%)
//   *_x10    degrees C * 10       (kTempUnavailable == not available)
//   core_util_q8  per-core load, 0..255 == 0..100%
//   *_mb / *_kbps / *_mw          megabytes / kilobytes per second / milliwatts

#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <type_traits>

#include "chronotrace/spsc_ring.hpp"

namespace chronotrace {

inline constexpr std::uint32_t kSampleRateHz = 100;
inline constexpr std::uint64_t kSamplePeriodNs = 1'000'000'000ULL / kSampleRateHz;
inline constexpr std::size_t kRingCapacity = 30'000;  // 5 minutes at 100 Hz
inline constexpr std::size_t kMaxCores = 64;
inline constexpr std::uint8_t kNoCore = 0xFF;
inline constexpr std::int16_t kTempUnavailable = std::numeric_limits<std::int16_t>::min();

// ---- TelemetryFrame::flags --------------------------------------------------
inline constexpr std::uint32_t kFrameGpuPresent = 1u << 0;     // gpu_* fields are valid
inline constexpr std::uint32_t kFrameCpuTempValid = 1u << 1;   // cpu_temp_x10 is valid
inline constexpr std::uint32_t kFrameCpuFreqValid = 1u << 2;   // cpu_freq_mhz is valid
inline constexpr std::uint32_t kFrameLate = 1u << 3;           // sampler woke >= period/2 late
inline constexpr std::uint32_t kFrameMissedTicks = 1u << 4;    // sampler skipped ticks to resync
inline constexpr std::uint32_t kFrameDiskValid = 1u << 5;      // disk_* fields are valid
inline constexpr std::uint32_t kFrameFaultsValid = 1u << 6;    // *_faults_ps are valid
inline constexpr std::uint32_t kFrameCtxSwitchValid = 1u << 7; // context_switches_ps is valid
inline constexpr std::uint32_t kFrameGpuPcieValid = 1u << 8;   // gpu_pcie_* are valid
inline constexpr std::uint32_t kFrameGpuPowerValid = 1u << 9;  // gpu_power_mw is valid
inline constexpr std::uint32_t kFrameGpuFanValid = 1u << 10;   // gpu_fan_pct is valid

// ---- TelemetryFrame::gpu_throttle_flags --------------------------------------
// These deliberately mirror the low 16 bits of NVML's clocks-throttle-reason
// bitmask so they can be copied across unchanged.
inline constexpr std::uint16_t kGpuThrottleIdle = 0x0001;
inline constexpr std::uint16_t kGpuThrottleAppClocks = 0x0002;
inline constexpr std::uint16_t kGpuThrottleSwPowerCap = 0x0004;
inline constexpr std::uint16_t kGpuThrottleHwSlowdown = 0x0008;
inline constexpr std::uint16_t kGpuThrottleSyncBoost = 0x0010;
inline constexpr std::uint16_t kGpuThrottleSwThermal = 0x0020;
inline constexpr std::uint16_t kGpuThrottleHwThermal = 0x0040;
inline constexpr std::uint16_t kGpuThrottleHwPowerBrake = 0x0080;
inline constexpr std::uint16_t kGpuThrottleDisplayClock = 0x0100;
inline constexpr std::uint16_t kGpuThermalMask =
    kGpuThrottleSwThermal | kGpuThrottleHwThermal | kGpuThrottleHwSlowdown;
inline constexpr std::uint16_t kGpuPowerMask = kGpuThrottleSwPowerCap | kGpuThrottleHwPowerBrake;

struct TelemetryFrame {
  // ---- identity & sampler health (offset 0) ----------------------------------
  std::uint64_t timestamp_ns = 0;        // nanoseconds since session start (steady clock)
  std::uint64_t sequence = 0;            // == ring sequence number
  std::uint32_t flags = 0;               // kFrame* bits
  std::uint32_t sample_jitter_ns = 0;    // |actual wake-up - ideal wake-up|
  std::uint32_t sample_cost_ns = 0;      // wall time spent collecting this frame
  std::uint32_t context_switches_ps = 0; // system-wide context switches per second

  // ---- CPU (offset 32) -------------------------------------------------------
  std::uint16_t cpu_total_x100 = 0;
  std::uint16_t cpu_user_x100 = 0;
  std::uint16_t cpu_kernel_x100 = 0;
  std::uint16_t cpu_freq_mhz = 0;
  std::int16_t cpu_temp_x10 = kTempUnavailable;
  std::uint16_t core_count = 0;

  // ---- memory (offset 44) ----------------------------------------------------
  std::uint32_t ram_used_mb = 0;
  std::uint32_t ram_total_mb = 0;
  std::uint32_t commit_used_mb = 0;
  std::uint32_t commit_limit_mb = 0;
  std::uint32_t hard_faults_ps = 0;      // faults that required disk I/O

  // ---- paging & disk (offset 64) ---------------------------------------------
  std::uint32_t page_faults_ps = 0;      // all page faults (soft + hard)
  std::uint32_t disk_read_kbps = 0;
  std::uint32_t disk_write_kbps = 0;
  std::uint16_t disk_queue_x100 = 0;     // average queue depth * 100
  std::uint16_t disk_busy_x100 = 0;      // busiest device utilisation (percent * 100)

  // ---- GPU (offset 80) -------------------------------------------------------
  std::uint32_t gpu_vram_used_mb = 0;
  std::uint32_t gpu_vram_total_mb = 0;
  std::uint32_t gpu_power_mw = 0;
  std::uint32_t gpu_pcie_tx_kbps = 0;
  std::uint32_t gpu_pcie_rx_kbps = 0;
  std::uint16_t gpu_core_clock_mhz = 0;
  std::uint16_t gpu_mem_clock_mhz = 0;
  std::uint16_t gpu_sm_clock_mhz = 0;
  std::uint16_t gpu_throttle_flags = 0;  // kGpuThrottle* bits
  std::int16_t gpu_temp_c = kTempUnavailable;
  std::uint8_t gpu_util_pct = 0;
  std::uint8_t gpu_mem_util_pct = 0;
  std::uint8_t gpu_fan_pct = 0;
  std::uint8_t gpu_pstate = 0;
  std::array<std::uint8_t, 2> reserved0{};

  // ---- swap (offset 116) -----------------------------------------------------
  std::uint32_t swap_used_mb = 0;
  std::uint32_t swap_total_mb = 0;
  std::array<std::uint8_t, 4> reserved1{};

  // ---- per-core load (offset 128) --------------------------------------------
  std::array<std::uint8_t, kMaxCores> core_util_q8{};
};

static_assert(sizeof(TelemetryFrame) == 192, "TelemetryFrame must stay 192 bytes (wire/file format)");
static_assert(std::is_trivially_copyable_v<TelemetryFrame>);
static_assert(std::is_standard_layout_v<TelemetryFrame>);
static_assert(offsetof(TelemetryFrame, flags) == 16);
static_assert(offsetof(TelemetryFrame, cpu_total_x100) == 32);
static_assert(offsetof(TelemetryFrame, ram_used_mb) == 44);
static_assert(offsetof(TelemetryFrame, page_faults_ps) == 64);
static_assert(offsetof(TelemetryFrame, gpu_vram_used_mb) == 80);
static_assert(offsetof(TelemetryFrame, gpu_core_clock_mhz) == 100);
static_assert(offsetof(TelemetryFrame, gpu_temp_c) == 108);
static_assert(offsetof(TelemetryFrame, swap_used_mb) == 116);
static_assert(offsetof(TelemetryFrame, core_util_q8) == 128);

// The 5-minute history: 30,000 * 192 B = 5.76 MB (+ 240 KB of slot stamps).
using FrameRing = SpscRing<TelemetryFrame, kRingCapacity>;

// ---- fixed-point helpers -----------------------------------------------------

[[nodiscard]] constexpr std::uint16_t x100_from_pct(double pct) noexcept {
  const double c = pct < 0.0 ? 0.0 : (pct > 100.0 ? 100.0 : pct);
  return static_cast<std::uint16_t>(c * 100.0 + 0.5);
}

[[nodiscard]] constexpr std::uint16_t x100_saturating(double value) noexcept {
  const double c = value < 0.0 ? 0.0 : (value > 655.35 ? 655.35 : value);
  return static_cast<std::uint16_t>(c * 100.0 + 0.5);
}

[[nodiscard]] constexpr float pct_from_x100(std::uint16_t v) noexcept {
  return static_cast<float>(v) * 0.01f;
}

[[nodiscard]] constexpr std::uint8_t q8_from_pct(double pct) noexcept {
  const double c = pct < 0.0 ? 0.0 : (pct > 100.0 ? 100.0 : pct);
  return static_cast<std::uint8_t>(c * 2.55 + 0.5);
}

[[nodiscard]] constexpr float pct_from_q8(std::uint8_t q) noexcept {
  return static_cast<float>(q) * (100.0f / 255.0f);
}

[[nodiscard]] constexpr std::uint32_t saturate_u32(std::uint64_t v) noexcept {
  return v > std::numeric_limits<std::uint32_t>::max() ? std::numeric_limits<std::uint32_t>::max()
                                                       : static_cast<std::uint32_t>(v);
}

[[nodiscard]] constexpr std::uint16_t saturate_u16(std::uint64_t v) noexcept {
  return v > std::numeric_limits<std::uint16_t>::max() ? std::numeric_limits<std::uint16_t>::max()
                                                       : static_cast<std::uint16_t>(v);
}

}  // namespace chronotrace
