#include "chronotrace/trace_file.hpp"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <fstream>

#ifndef CHRONOTRACE_VERSION_STRING
#define CHRONOTRACE_VERSION_STRING "0"
#endif

namespace chronotrace {

namespace {

[[nodiscard]] std::string fmt(const char* format, ...) {
  va_list args;
  va_start(args, format);
  va_list copy;
  va_copy(copy, args);
  const int n = std::vsnprintf(nullptr, 0, format, args);
  va_end(args);
  std::string out(n > 0 ? static_cast<std::size_t>(n) : 0, '\0');
  if (n > 0) std::vsnprintf(out.data(), out.size() + 1, format, copy);
  va_end(copy);
  return out;
}

[[nodiscard]] double seconds(std::uint64_t ns) noexcept { return static_cast<double>(ns) * 1e-9; }

[[nodiscard]] std::string kind_name(const proto::AnomalyEvent& e) { return std::string(proto::to_string(e.kind)); }

}  // namespace

// ---- serialization ------------------------------------------------------------------------

std::vector<std::byte> serialize_trace(const proto::HelloPayload& hello, std::span<const TelemetryFrame> frames,
                                       std::span<const proto::AnomalyEvent> anomalies,
                                       const proto::RunSummaryPayload* summary) {
  std::vector<std::byte> out;
  out.reserve(sizeof(proto::HelloPayload) + frames.size() * sizeof(TelemetryFrame) +
              anomalies.size() * sizeof(proto::AnomalyEvent) + 4096);

  proto::HelloPayload h = hello;
  h.flags = static_cast<std::uint16_t>(h.flags | proto::kHelloReplay);
  if (!frames.empty()) {
    h.oldest_sequence = frames.front().sequence;
    h.head_sequence = frames.back().sequence + 1;
  }
  (void)proto::encode_pod(proto::MsgType::Hello, 0, h, out);

  for (std::size_t off = 0; off < anomalies.size(); off += proto::kMaxAnomaliesPerBatch) {
    const std::size_t n = std::min(proto::kMaxAnomaliesPerBatch, anomalies.size() - off);
    (void)proto::encode_anomaly_batch(0, anomalies.subspan(off, n), anomalies[off].timestamp_ns, out);
  }

  // Frames go out in runs of consecutive sequence numbers (a run is at most one batch).
  std::size_t i = 0;
  while (i < frames.size()) {
    std::size_t j = i + 1;
    while (j < frames.size() && (j - i) < proto::kMaxFramesPerBatch && frames[j].sequence == frames[j - 1].sequence + 1) {
      ++j;
    }
    (void)proto::encode_frame_batch(0, frames[i].sequence, frames.subspan(i, j - i), frames[i].timestamp_ns, out);
    i = j;
  }

  if (summary != nullptr) (void)proto::encode_pod(proto::MsgType::RunSummary, summary->end_ns, *summary, out);
  return out;
}

TraceParseStatus parse_trace(std::span<const std::byte> bytes, TraceData& out) {
  out = TraceData{};
  bool have_hello = false;
  std::span<const std::byte> rest = bytes;

  while (!rest.empty()) {
    proto::DecodedMessage msg;
    std::size_t used = 0;
    const proto::DecodeStatus st = proto::decode_message(rest, msg, used);
    if (st == proto::DecodeStatus::NeedMoreData) return have_hello ? TraceParseStatus::Truncated : TraceParseStatus::MissingHello;
    if (st != proto::DecodeStatus::Ok) return TraceParseStatus::Corrupt;
    rest = rest.subspan(used);

    if (!have_hello) {
      if (msg.type != proto::MsgType::Hello) return TraceParseStatus::MissingHello;
      const auto hello = proto::payload_as<proto::HelloPayload>(msg);
      if (!hello) return TraceParseStatus::Corrupt;
      if (hello->frame_size != sizeof(TelemetryFrame)) return TraceParseStatus::UnsupportedFrameSize;
      out.hello = *hello;
      have_hello = true;
      continue;
    }

    switch (msg.type) {
      case proto::MsgType::FrameBatch: {
        proto::BatchHeader header{};
        if (!proto::decode_frame_batch(msg, header, out.frames)) return TraceParseStatus::Corrupt;
        break;
      }
      case proto::MsgType::Frame: {
        const auto frame = proto::payload_as<TelemetryFrame>(msg);
        if (!frame) return TraceParseStatus::Corrupt;
        out.frames.push_back(*frame);
        break;
      }
      case proto::MsgType::AnomalyBatch: {
        proto::AnomalyBatchHeader header{};
        if (!proto::decode_anomaly_batch(msg, header, out.anomalies)) return TraceParseStatus::Corrupt;
        break;
      }
      case proto::MsgType::Anomaly: {
        const auto event = proto::payload_as<proto::AnomalyEvent>(msg);
        if (!event) return TraceParseStatus::Corrupt;
        out.anomalies.push_back(*event);
        break;
      }
      case proto::MsgType::RunSummary: {
        const auto summary = proto::payload_as<proto::RunSummaryPayload>(msg);
        if (!summary) return TraceParseStatus::Corrupt;
        out.summary = *summary;
        break;
      }
      default:
        break;  // unknown / irrelevant message types are skipped
    }
  }
  return have_hello ? TraceParseStatus::Ok : TraceParseStatus::MissingHello;
}

// ---- file helpers ----------------------------------------------------------------------------

bool write_binary_file(const std::filesystem::path& path, std::span<const std::byte> bytes, std::string* error) {
  std::ofstream f(path, std::ios::binary | std::ios::trunc);
  if (!f) {
    if (error != nullptr) *error = "cannot open '" + path.string() + "' for writing";
    return false;
  }
  f.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
  f.flush();
  if (!f) {
    if (error != nullptr) *error = "write to '" + path.string() + "' failed";
    return false;
  }
  return true;
}

bool write_text_file(const std::filesystem::path& path, std::string_view text, std::string* error) {
  return write_binary_file(path, std::span<const std::byte>(reinterpret_cast<const std::byte*>(text.data()), text.size()), error);
}

bool read_binary_file(const std::filesystem::path& path, std::vector<std::byte>& out, std::string* error) {
  std::ifstream f(path, std::ios::binary | std::ios::ate);
  if (!f) {
    if (error != nullptr) *error = "cannot open '" + path.string() + "'";
    return false;
  }
  const std::streamoff size = f.tellg();
  if (size < 0) {
    if (error != nullptr) *error = "cannot determine size of '" + path.string() + "'";
    return false;
  }
  out.resize(static_cast<std::size_t>(size));
  f.seekg(0);
  if (size > 0) f.read(reinterpret_cast<char*>(out.data()), size);
  if (!f) {
    if (error != nullptr) *error = "read of '" + path.string() + "' failed";
    return false;
  }
  return true;
}

// ---- reports -----------------------------------------------------------------------------------

std::string json_escape(std::string_view text) {
  std::string out;
  out.reserve(text.size() + 2);
  for (const char ch : text) {
    switch (ch) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (static_cast<unsigned char>(ch) < 0x20) {
          out += fmt("\\u%04x", static_cast<unsigned>(static_cast<unsigned char>(ch)));
        } else {
          out.push_back(ch);
        }
    }
  }
  return out;
}

std::string render_report_json(const proto::HelloPayload& hello, const proto::RunSummaryPayload& s,
                               std::span<const proto::AnomalyEvent> anomalies) {
  const auto bottleneck = static_cast<proto::Bottleneck>(s.bottleneck);
  const double duration = seconds(s.end_ns >= s.start_ns ? s.end_ns - s.start_ns : 0);

  std::string j = "{\n";
  j += fmt("  \"tool\": \"chronotrace\",\n  \"version\": \"%s\",\n  \"format\": 1,\n", CHRONOTRACE_VERSION_STRING);
  j += "  \"host\": {\n";
  j += fmt("    \"hostname\": \"%s\",\n", json_escape(proto::get_text(hello.hostname)).c_str());
  j += fmt("    \"cpu\": \"%s\",\n", json_escape(proto::get_text(hello.cpu_name)).c_str());
  j += fmt("    \"gpu\": \"%s\",\n", json_escape(proto::get_text(hello.gpu_name)).c_str());
  j += fmt("    \"os\": \"%s\",\n", json_escape(proto::get_text(hello.os_name)).c_str());
  j += fmt("    \"logical_cores\": %u,\n    \"sample_rate_hz\": %u\n  },\n", hello.core_count, hello.sample_rate_hz);

  j += "  \"run\": {\n";
  j += fmt("    \"command\": \"%s\",\n", json_escape(proto::get_text(s.command)).c_str());
  j += fmt("    \"pid\": %u,\n    \"exit_code\": %d,\n", s.pid, s.exit_code);
  j += fmt("    \"start_unix_ns\": %llu,\n", static_cast<unsigned long long>(hello.session_start_unix_ns + s.start_ns));
  j += fmt("    \"duration_s\": %.3f,\n    \"frames\": %u,\n", duration, s.frame_count);
  j += fmt("    \"first_sequence\": %llu,\n    \"last_sequence\": %llu\n  },\n",
           static_cast<unsigned long long>(s.first_sequence), static_cast<unsigned long long>(s.last_sequence));

  j += "  \"bottleneck\": {\n";
  j += fmt("    \"kind\": \"%s\",\n    \"confidence_pct\": %u,\n", std::string(proto::to_string(bottleneck)).c_str(),
           static_cast<unsigned>(s.bottleneck_confidence_pct));
  j += fmt("    \"explanation\": \"%s\"\n  },\n", json_escape(proto::get_text(s.explanation)).c_str());

  j += "  \"cpu\": {\n";
  j += fmt("    \"avg_pct\": %.2f,\n    \"peak_pct\": %.2f,\n    \"hottest_core\": %u,\n    \"hottest_core_avg_pct\": %.2f\n  },\n",
           static_cast<double>(s.cpu_avg_pct), static_cast<double>(s.cpu_peak_pct), static_cast<unsigned>(s.hottest_core),
           static_cast<double>(s.hottest_core_avg_pct));
  j += fmt("  \"memory\": {\n    \"avg_mb\": %.1f,\n    \"peak_mb\": %.1f,\n    \"hard_faults_total\": %u\n  },\n",
           static_cast<double>(s.ram_avg_mb), static_cast<double>(s.ram_peak_mb), s.hard_faults_total);
  j += fmt("  \"disk\": {\n    \"read_peak_mbps\": %.2f,\n    \"write_peak_mbps\": %.2f\n  },\n",
           static_cast<double>(s.disk_read_peak_mbps), static_cast<double>(s.disk_write_peak_mbps));
  j += fmt("  \"gpu\": {\n    \"util_avg_pct\": %.2f,\n    \"util_peak_pct\": %.2f,\n    \"vram_peak_mb\": %.1f,\n"
           "    \"power_avg_w\": %.2f,\n    \"power_peak_w\": %.2f,\n    \"temp_peak_c\": %.1f,\n    \"energy_joules\": %.2f\n  },\n",
           static_cast<double>(s.gpu_util_avg_pct), static_cast<double>(s.gpu_util_peak_pct), static_cast<double>(s.vram_peak_mb),
           static_cast<double>(s.gpu_power_avg_w), static_cast<double>(s.gpu_power_peak_w), static_cast<double>(s.gpu_temp_peak_c),
           static_cast<double>(s.gpu_energy_joules));

  j += "  \"anomaly_counts\": {";
  bool first = true;
  for (std::size_t k = 1; k < proto::kAnomalyKindCount; ++k) {
    j += fmt("%s\"%s\": %u", first ? "" : ", ", std::string(proto::to_string(static_cast<proto::AnomalyKind>(k))).c_str(),
             static_cast<unsigned>(s.anomaly_by_kind[k]));
    first = false;
  }
  j += "},\n  \"anomalies\": [";
  for (std::size_t i = 0; i < anomalies.size(); ++i) {
    const proto::AnomalyEvent& e = anomalies[i];
    j += i == 0 ? "\n" : ",\n";
    j += fmt("    {\"id\": %llu, \"t_s\": %.3f, \"sequence\": %llu, \"kind\": \"%s\", \"severity\": \"%s\", \"core\": %s, "
             "\"duration_ms\": %u, \"value\": %.3f, \"threshold\": %.3f, \"baseline\": %.3f}",
             static_cast<unsigned long long>(e.event_id), seconds(e.timestamp_ns), static_cast<unsigned long long>(e.sequence),
             kind_name(e).c_str(), std::string(proto::to_string(e.severity)).c_str(),
             e.core_index == kNoCore ? "null" : std::to_string(static_cast<unsigned>(e.core_index)).c_str(), e.duration_ms,
             static_cast<double>(e.value), static_cast<double>(e.threshold), static_cast<double>(e.baseline));
  }
  j += anomalies.empty() ? "]\n}\n" : "\n  ]\n}\n";
  return j;
}

std::string render_report_markdown(const proto::HelloPayload& hello, const proto::RunSummaryPayload& s,
                                   std::span<const proto::AnomalyEvent> anomalies) {
  const auto bottleneck = static_cast<proto::Bottleneck>(s.bottleneck);
  const double duration = seconds(s.end_ns >= s.start_ns ? s.end_ns - s.start_ns : 0);

  std::string m = "# ChronoTrace post-mortem\n\n";
  m += fmt("**Command:** `%s`  \n", std::string(proto::get_text(s.command)).c_str());
  m += fmt("**Exit code:** %d | **PID:** %u | **Duration:** %.2f s | **Frames:** %u (%u Hz)  \n", s.exit_code, s.pid, duration,
           s.frame_count, hello.sample_rate_hz);
  m += fmt("**Host:** %s, %s, %u logical cores  \n", std::string(proto::get_text(hello.hostname)).c_str(),
           std::string(proto::get_text(hello.cpu_name)).c_str(), hello.core_count);
  if (!proto::get_text(hello.gpu_name).empty()) m += fmt("**GPU:** %s  \n", std::string(proto::get_text(hello.gpu_name)).c_str());
  m += "\n## Verdict\n\n";
  m += fmt("**%s** (confidence %u%%)\n\n%s\n\n", std::string(proto::to_string(bottleneck)).c_str(),
           static_cast<unsigned>(s.bottleneck_confidence_pct), std::string(proto::get_text(s.explanation)).c_str());

  m += "## Resource summary\n\n| Metric | Average | Peak |\n|---|---|---|\n";
  m += fmt("| CPU utilisation | %.1f %% | %.1f %% |\n", static_cast<double>(s.cpu_avg_pct), static_cast<double>(s.cpu_peak_pct));
  m += fmt("| Hottest core (#%u) | %.1f %% | |\n", static_cast<unsigned>(s.hottest_core), static_cast<double>(s.hottest_core_avg_pct));
  m += fmt("| RAM used | %.0f MB | %.0f MB |\n", static_cast<double>(s.ram_avg_mb), static_cast<double>(s.ram_peak_mb));
  m += fmt("| Disk read / write | | %.1f / %.1f MB/s |\n", static_cast<double>(s.disk_read_peak_mbps), static_cast<double>(s.disk_write_peak_mbps));
  if (s.gpu_util_peak_pct > 0.0f || s.vram_peak_mb > 0.0f) {
    m += fmt("| GPU utilisation | %.1f %% | %.1f %% |\n", static_cast<double>(s.gpu_util_avg_pct), static_cast<double>(s.gpu_util_peak_pct));
    m += fmt("| GPU power | %.1f W | %.1f W |\n", static_cast<double>(s.gpu_power_avg_w), static_cast<double>(s.gpu_power_peak_w));
    m += fmt("| VRAM | | %.0f MB |\n| GPU temperature | | %.0f C |\n", static_cast<double>(s.vram_peak_mb), static_cast<double>(s.gpu_temp_peak_c));
    m += fmt("| GPU energy | %.1f J | |\n", static_cast<double>(s.gpu_energy_joules));
  }

  m += fmt("\n## Anomalies (%zu)\n\n", anomalies.size());
  if (anomalies.empty()) {
    m += "None detected.\n";
  } else {
    m += "| t (s) | Kind | Severity | Core | Value | Threshold |\n|---|---|---|---|---|---|\n";
    const std::size_t shown = std::min<std::size_t>(anomalies.size(), 100);
    for (std::size_t i = 0; i < shown; ++i) {
      const proto::AnomalyEvent& e = anomalies[i];
      m += fmt("| %.2f | %s | %s | %s | %.2f | %.2f |\n", seconds(e.timestamp_ns), kind_name(e).c_str(),
               std::string(proto::to_string(e.severity)).c_str(),
               e.core_index == kNoCore ? "-" : std::to_string(static_cast<unsigned>(e.core_index)).c_str(),
               static_cast<double>(e.value), static_cast<double>(e.threshold));
    }
    if (anomalies.size() > shown) m += fmt("\n...and %zu more (see the JSON report).\n", anomalies.size() - shown);
  }
  m += fmt("\n---\nGenerated by ChronoTrace %s. Open the matching `.ctrace` file in the dashboard to scrub the timeline.\n",
           CHRONOTRACE_VERSION_STRING);
  return m;
}

}  // namespace chronotrace
