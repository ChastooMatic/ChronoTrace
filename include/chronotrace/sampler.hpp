// ChronoTrace - the 100 Hz sampler.
//
// Two threads:
//   * sampler thread  wakes on an absolute, drift-compensated schedule
//                     (epoch + n * 10 ms), asks the OS provider for the CPU /
//                     memory / disk fields, merges the latest GPU snapshot and
//                     pushes the frame into the ring buffer (wait-free).
//   * GPU poller      polls NVML at ~25 Hz (PCIe counters, which can block for
//                     tens of ms, at a lower rate) and publishes snapshots
//                     through a tiny SpscRing. Only started when NVML is
//                     available.
//
// Scheduling is absolute: tick n is due at epoch + n * period, so a late wake-up
// never shifts later ticks (no cumulative drift). If the thread is stalled for
// one or more whole periods the missed ticks are skipped, the frame is flagged
// kFrameMissedTicks and the stall is visible as a gap + jitter in the data (the
// anomaly engine turns it into a micro-stutter marker).

#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <stop_token>
#include <thread>

#include "chronotrace/frame.hpp"
#include "chronotrace/nvml_loader.hpp"
#include "chronotrace/provider.hpp"

namespace chronotrace {

struct SamplerConfig {
  std::uint32_t gpu_index = 0;
  bool enable_gpu = true;  // ignored when no NvmlLibrary is supplied
};

class Sampler {
 public:
  // `nvml` may be nullptr. All referenced objects must outlive the sampler.
  Sampler(FrameRing& ring, ITelemetryProvider& provider, NvmlLibrary* nvml, SamplerConfig config = {});
  ~Sampler();

  Sampler(const Sampler&) = delete;
  Sampler& operator=(const Sampler&) = delete;

  void start();
  void stop();

  // Session clock (valid after start()).
  [[nodiscard]] std::uint64_t now_ns() const noexcept;
  [[nodiscard]] std::uint64_t session_start_unix_ns() const noexcept { return unix_start_ns_; }

  [[nodiscard]] bool gpu_active() const noexcept { return gpu_ring_ != nullptr; }
  [[nodiscard]] std::uint64_t ticks() const noexcept { return ticks_.load(std::memory_order_relaxed); }
  [[nodiscard]] std::uint64_t missed_ticks() const noexcept { return missed_.load(std::memory_order_relaxed); }
  [[nodiscard]] std::uint64_t max_jitter_ns() const noexcept { return max_jitter_ns_.load(std::memory_order_relaxed); }

 private:
  using GpuRing = SpscRing<GpuSample, 8>;

  void run(std::stop_token stop);
  void run_gpu(std::stop_token stop);

  FrameRing& ring_;
  ITelemetryProvider& provider_;
  NvmlLibrary* nvml_;
  SamplerConfig cfg_;
  std::unique_ptr<GpuRing> gpu_ring_;

  std::chrono::steady_clock::time_point epoch_{};
  std::uint64_t unix_start_ns_ = 0;
  std::atomic<std::uint64_t> ticks_{0};
  std::atomic<std::uint64_t> missed_{0};
  std::atomic<std::uint64_t> max_jitter_ns_{0};
  bool started_ = false;

  std::jthread gpu_thread_;
  std::jthread thread_;  // declared last: joined first
};

}  // namespace chronotrace
