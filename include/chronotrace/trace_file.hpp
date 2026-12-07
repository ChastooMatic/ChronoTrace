// ChronoTrace - .ctrace snapshot files and post-mortem reports.
//
// A .ctrace file is a concatenation of ordinary protocol messages (see
// protocol.hpp): Hello (flagged kHelloReplay), AnomalyBatch*, FrameBatch*, and
// optionally a RunSummary. The browser's decoder therefore reads a trace file
// with exactly the same code it uses for the live stream and for backfill.

#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "chronotrace/protocol.hpp"

namespace chronotrace {

struct TraceData {
  proto::HelloPayload hello{};
  std::vector<TelemetryFrame> frames;
  std::vector<proto::AnomalyEvent> anomalies;
  std::optional<proto::RunSummaryPayload> summary;
};

enum class TraceParseStatus : std::uint8_t {
  Ok,
  Truncated,            // trailing bytes were incomplete; everything before them is in `out`
  Corrupt,              // bad magic / version / malformed payload
  MissingHello,         // the first message was not a Hello
  UnsupportedFrameSize  // written by an incompatible frame layout
};

[[nodiscard]] constexpr std::string_view to_string(TraceParseStatus s) noexcept {
  switch (s) {
    case TraceParseStatus::Ok: return "ok";
    case TraceParseStatus::Truncated: return "truncated";
    case TraceParseStatus::Corrupt: return "corrupt";
    case TraceParseStatus::MissingHello: return "missing hello";
    case TraceParseStatus::UnsupportedFrameSize: return "unsupported frame size";
  }
  return "unknown";
}

// Builds a .ctrace byte stream. The Hello's replay flag is set and its
// head/oldest sequence numbers are rewritten to describe `frames`.
[[nodiscard]] std::vector<std::byte> serialize_trace(const proto::HelloPayload& hello,
                                                     std::span<const TelemetryFrame> frames,
                                                     std::span<const proto::AnomalyEvent> anomalies,
                                                     const proto::RunSummaryPayload* summary);

// Parses a .ctrace byte stream (partial results are kept on Truncated).
[[nodiscard]] TraceParseStatus parse_trace(std::span<const std::byte> bytes, TraceData& out);

[[nodiscard]] bool write_binary_file(const std::filesystem::path& path, std::span<const std::byte> bytes,
                                     std::string* error = nullptr);
[[nodiscard]] bool write_text_file(const std::filesystem::path& path, std::string_view text,
                                   std::string* error = nullptr);
[[nodiscard]] bool read_binary_file(const std::filesystem::path& path, std::vector<std::byte>& out,
                                    std::string* error = nullptr);

[[nodiscard]] std::string json_escape(std::string_view text);

// Post-mortem reports for `chronotrace run`.
[[nodiscard]] std::string render_report_json(const proto::HelloPayload& hello,
                                             const proto::RunSummaryPayload& summary,
                                             std::span<const proto::AnomalyEvent> anomalies);
[[nodiscard]] std::string render_report_markdown(const proto::HelloPayload& hello,
                                                 const proto::RunSummaryPayload& summary,
                                                 std::span<const proto::AnomalyEvent> anomalies);

}  // namespace chronotrace
