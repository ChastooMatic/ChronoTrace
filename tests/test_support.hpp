// Shared helpers for the ChronoTrace test suites.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

#include "chronotrace/anomaly.hpp"
#include "chronotrace/frame.hpp"
#include "chronotrace/protocol.hpp"

namespace ct_test {

using namespace chronotrace;

// The whole suite assumes the documented 100 Hz sampling grid.
static_assert(kSamplePeriodNs == 10'000'000, "tests assume a 10 ms sample period (100 Hz)");
inline constexpr std::uint64_t kPeriodNsU = 10'000'000;

[[nodiscard]] inline std::span<const std::byte> bytes_of(const std::vector<std::byte>& v) noexcept {
  return {v.data(), v.size()};
}

// An all-quiet frame on the 100 Hz grid: every optional metric flagged absent.
[[nodiscard]] inline TelemetryFrame make_frame(std::uint64_t tick) {
  TelemetryFrame f{};
  f.timestamp_ns = tick * kPeriodNsU;
  f.sequence = tick;
  f.core_count = 4;
  f.cpu_temp_x10 = kTempUnavailable;
  f.gpu_temp_c = kTempUnavailable;
  return f;
}

[[nodiscard]] inline bool same_bytes(const TelemetryFrame& a, const TelemetryFrame& b) noexcept {
  return std::memcmp(&a, &b, sizeof(TelemetryFrame)) == 0;
}

[[nodiscard]] inline bool same_bytes(const proto::AnomalyEvent& a, const proto::AnomalyEvent& b) noexcept {
  return std::memcmp(&a, &b, sizeof(proto::AnomalyEvent)) == 0;
}

inline void set_core(TelemetryFrame& f, std::size_t core, double pct) {
  f.core_util_q8[core] = q8_from_pct(pct);
}

// Drives an AnomalyDetector with consecutive frames on the 100 Hz grid.
class Harness {
 public:
  explicit Harness(const AnomalyConfig& cfg = {}) : det_(cfg) {}

  // Feeds `frames` frames. `fn(frame, i)` customises each one; `i` counts from 0
  // within this call. Timestamps continue where the previous call stopped, plus
  // any skew added through skew_ns.
  template <typename Fn>
  void run(std::uint64_t frames, Fn&& fn) {
    for (std::uint64_t i = 0; i < frames; ++i) {
      TelemetryFrame f = make_frame(tick_++);
      f.timestamp_ns += skew_ns;
      fn(f, i);
      det_.process(f, events);
    }
  }

  void idle(std::uint64_t frames) {
    run(frames, [](TelemetryFrame&, std::uint64_t) {});
  }

  [[nodiscard]] std::uint64_t tick() const noexcept { return tick_; }
  [[nodiscard]] AnomalyDetector& detector() noexcept { return det_; }

  [[nodiscard]] std::size_t count(proto::AnomalyKind kind) const {
    std::size_t n = 0;
    for (const auto& e : events) n += e.kind == kind ? 1u : 0u;
    return n;
  }

  std::vector<proto::AnomalyEvent> events;
  std::uint64_t skew_ns = 0;

 private:
  AnomalyDetector det_;
  std::uint64_t tick_ = 0;
};

}  // namespace ct_test
