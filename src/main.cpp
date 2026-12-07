// chronotrace - 100 Hz system & GPU telemetry profiler.
//
//   chronotrace serve [options]               live dashboard + 5-minute rewindable history
//   chronotrace run [options] -- <cmd> [args] profile a command, then write a post-mortem
//   chronotrace info <file.ctrace>            summarise a saved trace
//   chronotrace version | help

#include <algorithm>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <memory>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include "chronotrace/provider.hpp"
#include "chronotrace/run_mode.hpp"
#include "chronotrace/session.hpp"
#include "chronotrace/trace_file.hpp"

#ifndef CHRONOTRACE_VERSION_STRING
#define CHRONOTRACE_VERSION_STRING "0"
#endif

namespace {

using namespace chronotrace;

volatile std::sig_atomic_t g_signals = 0;
void on_signal(int) { g_signals = g_signals + 1; }

struct Options {
  bool help = false;
  std::uint16_t port = 7878;
  std::string bind = "127.0.0.1";
  bool gpu = true;
  std::uint32_t gpu_index = 0;
  bool ui = true;
  bool hold = false;
  bool stats = false;
  std::string out_dir = ".";
  std::uint32_t max_trace_minutes = 60;
  std::vector<std::string> allowed_origins;
  std::vector<std::string> command;
  std::vector<std::string> positional;
};

void print_usage(std::FILE* out) {
  std::fputs(
      "chronotrace " CHRONOTRACE_VERSION_STRING " - 100 Hz system & GPU telemetry profiler\n"
      "\n"
      "USAGE\n"
      "  chronotrace serve [options]\n"
      "  chronotrace run [options] -- <command> [args...]\n"
      "  chronotrace info <file.ctrace>\n"
      "  chronotrace version | help\n"
      "\n"
      "OPTIONS (serve and run)\n"
      "  --port <n>              dashboard / WebSocket port (default 7878, 0 = any free port)\n"
      "  --bind <address>        listen address (default 127.0.0.1; use 0.0.0.0 to expose on the network)\n"
      "  --allow-origin <url>    additionally accept WebSocket clients from this Origin (repeatable)\n"
      "  --gpu <index>           NVIDIA GPU to monitor (default 0)\n"
      "  --no-gpu                do not load NVML\n"
      "\n"
      "OPTIONS (serve)\n"
      "  --stats                 print ChronoTrace's own CPU overhead every 5 seconds\n"
      "\n"
      "OPTIONS (run)\n"
      "  --no-ui                 do not start the HTTP/WebSocket server\n"
      "  --hold                  keep serving after the command exits (Ctrl+C to quit)\n"
      "  --out <dir>             where to write the .ctrace / .report.json / .report.md (default .)\n"
      "  --max-trace-minutes <n> cap on frames stored for the .ctrace file (default 60)\n"
      "\n"
      "The dashboard is served at http://<bind>:<port>/ ; the wrapped command's exit code is returned.\n",
      out);
}

bool parse_uint(const char* text, unsigned long max_value, unsigned long& out) {
  if (text == nullptr || *text == '\0') return false;
  char* end = nullptr;
  const unsigned long v = std::strtoul(text, &end, 10);
  if (*end != '\0' || v > max_value) return false;
  out = v;
  return true;
}

// Parses options from argv[first..]. With allow_command, "--" starts the wrapped command.
bool parse_options(int argc, char** argv, int first, bool allow_command, Options& o, std::string& error) {
  for (int i = first; i < argc; ++i) {
    const std::string arg = argv[i];
    auto value = [&](const char* name) -> const char* {
      if (i + 1 >= argc) {
        error = std::string("missing value for ") + name;
        return nullptr;
      }
      return argv[++i];
    };

    if (arg == "--") {
      if (!allow_command) {
        error = "unexpected '--' (only `run` takes a command)";
        return false;
      }
      for (int j = i + 1; j < argc; ++j) o.command.emplace_back(argv[j]);
      return true;
    }
    if (arg == "-h" || arg == "--help") {
      o.help = true;
    } else if (arg == "--port") {
      const char* v = value("--port");
      unsigned long n = 0;
      if (v == nullptr) return false;
      if (!parse_uint(v, 65535, n)) {
        error = "--port expects a number between 0 and 65535";
        return false;
      }
      o.port = static_cast<std::uint16_t>(n);
    } else if (arg == "--bind") {
      const char* v = value("--bind");
      if (v == nullptr) return false;
      o.bind = v;
    } else if (arg == "--allow-origin") {
      const char* v = value("--allow-origin");
      if (v == nullptr) return false;
      o.allowed_origins.emplace_back(v);
    } else if (arg == "--gpu") {
      const char* v = value("--gpu");
      unsigned long n = 0;
      if (v == nullptr) return false;
      if (!parse_uint(v, 64, n)) {
        error = "--gpu expects a device index";
        return false;
      }
      o.gpu_index = static_cast<std::uint32_t>(n);
    } else if (arg == "--no-gpu") {
      o.gpu = false;
    } else if (arg == "--stats") {
      o.stats = true;
    } else if (arg == "--no-ui") {
      o.ui = false;
    } else if (arg == "--hold") {
      o.hold = true;
    } else if (arg == "--out") {
      const char* v = value("--out");
      if (v == nullptr) return false;
      o.out_dir = v;
    } else if (arg == "--max-trace-minutes") {
      const char* v = value("--max-trace-minutes");
      unsigned long n = 0;
      if (v == nullptr) return false;
      if (!parse_uint(v, 24 * 60, n) || n == 0) {
        error = "--max-trace-minutes expects a number between 1 and 1440";
        return false;
      }
      o.max_trace_minutes = static_cast<std::uint32_t>(n);
    } else if (!arg.empty() && arg[0] == '-') {
      error = "unknown option '" + arg + "'";
      return false;
    } else {
      o.positional.push_back(arg);
    }
  }
  return true;
}

SessionOptions make_session_options(const Options& o, bool wrapper_mode, bool enable_server) {
  SessionOptions so;
  so.enable_gpu = o.gpu;
  so.gpu_index = o.gpu_index;
  so.enable_server = enable_server;
  so.server.bind_address = o.bind;
  so.server.port = o.port;
  so.server.allowed_origins = o.allowed_origins;
  so.wrapper_mode = wrapper_mode;
  return so;
}

void install_signal_handlers() {
  std::signal(SIGINT, on_signal);
  std::signal(SIGTERM, on_signal);
}

void print_banner(Session& session, bool serving) {
  const SessionInfo& info = session.info();
  std::fprintf(stderr, "ChronoTrace %s | %s | %s | %u logical cores\n", CHRONOTRACE_VERSION_STRING, info.host.hostname.c_str(),
               info.host.cpu_name.c_str(), static_cast<unsigned>(info.host.core_count));
  std::fprintf(stderr, "OS: %s\nGPU: %s\n", info.host.os_name.c_str(), session.gpu_status().c_str());
  std::fprintf(stderr, "Sampling at %u Hz, %zu-frame ring (%.1f MB, 5 minutes of history)\n", static_cast<unsigned>(kSampleRateHz),
               kRingCapacity, static_cast<double>(FrameRing::memory_bytes()) / 1e6);
  if (serving && session.server() != nullptr) {
    const std::string& bind = session.options().server.bind_address;
    const char* shown = (bind == "0.0.0.0" || bind == "::") ? "127.0.0.1" : bind.c_str();
    std::fprintf(stderr, "Dashboard: http://%s:%u/   (WebSocket ws://%s:%u/ws)\n", shown,
                 static_cast<unsigned>(session.server()->port()), shown, static_cast<unsigned>(session.server()->port()));
    if (bind != "127.0.0.1" && bind != "localhost" && bind != "::1") {
      std::fprintf(stderr, "WARNING: listening on %s - anyone who can reach this port can read your telemetry.\n", bind.c_str());
    }
  }
}

// ---- serve ------------------------------------------------------------------------------------

int run_serve(const Options& o) {
  Session session(make_session_options(o, /*wrapper_mode=*/false, /*enable_server=*/true));
  std::string error;
  if (!session.start(error)) {
    std::fprintf(stderr, "chronotrace: %s\n", error.c_str());
    return 1;
  }
  install_signal_handlers();
  print_banner(session, true);
  std::fprintf(stderr, "Press Ctrl+C to stop.\n");

  double last_cpu = process_cpu_seconds();
  auto last_wall = std::chrono::steady_clock::now();
  auto next_stats = last_wall + std::chrono::seconds(5);
  const unsigned cores = std::max<unsigned>(session.info().host.core_count, 1);

  while (g_signals == 0) {
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    if (!o.stats) continue;
    const auto now = std::chrono::steady_clock::now();
    if (now < next_stats) continue;
    const double cpu = process_cpu_seconds();
    const double wall = std::chrono::duration<double>(now - last_wall).count();
    const double one_core = wall > 0 ? 100.0 * (cpu - last_cpu) / wall : 0.0;
    std::fprintf(stderr, "[stats] overhead %.2f%% of one core (%.3f%% of the machine) | frames %llu | missed ticks %llu | max jitter %.2f ms | clients %zu\n",
                 one_core, one_core / cores, static_cast<unsigned long long>(session.ring().head()),
                 static_cast<unsigned long long>(session.sampler().missed_ticks()),
                 static_cast<double>(session.sampler().max_jitter_ns()) / 1e6,
                 session.server() != nullptr ? session.server()->client_count() : std::size_t{0});
    last_cpu = cpu;
    last_wall = now;
    next_stats = now + std::chrono::seconds(5);
  }
  std::fprintf(stderr, "\nstopping...\n");
  session.stop();
  return 0;
}

// ---- run -- <command> -----------------------------------------------------------------------------

std::string join_command(const std::vector<std::string>& argv) {
  std::string out;
  for (std::size_t i = 0; i < argv.size(); ++i) {
    if (i != 0) out.push_back(' ');
    const bool needs_quotes = argv[i].find_first_of(" \t\"") != std::string::npos;
    out += needs_quotes ? "\"" + argv[i] + "\"" : argv[i];
  }
  return out;
}

std::string safe_stem(const std::string& program) {
  std::string stem = std::filesystem::path(program).stem().string();
  for (char& c : stem) {
    const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
    if (!ok) c = '_';
  }
  if (stem.empty()) stem = "command";
  if (stem.size() > 40) stem.resize(40);
  return stem;
}

std::string timestamp_string() {
  const std::time_t t = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
  std::tm tm{};
#if defined(_WIN32)
  localtime_s(&tm, &t);
#else
  localtime_r(&t, &tm);
#endif
  char buf[32];
  std::strftime(buf, sizeof(buf), "%Y%m%d-%H%M%S", &tm);
  return buf;
}

int run_wrapper(const Options& o) {
  if (o.command.empty()) {
    std::fprintf(stderr, "chronotrace run: no command given. Usage: chronotrace run [options] -- <command> [args...]\n");
    return 2;
  }

  Session session(make_session_options(o, /*wrapper_mode=*/true, /*enable_server=*/o.ui));
  std::string error;
  if (!session.start(error)) {
    std::fprintf(stderr, "chronotrace: %s\n", error.c_str());
    return 1;
  }
  install_signal_handlers();
  print_banner(session, o.ui);

  const std::size_t max_frames = static_cast<std::size_t>(o.max_trace_minutes) * 60u * kSampleRateHz;
  RunRecorder recorder(max_frames);
  session.hub().add_sink(&recorder);

  const std::string command_text = join_command(o.command);
  const std::uint64_t start_ns = session.sampler().now_ns();
  recorder.begin(start_ns);

  std::string launch_error;
  std::unique_ptr<ChildProcess> child = ChildProcess::launch(o.command, launch_error);
  if (!child) {
    std::fprintf(stderr, "chronotrace: %s\n", launch_error.c_str());
    session.hub().set_run_status(make_run_status(proto::RunState::LaunchFailed, 0, 127, start_ns, session.sampler().now_ns(), command_text));
    session.hub().remove_sink(&recorder);
    session.stop();
    return 127;
  }
  session.hub().set_run_status(make_run_status(proto::RunState::Running, child->pid(), 0, start_ns, 0, command_text));
  std::fprintf(stderr, "Profiling pid %u: %s\n", static_cast<unsigned>(child->pid()), command_text.c_str());

  int exit_code = 0;
  bool killed = false;
  int handled_signals = 0;
  while (!child->wait(100, exit_code)) {
    // The terminal delivers the first Ctrl+C to the child as well; we only step in on the next ones.
    const int signals = static_cast<int>(g_signals);
    if (signals >= 2 && signals > handled_signals) {
      child->terminate();
      killed = true;
      handled_signals = signals;
    }
  }

  const std::uint64_t end_ns = session.sampler().now_ns();
  recorder.end(end_ns);
  (void)session.hub().wait_processed(session.ring().head(), std::chrono::milliseconds(2000));

  const proto::RunSummaryPayload summary = recorder.summarize(command_text, child->pid(), exit_code);
  const std::vector<TelemetryFrame> frames = recorder.frames();
  const std::vector<proto::AnomalyEvent> anomalies = recorder.anomalies();
  const proto::HelloPayload hello = session.hub().make_hello();

  session.hub().set_run_status(make_run_status(killed ? proto::RunState::Killed : proto::RunState::Exited, child->pid(), exit_code,
                                               start_ns, end_ns, command_text));
  session.hub().set_run_summary(summary);
  print_run_summary(summary, stderr);
  if (recorder.frames_truncated()) {
    std::fprintf(stderr, "note: the trace file holds the first %u minutes only (--max-trace-minutes); statistics cover the whole run.\n",
                 static_cast<unsigned>(o.max_trace_minutes));
  }

  // Post-mortem files.
  std::error_code ec;
  std::filesystem::create_directories(o.out_dir, ec);
  const std::string base = "chronotrace-" + safe_stem(o.command.front()) + "-" + timestamp_string();
  const std::filesystem::path dir(o.out_dir);
  const std::filesystem::path trace_path = dir / (base + ".ctrace");
  const std::filesystem::path json_path = dir / (base + ".report.json");
  const std::filesystem::path md_path = dir / (base + ".report.md");

  std::string io_error;
  const std::vector<std::byte> trace = serialize_trace(hello, frames, anomalies, &summary);
  const bool trace_ok = write_binary_file(trace_path, trace, &io_error);
  const bool json_ok = write_text_file(json_path, render_report_json(hello, summary, anomalies), &io_error);
  const bool md_ok = write_text_file(md_path, render_report_markdown(hello, summary, anomalies), &io_error);
  if (trace_ok) std::fprintf(stderr, "trace     : %s (%.1f MB) - drag it into the dashboard to replay\n", trace_path.string().c_str(), static_cast<double>(trace.size()) / 1e6);
  if (json_ok) std::fprintf(stderr, "report    : %s\n", json_path.string().c_str());
  if (md_ok) std::fprintf(stderr, "report    : %s\n", md_path.string().c_str());
  if (!trace_ok || !json_ok || !md_ok) std::fprintf(stderr, "chronotrace: could not write every output file: %s\n", io_error.c_str());

  session.hub().remove_sink(&recorder);

  if (o.hold && o.ui) {
    g_signals = 0;
    std::fprintf(stderr, "Holding the dashboard open. Press Ctrl+C to quit.\n");
    while (g_signals == 0) std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  session.stop();
  return exit_code;
}

// ---- info ---------------------------------------------------------------------------------------------

int run_info(const Options& o) {
  if (o.positional.size() != 1) {
    std::fprintf(stderr, "usage: chronotrace info <file.ctrace>\n");
    return 2;
  }
  std::vector<std::byte> bytes;
  std::string error;
  if (!read_binary_file(o.positional[0], bytes, &error)) {
    std::fprintf(stderr, "chronotrace: %s\n", error.c_str());
    return 1;
  }
  TraceData trace;
  const TraceParseStatus status = parse_trace(bytes, trace);
  if (status != TraceParseStatus::Ok && status != TraceParseStatus::Truncated) {
    std::fprintf(stderr, "chronotrace: not a valid .ctrace file (%s)\n", std::string(to_string(status)).c_str());
    return 1;
  }

  const proto::HelloPayload& h = trace.hello;
  std::printf("file      : %s (%zu bytes)%s\n", o.positional[0].c_str(), bytes.size(), status == TraceParseStatus::Truncated ? " [truncated]" : "");
  std::printf("host      : %s | %s | %s | %u cores\n", std::string(proto::get_text(h.hostname)).c_str(),
              std::string(proto::get_text(h.cpu_name)).c_str(), std::string(proto::get_text(h.os_name)).c_str(), static_cast<unsigned>(h.core_count));
  if (!proto::get_text(h.gpu_name).empty()) std::printf("gpu       : %s\n", std::string(proto::get_text(h.gpu_name)).c_str());
  if (!trace.frames.empty()) {
    const double span = static_cast<double>(trace.frames.back().timestamp_ns - trace.frames.front().timestamp_ns) * 1e-9;
    std::printf("frames    : %zu (sequence %llu..%llu, %.2f s at %u Hz)\n", trace.frames.size(),
                static_cast<unsigned long long>(trace.frames.front().sequence),
                static_cast<unsigned long long>(trace.frames.back().sequence), span, static_cast<unsigned>(h.sample_rate_hz));
  } else {
    std::printf("frames    : 0\n");
  }
  std::printf("anomalies : %zu\n", trace.anomalies.size());
  for (const proto::AnomalyEvent& e : trace.anomalies) {
    std::printf("  t=%8.3fs  %-22s %-8s value=%.2f threshold=%.2f\n", static_cast<double>(e.timestamp_ns) * 1e-9,
                std::string(proto::to_string(e.kind)).c_str(), std::string(proto::to_string(e.severity)).c_str(),
                static_cast<double>(e.value), static_cast<double>(e.threshold));
  }
  if (trace.summary) print_run_summary(*trace.summary, stdout);
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    print_usage(stderr);
    return 2;
  }
  const std::string command = argv[1];
  if (command == "help" || command == "-h" || command == "--help") {
    print_usage(stdout);
    return 0;
  }
  if (command == "version" || command == "--version" || command == "-V") {
    std::printf("chronotrace %s\n", CHRONOTRACE_VERSION_STRING);
    return 0;
  }

  Options options;
  std::string error;
  const bool is_run = command == "run";
  if (command != "serve" && !is_run && command != "info") {
    std::fprintf(stderr, "chronotrace: unknown command '%s'\n\n", command.c_str());
    print_usage(stderr);
    return 2;
  }
  if (!parse_options(argc, argv, 2, is_run, options, error)) {
    std::fprintf(stderr, "chronotrace: %s\n", error.c_str());
    return 2;
  }
  if (options.help) {
    print_usage(stdout);
    return 0;
  }

  if (command == "serve") {
    if (!options.positional.empty()) {
      std::fprintf(stderr, "chronotrace: unexpected argument '%s'\n", options.positional.front().c_str());
      return 2;
    }
    return run_serve(options);
  }
  if (is_run) {
    if (!options.positional.empty() && options.command.empty()) {
      std::fprintf(stderr, "chronotrace: put the command after '--', e.g. chronotrace run -- %s\n", options.positional.front().c_str());
      return 2;
    }
    return run_wrapper(options);
  }
  return run_info(options);
}
