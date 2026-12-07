// .ctrace serialisation integrity, file helpers, JSON escaping and post-mortem reports.

#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <random>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "chronotrace/trace_file.hpp"
#include "test_support.hpp"

using namespace ct_test;
using namespace chronotrace::proto;
namespace fs = std::filesystem;

namespace {

[[nodiscard]] HelloPayload make_hello() {
  HelloPayload h{};
  h.sample_rate_hz = 100;
  h.core_count = 8;
  h.flags = kHelloGpuPresent;
  h.ring_capacity = 30'000;
  h.frame_size = static_cast<std::uint32_t>(sizeof(TelemetryFrame));
  h.session_start_unix_ns = 1'765'000'000'000'000'000ULL;
  set_text(h.hostname, "test-host");
  set_text(h.cpu_name, "Example CPU");
  set_text(h.gpu_name, "Example GPU");
  set_text(h.os_name, "Test OS 1.0");
  return h;
}

[[nodiscard]] std::vector<TelemetryFrame> make_frames(std::size_t n, std::uint64_t first_seq = 500) {
  std::vector<TelemetryFrame> frames;
  frames.reserve(n);
  for (std::size_t i = 0; i < n; ++i) {
    TelemetryFrame f = make_frame(first_seq + i);
    f.cpu_total_x100 = static_cast<decltype(f.cpu_total_x100)>((i * 53) % 10'000);
    f.ram_used_mb = static_cast<decltype(f.ram_used_mb)>(8000 + i);
    frames.push_back(f);
  }
  return frames;
}

[[nodiscard]] std::vector<AnomalyEvent> make_events(std::size_t n) {
  std::vector<AnomalyEvent> events;
  events.reserve(n);
  for (std::size_t i = 0; i < n; ++i) {
    AnomalyEvent e{};
    e.timestamp_ns = (i + 1) * 10'000'000ULL;
    e.sequence = 500 + i;
    e.event_id = i + 1;
    e.duration_ms = static_cast<std::uint32_t>(i % 700);
    e.kind = static_cast<AnomalyKind>(1 + i % 7);
    e.severity = static_cast<Severity>(i % 3);
    e.core_index = static_cast<std::uint8_t>(i % 16);
    e.value = static_cast<float>(i) * 0.25f;
    e.threshold = 97.0f;
    e.baseline = 12.5f;
    events.push_back(e);
  }
  return events;
}

[[nodiscard]] RunSummaryPayload make_summary() {
  RunSummaryPayload s{};
  s.start_ns = 1'000'000'000ULL;
  s.end_ns = 9'000'000'000ULL;
  s.first_sequence = 500;
  s.last_sequence = 1299;
  s.frame_count = 800;
  s.exit_code = 3;
  s.pid = 4321;
  s.bottleneck = static_cast<std::uint8_t>(Bottleneck::CpuBound);
  s.bottleneck_confidence_pct = 87;
  s.anomaly_total = 2;
  s.anomaly_by_kind[static_cast<std::size_t>(AnomalyKind::CpuCoreSaturation)] = 2;
  s.cpu_avg_pct = 63.5f;
  s.cpu_peak_pct = 100.0f;
  s.ram_peak_mb = 12'345.0f;
  s.gpu_util_peak_pct = 55.0f;
  s.hard_faults_total = 77;
  set_text(s.command, "make -j8 all");
  set_text(s.explanation, "Most cores were saturated for the whole run.");
  return s;
}

[[nodiscard]] TraceData parse_ok(const std::vector<std::byte>& bytes) {
  TraceData out;
  REQUIRE(parse_trace(bytes_of(bytes), out) == TraceParseStatus::Ok);
  return out;
}

// Offset of the second message in a serialised trace (right after the Hello).
constexpr std::size_t kSecondMessage = kHeaderSize + sizeof(HelloPayload);

// A tiny, schema-agnostic JSON well-formedness check: balanced containers, closed
// strings, valid escapes and no raw control characters inside strings.
[[nodiscard]] bool json_well_formed(std::string_view s) {
  std::vector<char> stack;
  bool in_string = false;
  bool seen_root = false;
  for (std::size_t i = 0; i < s.size(); ++i) {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    if (in_string) {
      if (c < 0x20) return false;
      if (c == '\\') {
        if (++i >= s.size()) return false;
        const char esc = s[i];
        if (std::string_view("\"\\/bfnrtu").find(esc) == std::string_view::npos) return false;
        if (esc == 'u') {
          if (i + 4 >= s.size()) return false;
          for (int k = 1; k <= 4; ++k) {
            if (std::isxdigit(static_cast<unsigned char>(s[i + static_cast<std::size_t>(k)])) == 0) return false;
          }
          i += 4;
        }
      } else if (c == '"') {
        in_string = false;
      }
      continue;
    }
    switch (c) {
      case '"': in_string = true; break;
      case '{':
      case '[':
        if (stack.empty() && seen_root) return false;
        seen_root = true;
        stack.push_back(static_cast<char>(c));
        break;
      case '}':
        if (stack.empty() || stack.back() != '{') return false;
        stack.pop_back();
        break;
      case ']':
        if (stack.empty() || stack.back() != '[') return false;
        stack.pop_back();
        break;
      default: break;
    }
  }
  return seen_root && stack.empty() && !in_string;
}

// Unique scratch directory removed on scope exit.
class TempDir {
 public:
  TempDir() {
    static std::atomic<unsigned> counter{0};
    std::random_device rd;
    path_ = fs::temp_directory_path() /
            ("chronotrace-test-" + std::to_string(rd()) + "-" + std::to_string(counter.fetch_add(1)));
    fs::create_directories(path_);
  }
  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;
  ~TempDir() {
    std::error_code ec;
    fs::remove_all(path_, ec);
  }
  [[nodiscard]] const fs::path& path() const noexcept { return path_; }

 private:
  fs::path path_;
};

}  // namespace

// =====================================================================================================
// serialize_trace / parse_trace
// =====================================================================================================

TEST_CASE("a trace round-trips hello, frames, anomalies and summary", "[trace]") {
  const auto frames = make_frames(5);
  const auto events = make_events(3);
  const RunSummaryPayload summary = make_summary();

  const auto bytes = serialize_trace(make_hello(), frames, events, &summary);
  const TraceData out = parse_ok(bytes);

  CHECK((out.hello.flags & kHelloReplay) != 0);
  CHECK((out.hello.flags & kHelloGpuPresent) != 0);
  CHECK(out.hello.sample_rate_hz == 100);
  CHECK(out.hello.core_count == 8);
  CHECK(out.hello.frame_size == sizeof(TelemetryFrame));
  CHECK(out.hello.session_start_unix_ns == 1'765'000'000'000'000'000ULL);
  CHECK(get_text(out.hello.hostname) == "test-host");
  CHECK(get_text(out.hello.cpu_name) == "Example CPU");
  CHECK(get_text(out.hello.gpu_name) == "Example GPU");
  CHECK(get_text(out.hello.os_name) == "Test OS 1.0");
  CHECK(out.hello.head_sequence - out.hello.oldest_sequence == frames.size());

  REQUIRE(out.frames.size() == frames.size());
  for (std::size_t i = 0; i < frames.size(); ++i) CHECK(same_bytes(out.frames[i], frames[i]));

  REQUIRE(out.anomalies.size() == events.size());
  for (std::size_t i = 0; i < events.size(); ++i) CHECK(same_bytes(out.anomalies[i], events[i]));

  REQUIRE(out.summary.has_value());
  CHECK(out.summary->frame_count == 800);
  CHECK(out.summary->exit_code == 3);
  CHECK(out.summary->pid == 4321);
  CHECK(out.summary->bottleneck == static_cast<std::uint8_t>(Bottleneck::CpuBound));
  CHECK(out.summary->bottleneck_confidence_pct == 87);
  CHECK(out.summary->anomaly_by_kind[static_cast<std::size_t>(AnomalyKind::CpuCoreSaturation)] == 2);
  CHECK(get_text(out.summary->command) == "make -j8 all");
  CHECK(get_text(out.summary->explanation) == "Most cores were saturated for the whole run.");
}

TEST_CASE("a trace without a summary parses with no summary", "[trace]") {
  const auto bytes = serialize_trace(make_hello(), make_frames(4), make_events(1), nullptr);
  const TraceData out = parse_ok(bytes);
  CHECK_FALSE(out.summary.has_value());
  CHECK(out.frames.size() == 4);
  CHECK(out.anomalies.size() == 1);
}

TEST_CASE("an empty trace is valid", "[trace]") {
  const auto bytes = serialize_trace(make_hello(), {}, {}, nullptr);
  const TraceData out = parse_ok(bytes);
  CHECK(out.frames.empty());
  CHECK(out.anomalies.empty());
  CHECK((out.hello.flags & kHelloReplay) != 0);
}

TEST_CASE("large traces are split into protocol-sized batches and reassembled in order", "[trace]") {
  const auto frames = make_frames(600);    // > 2 frame batches
  const auto events = make_events(2500);   // > 2 anomaly batches
  const auto bytes = serialize_trace(make_hello(), frames, events, nullptr);
  const TraceData out = parse_ok(bytes);

  REQUIRE(out.frames.size() == frames.size());
  for (std::size_t i = 0; i < frames.size(); ++i) {
    if (!same_bytes(out.frames[i], frames[i])) FAIL("frame " << i << " differs");
  }
  REQUIRE(out.anomalies.size() == events.size());
  for (std::size_t i = 0; i < events.size(); ++i) {
    if (!same_bytes(out.anomalies[i], events[i])) FAIL("anomaly " << i << " differs");
  }
}

TEST_CASE("serialize_trace marks the hello as a replay and describes the frame range", "[trace]") {
  HelloPayload live = make_hello();
  live.flags = kHelloGpuPresent;  // a live hello: no replay flag
  live.head_sequence = 999'999;
  live.oldest_sequence = 1;

  const auto frames = make_frames(10);
  const TraceData out = parse_ok(serialize_trace(live, frames, {}, nullptr));
  CHECK((out.hello.flags & kHelloReplay) != 0);
  CHECK(out.hello.head_sequence - out.hello.oldest_sequence == 10);
}

TEST_CASE("truncated traces keep everything that was complete", "[trace][corrupt]") {
  const auto frames = make_frames(600);
  const auto events = make_events(3);
  auto bytes = serialize_trace(make_hello(), frames, events, nullptr);
  bytes.resize(bytes.size() - 10);  // cut into the last frame batch

  TraceData out;
  CHECK(parse_trace(bytes_of(bytes), out) == TraceParseStatus::Truncated);
  CHECK((out.hello.flags & kHelloReplay) != 0);
  CHECK(out.anomalies.size() == 3);
  CHECK(out.frames.size() == 512);  // two complete batches of 256; the third is incomplete
}

TEST_CASE("corrupt streams are detected", "[trace][corrupt]") {
  const auto good = serialize_trace(make_hello(), make_frames(4), make_events(2), nullptr);
  REQUIRE(good.size() > kSecondMessage);
  TraceData out;

  SECTION("bad magic in a later message") {
    auto bad = good;
    bad[kSecondMessage] ^= std::byte{0xFF};
    CHECK(parse_trace(bytes_of(bad), out) == TraceParseStatus::Corrupt);
  }
  SECTION("bad version in a later message") {
    auto bad = good;
    bad[kSecondMessage + 4] = std::byte{0x63};
    CHECK(parse_trace(bytes_of(bad), out) == TraceParseStatus::Corrupt);
  }
}

TEST_CASE("a trace must start with a Hello", "[trace][corrupt]") {
  std::vector<std::byte> bytes;
  REQUIRE(encode_empty(MsgType::Ping, 0, bytes));
  TraceData out;
  CHECK(parse_trace(bytes_of(bytes), out) == TraceParseStatus::MissingHello);
}

TEST_CASE("traces written with a different frame layout are refused", "[trace][corrupt]") {
  auto bytes = serialize_trace(make_hello(), make_frames(2), {}, nullptr);
  const std::uint32_t other = static_cast<std::uint32_t>(sizeof(TelemetryFrame)) + 8;
  std::memcpy(bytes.data() + kHeaderSize + offsetof(HelloPayload, frame_size), &other, sizeof(other));

  TraceData out;
  CHECK(parse_trace(bytes_of(bytes), out) == TraceParseStatus::UnsupportedFrameSize);
}

TEST_CASE("parse status names are stable", "[trace]") {
  CHECK(chronotrace::to_string(chronotrace::TraceParseStatus::Ok) == "ok");
  CHECK(chronotrace::to_string(chronotrace::TraceParseStatus::Truncated) == "truncated");
  CHECK(chronotrace::to_string(chronotrace::TraceParseStatus::Corrupt) == "corrupt");
  CHECK(chronotrace::to_string(chronotrace::TraceParseStatus::MissingHello) == "missing hello");
  CHECK(chronotrace::to_string(chronotrace::TraceParseStatus::UnsupportedFrameSize) == "unsupported frame size");
}

// =====================================================================================================
// File helpers
// =====================================================================================================

TEST_CASE("binary files round-trip, including overwrites", "[trace][files]") {
  TempDir dir;
  const fs::path path = dir.path() / "blob.bin";

  std::mt19937 rng(12345);
  std::vector<std::byte> data(1 << 20);
  for (auto& b : data) b = static_cast<std::byte>(rng() & 0xFF);

  std::string error;
  REQUIRE(chronotrace::write_binary_file(path, bytes_of(data), &error));
  CHECK(error.empty());

  std::vector<std::byte> back;
  REQUIRE(chronotrace::read_binary_file(path, back, &error));
  CHECK(back == data);

  // Overwriting with shorter content must not leave stale tail bytes behind.
  const std::vector<std::byte> shorter(10, std::byte{0x7E});
  REQUIRE(chronotrace::write_binary_file(path, bytes_of(shorter), &error));
  back.clear();
  REQUIRE(chronotrace::read_binary_file(path, back, &error));
  CHECK(back == shorter);
}

TEST_CASE("an empty binary file reads back empty", "[trace][files]") {
  TempDir dir;
  const fs::path path = dir.path() / "empty.bin";
  REQUIRE(chronotrace::write_binary_file(path, std::span<const std::byte>{}));
  std::vector<std::byte> back{std::byte{1}};
  REQUIRE(chronotrace::read_binary_file(path, back));
  CHECK(back.empty());
}

TEST_CASE("text files are written byte-for-byte", "[trace][files]") {
  TempDir dir;
  const fs::path path = dir.path() / "report.md";
  const std::string text = "# Report\nline two\r\nunicode: \xC3\xA9\n";
  REQUIRE(chronotrace::write_text_file(path, text));

  std::vector<std::byte> back;
  REQUIRE(chronotrace::read_binary_file(path, back));
  REQUIRE(back.size() == text.size());
  CHECK(std::memcmp(back.data(), text.data(), text.size()) == 0);
}

TEST_CASE("file errors are reported instead of thrown", "[trace][files]") {
  TempDir dir;
  std::vector<std::byte> back;
  std::string error;

  SECTION("reading a missing file") {
    CHECK_FALSE(chronotrace::read_binary_file(dir.path() / "nope.bin", back, &error));
    CHECK_FALSE(error.empty());
    CHECK_FALSE(chronotrace::read_binary_file(dir.path() / "nope.bin", back));  // no error sink: still safe
  }
  SECTION("writing onto a directory") {
    const std::vector<std::byte> data(4, std::byte{1});
    CHECK_FALSE(chronotrace::write_binary_file(dir.path(), bytes_of(data), &error));
    CHECK_FALSE(error.empty());
    CHECK_FALSE(chronotrace::write_text_file(dir.path(), "x", &error));
  }
}

TEST_CASE("a trace survives a trip through the file system", "[trace][files]") {
  TempDir dir;
  const fs::path path = dir.path() / "session.ctrace";
  const auto frames = make_frames(300);
  const auto events = make_events(5);
  const auto bytes = serialize_trace(make_hello(), frames, events, nullptr);

  std::string error;
  REQUIRE(chronotrace::write_binary_file(path, bytes_of(bytes), &error));
  std::vector<std::byte> back;
  REQUIRE(chronotrace::read_binary_file(path, back, &error));

  const TraceData out = parse_ok(back);
  REQUIRE(out.frames.size() == frames.size());
  CHECK(same_bytes(out.frames.front(), frames.front()));
  CHECK(same_bytes(out.frames.back(), frames.back()));
  CHECK(out.anomalies.size() == events.size());
}

// =====================================================================================================
// json_escape + reports
// =====================================================================================================

TEST_CASE("json_escape handles quotes, backslashes and control characters", "[trace][json]") {
  using chronotrace::json_escape;
  CHECK(json_escape("") == "");
  CHECK(json_escape("plain text 123") == "plain text 123");
  CHECK(json_escape("say \"hi\"") == "say \\\"hi\\\"");
  CHECK(json_escape("C:\\temp\\x") == "C:\\\\temp\\\\x");
  CHECK(json_escape("a\nb") == "a\\nb");
  CHECK(json_escape("a\tb") == "a\\tb");
  CHECK(json_escape("a\rb") == "a\\rb");
  CHECK(json_escape(std::string_view("a\x01" "b", 3)) == "a\\u0001b");
  CHECK(json_escape("caf\xC3\xA9") == "caf\xC3\xA9");  // UTF-8 passes through untouched
}

TEST_CASE("the JSON report is well formed and carries the summary", "[trace][report]") {
  RunSummaryPayload summary = make_summary();
  set_text(summary.command, "echo \"hi\" \\ there");
  const auto events = make_events(4);

  const std::string json = chronotrace::render_report_json(make_hello(), summary, events);
  CHECK(json_well_formed(json));
  CHECK(json.find("echo \\\"hi\\\" \\\\ there") != std::string::npos);  // command is escaped
  CHECK(json.find("cpu_bound") != std::string::npos);
  CHECK(json.find("Most cores were saturated for the whole run.") != std::string::npos);
  CHECK(json.find(std::string(to_string(events[0].kind))) != std::string::npos);
}

TEST_CASE("the JSON report is well formed with no anomalies", "[trace][report]") {
  const std::string json = chronotrace::render_report_json(make_hello(), make_summary(), {});
  CHECK(json_well_formed(json));
}

TEST_CASE("the Markdown report mentions the command and the explanation", "[trace][report]") {
  const RunSummaryPayload summary = make_summary();

  const std::string with = chronotrace::render_report_markdown(make_hello(), summary, make_events(3));
  CHECK_FALSE(with.empty());
  CHECK(with.find("make -j8 all") != std::string::npos);
  CHECK(with.find("Most cores were saturated for the whole run.") != std::string::npos);

  const std::string without = chronotrace::render_report_markdown(make_hello(), summary, {});
  CHECK_FALSE(without.empty());
  CHECK(without.find("make -j8 all") != std::string::npos);
}
