#include "chronotrace/run_mode.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <thread>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#else
#  include <signal.h>
#  include <spawn.h>
#  include <sys/types.h>
#  include <sys/wait.h>
#  include <unistd.h>

#  include <cerrno>
extern char** environ;
#endif

namespace chronotrace {

// ---- RunRecorder -----------------------------------------------------------------------------------

void RunRecorder::begin(std::uint64_t start_ns) {
  std::lock_guard lock(mu_);
  begun_ = true;
  start_ns_ = start_ns;
  end_ns_ = 0;
}

void RunRecorder::end(std::uint64_t end_ns) {
  std::lock_guard lock(mu_);
  end_ns_ = end_ns;
}

bool RunRecorder::in_window(std::uint64_t ts_ns) const noexcept {
  return begun_ && ts_ns >= start_ns_ && (end_ns_ == 0 || ts_ns <= end_ns_);
}

void RunRecorder::on_frame(const TelemetryFrame& f) {
  std::lock_guard lock(mu_);
  if (!in_window(f.timestamp_ns)) return;

  if (n_ == 0) {
    first_seq_ = f.sequence;
    first_ts_ = f.timestamp_ns;
  }
  last_seq_ = f.sequence;
  last_ts_ = f.timestamp_ns;

  double dt_s = 1.0 / static_cast<double>(kSampleRateHz);
  if (have_prev_ && f.timestamp_ns > prev_ts_) dt_s = std::min(0.1, static_cast<double>(f.timestamp_ns - prev_ts_) * 1e-9);
  have_prev_ = true;
  prev_ts_ = f.timestamp_ns;
  ++n_;

  const double cpu = static_cast<double>(pct_from_x100(f.cpu_total_x100));
  cpu_sum_ += cpu;
  cpu_peak_ = std::max(cpu_peak_, cpu);
  const std::size_t cores = std::min<std::size_t>(f.core_count, kMaxCores);
  cores_ = std::max(cores_, cores);
  for (std::size_t i = 0; i < cores; ++i) core_sum_[i] += static_cast<double>(pct_from_q8(f.core_util_q8[i]));

  ram_sum_ += f.ram_used_mb;
  ram_peak_ = std::max(ram_peak_, static_cast<double>(f.ram_used_mb));
  ram_total_ = std::max(ram_total_, static_cast<double>(f.ram_total_mb));

  if ((f.flags & kFrameDiskValid) != 0) {
    ++disk_n_;
    disk_busy_sum_ += static_cast<double>(pct_from_x100(f.disk_busy_x100));
    disk_read_peak_mbps_ = std::max(disk_read_peak_mbps_, static_cast<double>(f.disk_read_kbps) / 1024.0);
    disk_write_peak_mbps_ = std::max(disk_write_peak_mbps_, static_cast<double>(f.disk_write_kbps) / 1024.0);
  }
  if ((f.flags & kFrameFaultsValid) != 0) {
    ++faults_n_;
    fault_rate_sum_ += f.hard_faults_ps;
    hard_faults_total_ += static_cast<double>(f.hard_faults_ps) * dt_s;
  }
  if ((f.flags & kFrameGpuPresent) != 0) {
    ++gpu_n_;
    gpu_util_sum_ += f.gpu_util_pct;
    gpu_util_peak_ = std::max(gpu_util_peak_, static_cast<double>(f.gpu_util_pct));
    vram_peak_ = std::max(vram_peak_, static_cast<double>(f.gpu_vram_used_mb));
    vram_total_ = std::max(vram_total_, static_cast<double>(f.gpu_vram_total_mb));
    if ((f.flags & kFrameGpuPowerValid) != 0) {
      const double watts = static_cast<double>(f.gpu_power_mw) / 1000.0;
      ++power_n_;
      power_sum_ += watts;
      power_peak_ = std::max(power_peak_, watts);
      energy_j_ += watts * dt_s;
    }
    if (f.gpu_temp_c != kTempUnavailable) {
      temp_peak_ = have_temp_ ? std::max(temp_peak_, static_cast<double>(f.gpu_temp_c)) : static_cast<double>(f.gpu_temp_c);
      have_temp_ = true;
    }
    if ((f.gpu_throttle_flags & kGpuThermalMask) != 0) ++thermal_frames_;
    if ((f.gpu_throttle_flags & kGpuPowerMask) != 0) ++power_throttle_frames_;
  }

  if (frames_.size() < max_frames_) {
    frames_.push_back(f);
  } else {
    truncated_ = true;
  }
}

void RunRecorder::on_anomaly(const proto::AnomalyEvent& event) {
  std::lock_guard lock(mu_);
  if (!in_window(event.timestamp_ns)) return;
  anomalies_.push_back(event);
  const std::size_t kind = static_cast<std::size_t>(event.kind) & 15u;
  if (anomaly_counts_[kind] < 0xFFFF) ++anomaly_counts_[kind];
  ++anomaly_total_;
}

std::vector<TelemetryFrame> RunRecorder::frames() const {
  std::lock_guard lock(mu_);
  return frames_;
}

std::vector<proto::AnomalyEvent> RunRecorder::anomalies() const {
  std::lock_guard lock(mu_);
  return anomalies_;
}

bool RunRecorder::frames_truncated() const {
  std::lock_guard lock(mu_);
  return truncated_;
}

namespace {

// Confidence grows from 50% at the threshold to 99% at `ceiling`.
[[nodiscard]] std::uint8_t confidence(double metric, double threshold, double ceiling = 100.0) noexcept {
  if (ceiling <= threshold) return 75;
  const double t = std::clamp((metric - threshold) / (ceiling - threshold), 0.0, 1.0);
  return static_cast<std::uint8_t>(std::lround(50.0 + 49.0 * t));
}

}  // namespace

proto::RunSummaryPayload RunRecorder::summarize(std::string_view command, std::uint32_t pid, std::int32_t exit_code) const {
  std::lock_guard lock(mu_);

  proto::RunSummaryPayload s{};
  s.start_ns = start_ns_;
  s.end_ns = end_ns_ != 0 ? end_ns_ : last_ts_;
  s.first_sequence = first_seq_;
  s.last_sequence = last_seq_;
  s.frame_count = saturate_u32(n_);
  s.exit_code = exit_code;
  s.pid = pid;
  static_assert(sizeof(s.anomaly_by_kind) == sizeof(std::uint16_t) * 16);
  std::memcpy(s.anomaly_by_kind, anomaly_counts_.data(), sizeof(s.anomaly_by_kind));
  s.anomaly_total = saturate_u16(anomaly_total_);
  proto::set_text(s.command, command);

  if (n_ == 0) {
    s.bottleneck = static_cast<std::uint8_t>(proto::Bottleneck::None);
    proto::set_text(s.explanation, "No telemetry frames were captured during the run (it finished too quickly).");
    return s;
  }

  const double n = static_cast<double>(n_);
  const double cpu_avg = cpu_sum_ / n;
  double hot_avg = 0.0;
  std::size_t hot_core = 0;
  for (std::size_t i = 0; i < cores_; ++i) {
    const double avg = core_sum_[i] / n;
    if (avg > hot_avg) {
      hot_avg = avg;
      hot_core = i;
    }
  }
  const double ram_avg = ram_sum_ / n;
  const double gpu_avg = gpu_n_ > 0 ? gpu_util_sum_ / static_cast<double>(gpu_n_) : 0.0;
  const double disk_busy_avg = disk_n_ > 0 ? disk_busy_sum_ / static_cast<double>(disk_n_) : 0.0;
  const double fault_avg = faults_n_ > 0 ? fault_rate_sum_ / static_cast<double>(faults_n_) : 0.0;
  const double thermal_frac = static_cast<double>(thermal_frames_) / n;
  const double power_frac = static_cast<double>(power_throttle_frames_) / n;
  const double vram_frac = vram_total_ > 0.0 ? vram_peak_ / vram_total_ : 0.0;
  const double ram_frac = ram_total_ > 0.0 ? ram_peak_ / ram_total_ : 0.0;
  const bool cpu_throttled = anomaly_counts_[static_cast<std::size_t>(proto::AnomalyKind::CpuThermalThrottle)] > 0;

  s.cpu_avg_pct = static_cast<float>(cpu_avg);
  s.cpu_peak_pct = static_cast<float>(cpu_peak_);
  s.hottest_core_avg_pct = static_cast<float>(hot_avg);
  s.hottest_core = static_cast<std::uint16_t>(hot_core);
  s.ram_avg_mb = static_cast<float>(ram_avg);
  s.ram_peak_mb = static_cast<float>(ram_peak_);
  s.disk_read_peak_mbps = static_cast<float>(disk_read_peak_mbps_);
  s.disk_write_peak_mbps = static_cast<float>(disk_write_peak_mbps_);
  s.gpu_util_avg_pct = static_cast<float>(gpu_avg);
  s.gpu_util_peak_pct = static_cast<float>(gpu_util_peak_);
  s.vram_peak_mb = static_cast<float>(vram_peak_);
  s.gpu_power_avg_w = power_n_ > 0 ? static_cast<float>(power_sum_ / static_cast<double>(power_n_)) : 0.0f;
  s.gpu_power_peak_w = static_cast<float>(power_peak_);
  s.gpu_temp_peak_c = have_temp_ ? static_cast<float>(temp_peak_) : 0.0f;
  s.gpu_energy_joules = static_cast<float>(energy_j_);
  s.hard_faults_total = saturate_u32(static_cast<std::uint64_t>(hard_faults_total_));

  // Verdict: the first rule that matches wins; the order encodes "most specific /
  // most actionable first" (throttling explains slowness regardless of load).
  proto::Bottleneck verdict = proto::Bottleneck::None;
  std::uint8_t conf = 50;
  char text[192];
  text[0] = '\0';

  if (thermal_frac >= 0.10 || (cpu_throttled && cpu_avg >= 50.0)) {
    verdict = proto::Bottleneck::ThermalThrottled;
    conf = confidence(std::max(thermal_frac * 100.0, 10.0), 10.0, 60.0);
    if (thermal_frac >= 0.10) {
      std::snprintf(text, sizeof(text), "The GPU was thermally throttled for %.0f%% of the run (peak %.0f C); expect lower clocks than rated.",
                    thermal_frac * 100.0, temp_peak_);
    } else {
      std::snprintf(text, sizeof(text), "CPU frequency collapsed under load (avg %.0f%% busy): the CPU is thermally throttled.", cpu_avg);
    }
  } else if (power_frac >= 0.10) {
    verdict = proto::Bottleneck::PowerThrottled;
    conf = confidence(power_frac * 100.0, 10.0, 60.0);
    std::snprintf(text, sizeof(text), "The GPU hit its power limit for %.0f%% of the run (peak %.0f W).", power_frac * 100.0, power_peak_);
  } else if (vram_frac >= 0.92) {
    verdict = proto::Bottleneck::VramPressure;
    conf = confidence(vram_frac * 100.0, 92.0);
    std::snprintf(text, sizeof(text), "VRAM peaked at %.0f of %.0f MB (%.0f%%); allocations are close to the card's limit.", vram_peak_, vram_total_, vram_frac * 100.0);
  } else if (ram_frac >= 0.92 || fault_avg >= 200.0) {
    verdict = proto::Bottleneck::MemoryPressure;
    conf = ram_frac >= 0.92 ? confidence(ram_frac * 100.0, 92.0) : confidence(fault_avg, 200.0, 2000.0);
    std::snprintf(text, sizeof(text), "RAM peaked at %.0f%% of %.0f MB with %.0f hard page faults/s on average: the system was short on memory.",
                  ram_frac * 100.0, ram_total_, fault_avg);
  } else if (gpu_n_ > 0 && gpu_avg >= 85.0) {
    verdict = proto::Bottleneck::GpuBound;
    conf = confidence(gpu_avg, 85.0);
    std::snprintf(text, sizeof(text), "GPU utilisation averaged %.0f%% (peak %.0f%%): the workload is GPU-bound.", gpu_avg, gpu_util_peak_);
  } else if (disk_busy_avg >= 80.0) {
    verdict = proto::Bottleneck::DiskBound;
    conf = confidence(disk_busy_avg, 80.0);
    std::snprintf(text, sizeof(text), "The busiest disk was %.0f%% utilised on average (peaks %.0f MB/s read, %.0f MB/s write): I/O-bound.",
                  disk_busy_avg, disk_read_peak_mbps_, disk_write_peak_mbps_);
  } else if (cores_ >= 3 && hot_avg >= 90.0 && cpu_avg < 50.0) {
    verdict = proto::Bottleneck::SingleThreadBound;
    conf = confidence(hot_avg, 90.0);
    std::snprintf(text, sizeof(text), "Core %zu averaged %.0f%% while the whole CPU averaged only %.0f%%: one thread is the limit.", hot_core, hot_avg, cpu_avg);
  } else if (cpu_avg >= 80.0) {
    verdict = proto::Bottleneck::CpuBound;
    conf = confidence(cpu_avg, 80.0);
    std::snprintf(text, sizeof(text), "CPU averaged %.0f%% across %zu logical cores (peak %.0f%%): the workload is CPU-bound.", cpu_avg, cores_, cpu_peak_);
  } else if (cpu_avg < 10.0 && gpu_avg < 10.0 && disk_busy_avg < 20.0) {
    verdict = proto::Bottleneck::Idle;
    conf = confidence(10.0 - cpu_avg, 0.0, 10.0);
    std::snprintf(text, sizeof(text), "The machine was mostly idle (CPU %.0f%%, GPU %.0f%%): the command spent its time waiting on I/O, the network or sleeps.", cpu_avg, gpu_avg);
  } else {
    std::snprintf(text, sizeof(text), "No single resource was saturated (CPU %.0f%%, GPU %.0f%%, disk %.0f%% busy).", cpu_avg, gpu_avg, disk_busy_avg);
  }

  s.bottleneck = static_cast<std::uint8_t>(verdict);
  s.bottleneck_confidence_pct = conf;
  proto::set_text(s.explanation, text);
  return s;
}

proto::RunStatusPayload make_run_status(proto::RunState state, std::uint32_t pid, std::int32_t exit_code, std::uint64_t start_ns,
                                        std::uint64_t end_ns, std::string_view command) {
  proto::RunStatusPayload p{};
  p.pid = pid;
  p.exit_code = exit_code;
  p.state = static_cast<std::uint8_t>(state);
  p.start_ns = start_ns;
  p.end_ns = end_ns;
  proto::set_text(p.command, command);
  return p;
}

void print_run_summary(const proto::RunSummaryPayload& s, std::FILE* out) {
  const double duration = static_cast<double>(s.end_ns >= s.start_ns ? s.end_ns - s.start_ns : 0) * 1e-9;
  std::fprintf(out, "\n== ChronoTrace post-mortem ==\n");
  std::fprintf(out, "command   : %s\n", std::string(proto::get_text(s.command)).c_str());
  std::fprintf(out, "exit code : %d   duration: %.2f s   frames: %u\n", s.exit_code, duration, s.frame_count);
  std::fprintf(out, "verdict   : %s (confidence %u%%)\n", std::string(proto::to_string(static_cast<proto::Bottleneck>(s.bottleneck))).c_str(),
               static_cast<unsigned>(s.bottleneck_confidence_pct));
  std::fprintf(out, "            %s\n", std::string(proto::get_text(s.explanation)).c_str());
  std::fprintf(out, "cpu       : avg %.1f%%  peak %.1f%%  hottest core #%u avg %.1f%%\n", static_cast<double>(s.cpu_avg_pct),
               static_cast<double>(s.cpu_peak_pct), static_cast<unsigned>(s.hottest_core), static_cast<double>(s.hottest_core_avg_pct));
  std::fprintf(out, "memory    : avg %.0f MB  peak %.0f MB  hard faults %u\n", static_cast<double>(s.ram_avg_mb),
               static_cast<double>(s.ram_peak_mb), s.hard_faults_total);
  std::fprintf(out, "disk      : peak read %.1f MB/s  write %.1f MB/s\n", static_cast<double>(s.disk_read_peak_mbps),
               static_cast<double>(s.disk_write_peak_mbps));
  if (s.gpu_util_peak_pct > 0.0f || s.vram_peak_mb > 0.0f) {
    std::fprintf(out, "gpu       : util avg %.1f%% peak %.1f%%  vram peak %.0f MB  power avg %.0f W peak %.0f W  temp peak %.0f C  energy %.0f J\n",
                 static_cast<double>(s.gpu_util_avg_pct), static_cast<double>(s.gpu_util_peak_pct), static_cast<double>(s.vram_peak_mb),
                 static_cast<double>(s.gpu_power_avg_w), static_cast<double>(s.gpu_power_peak_w), static_cast<double>(s.gpu_temp_peak_c),
                 static_cast<double>(s.gpu_energy_joules));
  }
  std::fprintf(out, "anomalies : %u", static_cast<unsigned>(s.anomaly_total));
  for (std::size_t k = 1; k < proto::kAnomalyKindCount; ++k) {
    if (s.anomaly_by_kind[k] != 0) {
      std::fprintf(out, "  %s=%u", std::string(proto::to_string(static_cast<proto::AnomalyKind>(k))).c_str(),
                   static_cast<unsigned>(s.anomaly_by_kind[k]));
    }
  }
  std::fprintf(out, "\n");
}

// ---- ChildProcess -------------------------------------------------------------------------------------

#if defined(_WIN32)

namespace {

// Inverse of CommandLineToArgvW's parsing rules.
[[nodiscard]] std::string quote_windows_arg(const std::string& arg) {
  if (!arg.empty() && arg.find_first_of(" \t\n\v\"") == std::string::npos) return arg;
  std::string out = "\"";
  std::size_t backslashes = 0;
  for (const char c : arg) {
    if (c == '\\') {
      ++backslashes;
      continue;
    }
    if (c == '"') {
      out.append(backslashes * 2 + 1, '\\');
      out.push_back('"');
    } else {
      out.append(backslashes, '\\');
      out.push_back(c);
    }
    backslashes = 0;
  }
  out.append(backslashes * 2, '\\');
  out.push_back('"');
  return out;
}

}  // namespace

struct ChildProcess::Impl {
  HANDLE process = nullptr;
  DWORD pid = 0;
  bool exited = false;
  int exit_code = 0;
  int terminate_calls = 0;
  ~Impl() {
    if (process != nullptr) ::CloseHandle(process);
  }
};

ChildProcess::ChildProcess(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
ChildProcess::~ChildProcess() = default;

std::unique_ptr<ChildProcess> ChildProcess::launch(const std::vector<std::string>& argv, std::string& error) {
  if (argv.empty()) {
    error = "no command given";
    return nullptr;
  }
  std::string cmdline;
  for (std::size_t i = 0; i < argv.size(); ++i) {
    if (i != 0) cmdline.push_back(' ');
    cmdline += quote_windows_arg(argv[i]);
  }

  STARTUPINFOA si{};
  si.cb = sizeof(si);
  si.dwFlags = STARTF_USESTDHANDLES;
  si.hStdInput = ::GetStdHandle(STD_INPUT_HANDLE);
  si.hStdOutput = ::GetStdHandle(STD_OUTPUT_HANDLE);
  si.hStdError = ::GetStdHandle(STD_ERROR_HANDLE);
  PROCESS_INFORMATION pi{};
  std::vector<char> buffer(cmdline.begin(), cmdline.end());
  buffer.push_back('\0');  // CreateProcessA may modify the command line

  if (!::CreateProcessA(nullptr, buffer.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi)) {
    error = "CreateProcess failed for '" + argv[0] + "' (error " + std::to_string(::GetLastError()) + ")";
    return nullptr;
  }
  ::CloseHandle(pi.hThread);
  auto impl = std::make_unique<Impl>();
  impl->process = pi.hProcess;
  impl->pid = pi.dwProcessId;
  return std::unique_ptr<ChildProcess>(new ChildProcess(std::move(impl)));
}

std::uint32_t ChildProcess::pid() const noexcept { return impl_->pid; }

bool ChildProcess::wait(std::uint32_t timeout_ms, int& exit_code) {
  if (impl_->exited) {
    exit_code = impl_->exit_code;
    return true;
  }
  const DWORD rc = ::WaitForSingleObject(impl_->process, timeout_ms);
  if (rc != WAIT_OBJECT_0) return false;
  DWORD code = 0;
  ::GetExitCodeProcess(impl_->process, &code);
  impl_->exited = true;
  impl_->exit_code = static_cast<int>(code);
  exit_code = impl_->exit_code;
  return true;
}

void ChildProcess::terminate() {
  if (impl_->exited) return;
  ++impl_->terminate_calls;
  ::TerminateProcess(impl_->process, 1);  // Windows has no polite SIGTERM equivalent for arbitrary console programs
}

#else  // POSIX

struct ChildProcess::Impl {
  pid_t pid = -1;
  bool exited = false;
  int exit_code = 0;
  int terminate_calls = 0;
};

ChildProcess::ChildProcess(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

ChildProcess::~ChildProcess() {
  if (impl_ && !impl_->exited && impl_->pid > 0) {
    ::kill(impl_->pid, SIGKILL);
    int status = 0;
    ::waitpid(impl_->pid, &status, 0);
  }
}

std::unique_ptr<ChildProcess> ChildProcess::launch(const std::vector<std::string>& argv, std::string& error) {
  if (argv.empty()) {
    error = "no command given";
    return nullptr;
  }
  std::vector<char*> args;
  args.reserve(argv.size() + 1);
  for (const std::string& a : argv) args.push_back(const_cast<char*>(a.c_str()));
  args.push_back(nullptr);

  pid_t pid = -1;
  const int rc = ::posix_spawnp(&pid, args[0], nullptr, nullptr, args.data(), environ);
  if (rc != 0) {
    error = "cannot execute '" + argv[0] + "': " + std::strerror(rc);
    return nullptr;
  }
  auto impl = std::make_unique<Impl>();
  impl->pid = pid;
  return std::unique_ptr<ChildProcess>(new ChildProcess(std::move(impl)));
}

std::uint32_t ChildProcess::pid() const noexcept { return static_cast<std::uint32_t>(impl_->pid); }

bool ChildProcess::wait(std::uint32_t timeout_ms, int& exit_code) {
  if (impl_->exited) {
    exit_code = impl_->exit_code;
    return true;
  }
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  for (;;) {
    int status = 0;
    const pid_t r = ::waitpid(impl_->pid, &status, WNOHANG);
    if (r == impl_->pid) {
      impl_->exited = true;
      if (WIFEXITED(status)) {
        impl_->exit_code = WEXITSTATUS(status);
      } else if (WIFSIGNALED(status)) {
        impl_->exit_code = 128 + WTERMSIG(status);
      } else {
        impl_->exit_code = 1;
      }
      exit_code = impl_->exit_code;
      return true;
    }
    if (r < 0 && errno != EINTR) {  // child vanished (e.g. SIGCHLD ignored): treat as failed
      impl_->exited = true;
      impl_->exit_code = 1;
      exit_code = 1;
      return true;
    }
    if (std::chrono::steady_clock::now() >= deadline) return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
}

void ChildProcess::terminate() {
  if (impl_->exited) return;
  ::kill(impl_->pid, impl_->terminate_calls == 0 ? SIGTERM : SIGKILL);
  ++impl_->terminate_calls;
}

#endif

}  // namespace chronotrace
