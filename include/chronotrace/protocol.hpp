// ChronoTrace binary wire protocol (version 1).
//
// Every message - on the live WebSocket, in backfill replies and inside
// .ctrace files - uses the same 16-byte header followed by `payload_len` bytes:
//
//   off  size  field
//     0     4  magic        "CTRC" (43 54 52 43)
//     4     1  version      1
//     5     1  msg_type     MsgType
//     6     2  payload_len  bytes following the header (max 65535)
//     8     8  timestamp_ns session-relative nanoseconds (0 if not applicable)
//    16     N  payload      one of the payload structs below
//
// All integers are little-endian and every payload struct is laid out without
// padding (checked by static_asserts), so payloads are memcpy'd straight from
// and into the structs - and straight into JavaScript DataViews in the browser.
//
// Transport: one WebSocket *binary* message carries one or more complete
// protocol messages back to back; receivers loop over decode_message() until
// the buffer is empty. (The server batches everything produced in one tick of
// its hub thread into a single WebSocket message to keep syscalls low.)
//
// A .ctrace file is simply a concatenation of messages whose first message is
// Hello (flags & kHelloReplay), followed by AnomalyBatch and FrameBatch
// messages and optionally a RunSummary.

#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string_view>
#include <type_traits>
#include <vector>

#include "chronotrace/frame.hpp"

namespace chronotrace::proto {

static_assert(std::endian::native == std::endian::little,
              "the zero-copy wire format assumes a little-endian host");

inline constexpr std::array<std::uint8_t, 4> kMagic{{'C', 'T', 'R', 'C'}};
inline constexpr std::uint8_t kVersion = 1;
inline constexpr std::size_t kHeaderSize = 16;
inline constexpr std::size_t kMaxPayload = 0xFFFF;
inline constexpr std::size_t kMaxFramesPerBatch = 256;      // 16 + 256*192 = 49,168 B
inline constexpr std::size_t kMaxAnomaliesPerBatch = 1024;  // 8 + 1024*48  = 49,160 B
inline constexpr std::uint64_t kBackfillFromOldest = ~std::uint64_t{0};

enum class MsgType : std::uint8_t {
  Hello = 0x01,            // server -> client, HelloPayload
  Frame = 0x02,            // server -> client, one TelemetryFrame (live)
  FrameBatch = 0x03,       // server -> client, BatchHeader + N frames
  Anomaly = 0x04,          // server -> client, one AnomalyEvent (live)
  AnomalyBatch = 0x05,     // server -> client, AnomalyBatchHeader + N events
  BackfillRequest = 0x10,  // client -> server, BackfillRequestPayload
  BackfillEnd = 0x11,      // server -> client, BackfillEndPayload
  RunStatus = 0x20,        // server -> client, RunStatusPayload
  RunSummary = 0x21,       // server -> client, RunSummaryPayload
  Ping = 0x40,             // either direction, empty payload
  Pong = 0x41,             // either direction, empty payload
  Error = 0x7F             // server -> client, ErrorPayload
};

struct MessageHeader {
  std::array<std::uint8_t, 4> magic;
  std::uint8_t version;
  std::uint8_t type;
  std::uint16_t payload_len;
  std::uint64_t timestamp_ns;
};
static_assert(sizeof(MessageHeader) == kHeaderSize);
static_assert(std::is_trivially_copyable_v<MessageHeader>);

// ---- Hello ----------------------------------------------------------------------

inline constexpr std::uint16_t kHelloGpuPresent = 1u << 0;
inline constexpr std::uint16_t kHelloReplay = 1u << 1;       // offline trace, not a live session
inline constexpr std::uint16_t kHelloWrapperMode = 1u << 2;  // `chronotrace run -- <cmd>`

struct HelloPayload {
  std::uint16_t sample_rate_hz;
  std::uint16_t core_count;
  std::uint16_t flags;
  std::uint16_t reserved;
  std::uint32_t ring_capacity;
  std::uint32_t frame_size;           // sizeof(TelemetryFrame); decoders must check it
  std::uint64_t head_sequence;        // sequence the next live frame will carry
  std::uint64_t oldest_sequence;      // oldest sequence available for backfill
  std::uint64_t session_start_unix_ns;  // wall clock at timestamp_ns == 0
  char hostname[48];
  char cpu_name[64];
  char gpu_name[64];
  char os_name[32];
};
static_assert(sizeof(HelloPayload) == 248);

// ---- Backfill -------------------------------------------------------------------

struct BackfillRequestPayload {
  std::uint64_t first_sequence;  // kBackfillFromOldest == start at the oldest frame
  std::uint32_t max_frames;      // 0 == everything available
  std::uint32_t request_id;      // echoed in replies
};
static_assert(sizeof(BackfillRequestPayload) == 16);

struct BatchHeader {
  std::uint32_t request_id;  // 0 for live batches
  std::uint32_t frame_count;
  std::uint64_t first_sequence;
};
static_assert(sizeof(BatchHeader) == 16);

struct AnomalyBatchHeader {
  std::uint32_t request_id;
  std::uint32_t count;
};
static_assert(sizeof(AnomalyBatchHeader) == 8);

struct BackfillEndPayload {
  std::uint32_t request_id;
  std::uint32_t frame_count;    // frames delivered for this request
  std::uint64_t next_sequence;  // first sequence NOT covered by the backfill
};
static_assert(sizeof(BackfillEndPayload) == 16);

// ---- Anomalies ------------------------------------------------------------------

enum class AnomalyKind : std::uint16_t {
  CpuCoreSaturation = 1,   // core_index = hot core, or kNoCore for all-core saturation
  CpuThermalThrottle = 2,  // frequency collapse under load, or CPU temperature limit
  GpuThermalThrottle = 3,  // NVML thermal / hardware slowdown reasons
  GpuPowerThrottle = 4,    // NVML power-cap / power-brake reasons
  HardFaultBurst = 5,      // hard page faults/s far above baseline
  VramSpike = 6,           // VRAM allocation jump inside a short window
  MicroStutter = 7         // sampler (and therefore the machine) stalled
};
inline constexpr std::size_t kAnomalyKindCount = 8;  // array size for per-kind counters

enum class Severity : std::uint8_t { Info = 0, Warning = 1, Critical = 2 };

// value / threshold / baseline per kind:
//   CpuCoreSaturation   load % | trigger % | aggregate CPU %
//   CpuThermalThrottle  MHz (or deg C if temperature-triggered) | limit | peak MHz
//   GpuThermalThrottle  deg C | active reason bitmask | SM clock MHz
//   GpuPowerThrottle    watts | active reason bitmask | SM clock MHz
//   HardFaultBurst      faults/s | trigger faults/s | EMA baseline
//   VramSpike           MB gained in window | trigger MB | MB at window start
//   MicroStutter        stall ms | trigger ms | nominal period ms
// duration_ms is how long the condition had persisted when the event fired.
struct AnomalyEvent {
  std::uint64_t timestamp_ns;
  std::uint64_t sequence;  // frame sequence at which the event fired
  std::uint64_t event_id;  // unique, monotonically increasing per session
  std::uint32_t duration_ms;
  AnomalyKind kind;
  Severity severity;
  std::uint8_t core_index;  // kNoCore when not applicable
  float value;
  float threshold;
  float baseline;
  std::uint32_t reserved;
};
static_assert(sizeof(AnomalyEvent) == 48);
static_assert(std::is_trivially_copyable_v<AnomalyEvent>);

[[nodiscard]] constexpr std::string_view to_string(AnomalyKind kind) noexcept {
  switch (kind) {
    case AnomalyKind::CpuCoreSaturation: return "cpu_core_saturation";
    case AnomalyKind::CpuThermalThrottle: return "cpu_thermal_throttle";
    case AnomalyKind::GpuThermalThrottle: return "gpu_thermal_throttle";
    case AnomalyKind::GpuPowerThrottle: return "gpu_power_throttle";
    case AnomalyKind::HardFaultBurst: return "hard_fault_burst";
    case AnomalyKind::VramSpike: return "vram_spike";
    case AnomalyKind::MicroStutter: return "micro_stutter";
  }
  return "unknown";
}

[[nodiscard]] constexpr std::string_view to_string(Severity s) noexcept {
  switch (s) {
    case Severity::Info: return "info";
    case Severity::Warning: return "warning";
    case Severity::Critical: return "critical";
  }
  return "unknown";
}

// ---- Process-wrapper mode ---------------------------------------------------------

enum class RunState : std::uint8_t { Idle = 0, Running = 1, Exited = 2, LaunchFailed = 3, Killed = 4 };

struct RunStatusPayload {
  std::uint32_t pid;
  std::int32_t exit_code;
  std::uint8_t state;  // RunState
  std::uint8_t pad[7];
  std::uint64_t start_ns;  // session-relative
  std::uint64_t end_ns;    // 0 while running
  char command[128];
};
static_assert(sizeof(RunStatusPayload) == 160);

enum class Bottleneck : std::uint8_t {
  None = 0,
  CpuBound = 1,           // many cores busy
  SingleThreadBound = 2,  // one core pinned while the rest idle
  MemoryPressure = 3,     // RAM nearly exhausted / hard faults
  DiskBound = 4,
  GpuBound = 5,
  VramPressure = 6,
  ThermalThrottled = 7,
  PowerThrottled = 8,
  Idle = 9                // the command mostly waited (I/O, network, sleep)
};

[[nodiscard]] constexpr std::string_view to_string(Bottleneck b) noexcept {
  switch (b) {
    case Bottleneck::None: return "none";
    case Bottleneck::CpuBound: return "cpu_bound";
    case Bottleneck::SingleThreadBound: return "single_thread_bound";
    case Bottleneck::MemoryPressure: return "memory_pressure";
    case Bottleneck::DiskBound: return "disk_bound";
    case Bottleneck::GpuBound: return "gpu_bound";
    case Bottleneck::VramPressure: return "vram_pressure";
    case Bottleneck::ThermalThrottled: return "thermal_throttled";
    case Bottleneck::PowerThrottled: return "power_throttled";
    case Bottleneck::Idle: return "idle";
  }
  return "unknown";
}

struct RunSummaryPayload {
  std::uint64_t start_ns;
  std::uint64_t end_ns;
  std::uint64_t first_sequence;
  std::uint64_t last_sequence;
  std::uint32_t frame_count;
  std::int32_t exit_code;
  std::uint32_t pid;
  std::uint8_t bottleneck;  // Bottleneck
  std::uint8_t bottleneck_confidence_pct;
  std::uint16_t anomaly_total;
  std::uint16_t anomaly_by_kind[16];  // indexed by AnomalyKind
  float cpu_avg_pct;
  float cpu_peak_pct;
  float hottest_core_avg_pct;
  std::uint16_t hottest_core;
  std::uint16_t reserved0;
  float ram_avg_mb;
  float ram_peak_mb;
  float disk_read_peak_mbps;
  float disk_write_peak_mbps;
  float gpu_util_avg_pct;
  float gpu_util_peak_pct;
  float vram_peak_mb;
  float gpu_power_avg_w;
  float gpu_power_peak_w;
  float gpu_temp_peak_c;
  float gpu_energy_joules;
  std::uint32_t hard_faults_total;
  char command[128];
  char explanation[192];
};
static_assert(sizeof(RunSummaryPayload) == 464);

struct ErrorPayload {
  std::uint32_t code;
  char message[124];
};
static_assert(sizeof(ErrorPayload) == 128);

// ---- fixed-size text helpers ------------------------------------------------------

template <std::size_t N>
inline void set_text(char (&dst)[N], std::string_view src) noexcept {
  const std::size_t n = std::min(src.size(), N - 1);
  if (n != 0) std::memcpy(dst, src.data(), n);
  std::memset(dst + n, 0, N - n);
}

template <std::size_t N>
[[nodiscard]] inline std::string_view get_text(const char (&src)[N]) noexcept {
  std::size_t n = 0;
  while (n < N && src[n] != '\0') ++n;
  return std::string_view(src, n);
}

// ---- encoding ---------------------------------------------------------------------

// Appends one framed message to `out`. Returns false (leaving `out` untouched)
// when the payload exceeds the 16-bit length field.
[[nodiscard]] bool encode_message(MsgType type, std::uint64_t timestamp_ns,
                                  std::span<const std::byte> payload, std::vector<std::byte>& out);

template <typename T>
[[nodiscard]] bool encode_pod(MsgType type, std::uint64_t timestamp_ns, const T& value,
                              std::vector<std::byte>& out) {
  static_assert(std::is_trivially_copyable_v<T>);
  return encode_message(type, timestamp_ns,
                        std::span<const std::byte>(reinterpret_cast<const std::byte*>(&value), sizeof(T)),
                        out);
}

// Message with an empty payload (Ping / Pong).
[[nodiscard]] bool encode_empty(MsgType type, std::uint64_t timestamp_ns, std::vector<std::byte>& out);

[[nodiscard]] bool encode_frame_batch(std::uint32_t request_id, std::uint64_t first_sequence,
                                      std::span<const TelemetryFrame> frames,
                                      std::uint64_t timestamp_ns, std::vector<std::byte>& out);

[[nodiscard]] bool encode_anomaly_batch(std::uint32_t request_id,
                                        std::span<const AnomalyEvent> events,
                                        std::uint64_t timestamp_ns, std::vector<std::byte>& out);

// ---- decoding ---------------------------------------------------------------------

enum class DecodeStatus : std::uint8_t { Ok, NeedMoreData, BadMagic, BadVersion };

struct DecodedMessage {
  MessageHeader header{};
  MsgType type{};
  std::span<const std::byte> payload;  // points into the caller's buffer
};

// Decodes the first message in `bytes`. On Ok, `consumed` is the total message
// size (header + payload). On NeedMoreData nothing is consumed. BadMagic /
// BadVersion mean the stream is desynchronised or from an incompatible peer.
[[nodiscard]] DecodeStatus decode_message(std::span<const std::byte> bytes, DecodedMessage& out,
                                          std::size_t& consumed) noexcept;

template <typename T>
[[nodiscard]] std::optional<T> payload_as(const DecodedMessage& msg) noexcept {
  static_assert(std::is_trivially_copyable_v<T>);
  if (msg.payload.size() != sizeof(T)) return std::nullopt;
  T value{};
  std::memcpy(&value, msg.payload.data(), sizeof(T));
  return value;
}

// Appends the decoded frames to `frames`; false if the payload is malformed.
[[nodiscard]] bool decode_frame_batch(const DecodedMessage& msg, BatchHeader& header,
                                      std::vector<TelemetryFrame>& frames);

[[nodiscard]] bool decode_anomaly_batch(const DecodedMessage& msg, AnomalyBatchHeader& header,
                                        std::vector<AnomalyEvent>& events);

}  // namespace chronotrace::proto
