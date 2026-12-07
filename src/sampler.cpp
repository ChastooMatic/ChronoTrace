#include "chronotrace/sampler.hpp"

#include <algorithm>
#include <cstdlib>
#include <thread>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#  include <timeapi.h>
#else
#  include <sys/prctl.h>
#endif

namespace chronotrace {

namespace {

using Clock = std::chrono::steady_clock;

// Sleeps until an absolute time point with sub-millisecond accuracy.
//   Windows: high-resolution waitable timer (Windows 10 1803+), otherwise the
//            system timer resolution is raised to 1 ms with timeBeginPeriod.
//   Linux:   clock_nanosleep via sleep_until, with the kernel timer slack
//            reduced from the 50 us default to 1 ns.
// There is no spin phase: spinning to shave the last few hundred microseconds
// would burn ~5% of a core, which is not worth it for a <1% CPU profiler.
class PrecisionSleeper {
 public:
  PrecisionSleeper() {
#if defined(_WIN32)
#  ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#    define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#  endif
    timer_ = ::CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (timer_ == nullptr) {
      raised_ = ::timeBeginPeriod(1) == TIMERR_NOERROR;
    }
    (void)::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
#else
    (void)::prctl(PR_SET_TIMERSLACK, 1UL, 0UL, 0UL, 0UL);
#endif
  }

  PrecisionSleeper(const PrecisionSleeper&) = delete;
  PrecisionSleeper& operator=(const PrecisionSleeper&) = delete;

  ~PrecisionSleeper() {
#if defined(_WIN32)
    if (timer_ != nullptr) ::CloseHandle(timer_);
    if (raised_) ::timeEndPeriod(1);
#endif
  }

  void sleep_until(Clock::time_point target) {
#if defined(_WIN32)
    if (timer_ != nullptr) {
      const auto remaining = target - Clock::now();
      if (remaining <= Clock::duration::zero()) return;
      LARGE_INTEGER due;
      due.QuadPart = -static_cast<LONGLONG>(std::chrono::duration_cast<std::chrono::nanoseconds>(remaining).count() / 100);
      if (due.QuadPart == 0) due.QuadPart = -1;
      if (::SetWaitableTimer(timer_, &due, 0, nullptr, nullptr, FALSE)) {
        ::WaitForSingleObject(timer_, INFINITE);
        return;
      }
    }
#endif
    std::this_thread::sleep_until(target);
  }

 private:
#if defined(_WIN32)
  HANDLE timer_ = nullptr;
  bool raised_ = false;
#endif
};

constexpr std::chrono::nanoseconds kPeriod{static_cast<std::int64_t>(kSamplePeriodNs)};
constexpr auto kGpuPollPeriod = std::chrono::milliseconds(40);  // 25 Hz
constexpr std::uint64_t kGpuPcieEveryNPolls = 8;                // ~3 Hz, each call can block ~40 ms

[[nodiscard]] std::uint64_t to_ns(Clock::duration d) noexcept {
  const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(d).count();
  return ns < 0 ? 0 : static_cast<std::uint64_t>(ns);
}

}  // namespace

Sampler::Sampler(FrameRing& ring, ITelemetryProvider& provider, NvmlLibrary* nvml, SamplerConfig config)
    : ring_(ring), provider_(provider), nvml_(nvml), cfg_(config) {
  if (nvml_ != nullptr && cfg_.enable_gpu && cfg_.gpu_index < nvml_->device_count()) {
    gpu_ring_ = std::make_unique<GpuRing>();
  }
}

Sampler::~Sampler() { stop(); }

std::uint64_t Sampler::now_ns() const noexcept { return to_ns(Clock::now() - epoch_); }

void Sampler::start() {
  if (started_) return;
  started_ = true;
  epoch_ = Clock::now();
  unix_start_ns_ = static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count());

  if (gpu_ring_ != nullptr) {
    // Take one synchronous reading so the very first frames already carry GPU data.
    GpuSample first;
    if (nvml_->sample(cfg_.gpu_index, false, first)) (void)gpu_ring_->push(first);
    gpu_thread_ = std::jthread([this](std::stop_token st) { run_gpu(st); });
  }
  thread_ = std::jthread([this](std::stop_token st) { run(st); });
}

void Sampler::stop() {
  if (!started_) return;
  started_ = false;
  thread_.request_stop();
  gpu_thread_.request_stop();
  if (thread_.joinable()) thread_.join();
  if (gpu_thread_.joinable()) gpu_thread_.join();
}

void Sampler::run(std::stop_token stop) {
  PrecisionSleeper sleeper;
  std::uint64_t tick = 0;
  Clock::time_point prev_wake = epoch_;
  bool first = true;

  while (!stop.stop_requested()) {
    Clock::time_point target = epoch_ + kPeriod * static_cast<std::int64_t>(tick);
    sleeper.sleep_until(target);
    if (stop.stop_requested()) break;

    const Clock::time_point wake = Clock::now();
    std::uint32_t flags = 0;

    // Stalled for whole periods? Skip the missed ticks instead of bursting.
    std::uint64_t late_ns = to_ns(wake - target);
    if (late_ns >= kSamplePeriodNs) {
      const std::uint64_t skipped = late_ns / kSamplePeriodNs;
      tick += skipped;
      target = epoch_ + kPeriod * static_cast<std::int64_t>(tick);
      late_ns = to_ns(wake - target);
      missed_.fetch_add(skipped, std::memory_order_relaxed);
      flags |= kFrameMissedTicks;
    }
    if (late_ns >= kSamplePeriodNs / 2) flags |= kFrameLate;

    TelemetryFrame frame;
    frame.timestamp_ns = to_ns(wake - epoch_);
    frame.sequence = ring_.head();  // the sequence push() is about to assign
    frame.flags = flags;
    frame.sample_jitter_ns = saturate_u32(late_ns);

    const std::uint64_t dt_ns = first ? 0 : to_ns(wake - prev_wake);
    prev_wake = wake;
    first = false;

    provider_.sample(frame, tick, dt_ns);

    if (gpu_ring_ != nullptr) {
      GpuSample gpu;
      if (gpu_ring_->latest(gpu)) apply_gpu_sample(gpu, frame);
    }

    frame.sample_cost_ns = saturate_u32(to_ns(Clock::now() - wake));
    (void)ring_.push(frame);

    ticks_.fetch_add(1, std::memory_order_relaxed);
    std::uint64_t seen = max_jitter_ns_.load(std::memory_order_relaxed);
    while (late_ns > seen && !max_jitter_ns_.compare_exchange_weak(seen, late_ns, std::memory_order_relaxed)) {
    }
    ++tick;
  }
}

void Sampler::run_gpu(std::stop_token stop) {
  GpuSample last_pcie;  // most recent valid PCIe reading, re-published between PCIe polls
  std::uint64_t poll = 0;
  Clock::time_point next = Clock::now();

  while (!stop.stop_requested()) {
    const bool include_pcie = (poll % kGpuPcieEveryNPolls) == 0;
    GpuSample sample;
    if (nvml_->sample(cfg_.gpu_index, include_pcie, sample)) {
      if ((sample.valid_fields & kGpuFieldPcie) != 0) {
        last_pcie = sample;
      } else if ((last_pcie.valid_fields & kGpuFieldPcie) != 0) {
        sample.pcie_tx_kbps = last_pcie.pcie_tx_kbps;
        sample.pcie_rx_kbps = last_pcie.pcie_rx_kbps;
        sample.valid_fields |= kGpuFieldPcie;
      }
      (void)gpu_ring_->push(sample);
    }
    ++poll;

    next += kGpuPollPeriod;
    const Clock::time_point now = Clock::now();
    if (next < now) next = now;  // a blocking PCIe query ran long: do not try to catch up
    // Sleep in short slices so stop requests are honoured promptly.
    while (!stop.stop_requested()) {
      const Clock::time_point t = Clock::now();
      if (t >= next) break;
      std::this_thread::sleep_for(std::min<Clock::duration>(next - t, std::chrono::milliseconds(10)));
    }
  }
}

}  // namespace chronotrace
