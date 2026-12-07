// ChronoTrace - cross-platform OS telemetry abstraction.
//
// A provider fills the OS-derived part of a TelemetryFrame (CPU, memory, swap,
// paging, disk, context switches). GPU data comes from NvmlLibrary and is merged
// by the sampler. Implementations exist for Windows (Win32 + PDH) and Linux
// (/proc, /sys).
//
// Cost model. sample() runs on the sampler thread 100 times per second, so it
// must never allocate, never throw and must be cheap. Quantities that change
// slowly or are expensive to read are polled on a lower tier and cached between
// polls (the frame always carries the latest cached value):
//   every tick        (100 Hz)  CPU utilisation, per-core load
//   medium tier       (20 Hz)   disk throughput / queue depth       [Linux]
//   slow tier         (10 Hz)   memory, swap, page faults, CPU frequency and
//                               temperature, PDH counters            [both]

#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include "chronotrace/frame.hpp"

namespace chronotrace {

inline constexpr std::uint64_t kMediumTickDivisor = 5;   // 100 Hz / 5  = 20 Hz
inline constexpr std::uint64_t kSlowTickDivisor = 10;    // 100 Hz / 10 = 10 Hz

struct HostInfo {
  std::string hostname;
  std::string cpu_name;
  std::string os_name;
  std::uint16_t core_count = 0;  // logical cores (clamped to kMaxCores)
};

class ITelemetryProvider {
 public:
  virtual ~ITelemetryProvider() = default;

  // Opens OS resources and takes the first baseline reading. Returns false and
  // fills `error` when the platform's essential data source is unavailable.
  virtual bool initialize(std::string& error) = 0;

  [[nodiscard]] virtual const HostInfo& host_info() const noexcept = 0;

  // Fills the OS fields of `frame`. `frame.timestamp_ns` is already set and is
  // the time axis for all rate computations. `tick` is the sampler's tick
  // counter (used to schedule the lower tiers); `dt_ns` is the elapsed time
  // since the previous call (0 on the first call).
  virtual void sample(TelemetryFrame& frame, std::uint64_t tick, std::uint64_t dt_ns) noexcept = 0;
};

// Provider for the platform this binary was built for (nullptr if unsupported).
[[nodiscard]] std::unique_ptr<ITelemetryProvider> make_platform_provider();

// Total user+kernel CPU time consumed by this process so far, in seconds.
// Used to report ChronoTrace's own overhead.
[[nodiscard]] double process_cpu_seconds() noexcept;

}  // namespace chronotrace
