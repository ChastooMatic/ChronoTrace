// ChronoTrace - `chronotrace run -- <command>` support.
//
//   * ChildProcess   launches the wrapped command (posix_spawnp / CreateProcess)
//                    inheriting stdin/stdout/stderr.
//   * RunRecorder    an IFrameSink that captures every frame and anomaly inside
//                    the command's execution window (not limited to the 5-minute
//                    ring) and accumulates running statistics in O(1) memory.
//   * summarize()    turns those statistics into a RunSummaryPayload including a
//                    bottleneck verdict with a confidence score and a one-line
//                    explanation.

#pragma once

#include <array>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "chronotrace/hub.hpp"
#include "chronotrace/protocol.hpp"

namespace chronotrace {

class RunRecorder final : public IFrameSink {
 public:
  // `max_frames` caps the stored frames (default one hour at 100 Hz, ~69 MB);
  // statistics keep accumulating after the cap is reached.
  explicit RunRecorder(std::size_t max_frames = 360'000) : max_frames_(max_frames) {}

  // Session-relative window of the run. end() with end_ns == 0 leaves it open.
  void begin(std::uint64_t start_ns);
  void end(std::uint64_t end_ns);

  void on_frame(const TelemetryFrame& frame) override;
  void on_anomaly(const proto::AnomalyEvent& event) override;

  [[nodiscard]] proto::RunSummaryPayload summarize(std::string_view command, std::uint32_t pid,
                                                   std::int32_t exit_code) const;
  [[nodiscard]] std::vector<TelemetryFrame> frames() const;
  [[nodiscard]] std::vector<proto::AnomalyEvent> anomalies() const;
  [[nodiscard]] bool frames_truncated() const;

 private:
  [[nodiscard]] bool in_window(std::uint64_t ts_ns) const noexcept;

  mutable std::mutex mu_;
  std::size_t max_frames_;
  bool begun_ = false;
  std::uint64_t start_ns_ = 0;
  std::uint64_t end_ns_ = 0;

  std::uint64_t n_ = 0;
  std::uint64_t first_seq_ = 0;
  std::uint64_t last_seq_ = 0;
  std::uint64_t first_ts_ = 0;
  std::uint64_t last_ts_ = 0;
  bool have_prev_ = false;
  std::uint64_t prev_ts_ = 0;

  double cpu_sum_ = 0.0;
  double cpu_peak_ = 0.0;
  std::size_t cores_ = 0;
  std::array<double, kMaxCores> core_sum_{};
  double ram_sum_ = 0.0;
  double ram_peak_ = 0.0;
  double ram_total_ = 0.0;
  std::uint64_t disk_n_ = 0;
  double disk_busy_sum_ = 0.0;
  double disk_read_peak_mbps_ = 0.0;
  double disk_write_peak_mbps_ = 0.0;
  std::uint64_t faults_n_ = 0;
  double fault_rate_sum_ = 0.0;
  double hard_faults_total_ = 0.0;
  std::uint64_t gpu_n_ = 0;
  double gpu_util_sum_ = 0.0;
  double gpu_util_peak_ = 0.0;
  double vram_peak_ = 0.0;
  double vram_total_ = 0.0;
  std::uint64_t power_n_ = 0;
  double power_sum_ = 0.0;
  double power_peak_ = 0.0;
  double energy_j_ = 0.0;
  bool have_temp_ = false;
  double temp_peak_ = 0.0;
  std::uint64_t thermal_frames_ = 0;
  std::uint64_t power_throttle_frames_ = 0;
  std::array<std::uint16_t, 16> anomaly_counts_{};
  std::uint32_t anomaly_total_ = 0;

  bool truncated_ = false;
  std::vector<TelemetryFrame> frames_;
  std::vector<proto::AnomalyEvent> anomalies_;
};

// Builds the RunStatusPayload broadcast to dashboards.
[[nodiscard]] proto::RunStatusPayload make_run_status(proto::RunState state, std::uint32_t pid, std::int32_t exit_code,
                                                      std::uint64_t start_ns, std::uint64_t end_ns,
                                                      std::string_view command);

// Prints the verdict and key numbers (to stderr by the CLI).
void print_run_summary(const proto::RunSummaryPayload& summary, std::FILE* out);

class ChildProcess {
 public:
  // Starts the command; returns nullptr and fills `error` if it cannot be launched.
  [[nodiscard]] static std::unique_ptr<ChildProcess> launch(const std::vector<std::string>& argv, std::string& error);

  ChildProcess(const ChildProcess&) = delete;
  ChildProcess& operator=(const ChildProcess&) = delete;
  ~ChildProcess();

  [[nodiscard]] std::uint32_t pid() const noexcept;

  // Waits up to `timeout_ms` for the child to exit. Returns true (and sets
  // exit_code) once it has: the exit status, or 128 + signal on POSIX.
  [[nodiscard]] bool wait(std::uint32_t timeout_ms, int& exit_code);

  // First call asks the child to stop (SIGTERM / TerminateProcess); further
  // calls force-kill it.
  void terminate();

 private:
  struct Impl;
  explicit ChildProcess(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

}  // namespace chronotrace
