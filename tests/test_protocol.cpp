// Wire protocol: framing, byte layout, batching and malformed-input handling.

#include <array>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "test_support.hpp"

using namespace ct_test;
using namespace chronotrace::proto;

namespace {

[[nodiscard]] HelloPayload make_hello() {
  HelloPayload h{};
  h.sample_rate_hz = 100;
  h.core_count = 16;
  h.flags = kHelloGpuPresent | kHelloWrapperMode;
  h.ring_capacity = 30'000;
  h.frame_size = static_cast<std::uint32_t>(sizeof(TelemetryFrame));
  h.head_sequence = 123'456'789'012ULL;
  h.oldest_sequence = 123'456'759'012ULL;
  h.session_start_unix_ns = 1'765'000'000'000'000'000ULL;
  set_text(h.hostname, "build-box");
  set_text(h.cpu_name, "Example CPU @ 4.00GHz");
  set_text(h.gpu_name, "Example GPU");
  set_text(h.os_name, "Linux 6.8");
  return h;
}

[[nodiscard]] AnomalyEvent make_event(std::uint64_t id) {
  AnomalyEvent e{};
  e.timestamp_ns = id * 10'000'000ULL;
  e.sequence = id;
  e.event_id = id;
  e.duration_ms = static_cast<std::uint32_t>(id % 1000);
  e.kind = AnomalyKind::VramSpike;
  e.severity = Severity::Warning;
  e.core_index = 0xFF;
  e.value = static_cast<float>(id) + 0.5f;
  e.threshold = 819.2f;
  e.baseline = 2000.0f;
  return e;
}

[[nodiscard]] std::vector<TelemetryFrame> make_frames(std::size_t n, std::uint64_t first_seq) {
  std::vector<TelemetryFrame> frames;
  frames.reserve(n);
  for (std::size_t i = 0; i < n; ++i) {
    TelemetryFrame f = make_frame(first_seq + i);
    f.cpu_total_x100 = static_cast<decltype(f.cpu_total_x100)>((i * 37) % 10'000);
    frames.push_back(f);
  }
  return frames;
}

[[nodiscard]] DecodedMessage decode_one(const std::vector<std::byte>& buf, std::size_t* consumed = nullptr) {
  DecodedMessage msg;
  std::size_t used = 0;
  REQUIRE(decode_message(bytes_of(buf), msg, used) == DecodeStatus::Ok);
  if (consumed != nullptr) *consumed = used;
  return msg;
}

}  // namespace

TEST_CASE("frame size matches the documented wire layout", "[protocol]") {
  CHECK(sizeof(TelemetryFrame) == 192);
  CHECK(sizeof(MessageHeader) == kHeaderSize);
  CHECK(kHeaderSize + sizeof(BatchHeader) + kMaxFramesPerBatch * sizeof(TelemetryFrame) <= kMaxPayload + kHeaderSize);
}

TEST_CASE("an empty message has the documented little-endian header bytes", "[protocol]") {
  std::vector<std::byte> out;
  REQUIRE(encode_empty(MsgType::Ping, 0x0102030405060708ULL, out));
  REQUIRE(out.size() == kHeaderSize);

  const std::array<std::uint8_t, 16> expected{0x43, 0x54, 0x52, 0x43,  // "CTRC"
                                              0x01,                    // version
                                              0x40,                    // Ping
                                              0x00, 0x00,              // payload_len
                                              0x08, 0x07, 0x06, 0x05, 0x04, 0x03, 0x02, 0x01};
  for (std::size_t i = 0; i < expected.size(); ++i) {
    INFO("byte " << i);
    CHECK(std::to_integer<std::uint8_t>(out[i]) == expected[i]);
  }

  const DecodedMessage msg = decode_one(out);
  CHECK(msg.type == MsgType::Ping);
  CHECK(msg.header.timestamp_ns == 0x0102030405060708ULL);
  CHECK(msg.payload.empty());
}

TEST_CASE("payload length is stored little-endian in bytes 6..7", "[protocol]") {
  std::vector<std::byte> out;
  REQUIRE(encode_pod(MsgType::Hello, 0, make_hello(), out));
  REQUIRE(out.size() == kHeaderSize + sizeof(HelloPayload));
  CHECK(std::to_integer<std::uint8_t>(out[5]) == 0x01);  // Hello
  CHECK(std::to_integer<std::uint8_t>(out[6]) == (sizeof(HelloPayload) & 0xFF));
  CHECK(std::to_integer<std::uint8_t>(out[7]) == (sizeof(HelloPayload) >> 8));
}

TEST_CASE("Hello round-trips every field", "[protocol]") {
  const HelloPayload hello = make_hello();
  std::vector<std::byte> out;
  REQUIRE(encode_pod(MsgType::Hello, 42, hello, out));

  std::size_t consumed = 0;
  const DecodedMessage msg = decode_one(out, &consumed);
  CHECK(consumed == out.size());
  CHECK(msg.type == MsgType::Hello);
  CHECK(msg.header.version == kVersion);
  CHECK(msg.header.timestamp_ns == 42);
  CHECK(msg.header.payload_len == sizeof(HelloPayload));
  CHECK(msg.header.magic == kMagic);

  const auto decoded = payload_as<HelloPayload>(msg);
  REQUIRE(decoded.has_value());
  CHECK(decoded->sample_rate_hz == 100);
  CHECK(decoded->core_count == 16);
  CHECK(decoded->flags == (kHelloGpuPresent | kHelloWrapperMode));
  CHECK(decoded->ring_capacity == 30'000);
  CHECK(decoded->frame_size == sizeof(TelemetryFrame));
  CHECK(decoded->head_sequence == hello.head_sequence);
  CHECK(decoded->oldest_sequence == hello.oldest_sequence);
  CHECK(decoded->session_start_unix_ns == hello.session_start_unix_ns);
  CHECK(get_text(decoded->hostname) == "build-box");
  CHECK(get_text(decoded->cpu_name) == "Example CPU @ 4.00GHz");
  CHECK(get_text(decoded->gpu_name) == "Example GPU");
  CHECK(get_text(decoded->os_name) == "Linux 6.8");
}

TEST_CASE("payload_as rejects payloads of the wrong size", "[protocol]") {
  std::vector<std::byte> out;
  REQUIRE(encode_empty(MsgType::Pong, 0, out));
  const DecodedMessage msg = decode_one(out);
  CHECK_FALSE(payload_as<BackfillRequestPayload>(msg).has_value());
  CHECK_FALSE(payload_as<HelloPayload>(msg).has_value());
}

TEST_CASE("BackfillRequest round-trips", "[protocol]") {
  BackfillRequestPayload req{};
  req.first_sequence = kBackfillFromOldest;
  req.max_frames = 30'000;
  req.request_id = 0xDEADBEEF;

  std::vector<std::byte> out;
  REQUIRE(encode_pod(MsgType::BackfillRequest, 0, req, out));
  const DecodedMessage msg = decode_one(out);
  CHECK(msg.type == MsgType::BackfillRequest);
  const auto decoded = payload_as<BackfillRequestPayload>(msg);
  REQUIRE(decoded.has_value());
  CHECK(decoded->first_sequence == kBackfillFromOldest);
  CHECK(decoded->max_frames == 30'000);
  CHECK(decoded->request_id == 0xDEADBEEF);
}

TEST_CASE("RunStatus and Error payloads round-trip with their text fields", "[protocol]") {
  RunStatusPayload st{};
  st.pid = 4242;
  st.exit_code = -1;
  st.state = static_cast<std::uint8_t>(RunState::Killed);
  st.start_ns = 5;
  st.end_ns = 9;
  set_text(st.command, "make -j8 all");

  std::vector<std::byte> out;
  REQUIRE(encode_pod(MsgType::RunStatus, 9, st, out));
  const auto decoded = payload_as<RunStatusPayload>(decode_one(out));
  REQUIRE(decoded.has_value());
  CHECK(decoded->pid == 4242);
  CHECK(decoded->exit_code == -1);
  CHECK(decoded->state == static_cast<std::uint8_t>(RunState::Killed));
  CHECK(decoded->end_ns == 9);
  CHECK(get_text(decoded->command) == "make -j8 all");

  ErrorPayload err{};
  err.code = 7;
  set_text(err.message, "unknown request");
  out.clear();
  REQUIRE(encode_pod(MsgType::Error, 0, err, out));
  const auto e = payload_as<ErrorPayload>(decode_one(out));
  REQUIRE(e.has_value());
  CHECK(e->code == 7);
  CHECK(get_text(e->message) == "unknown request");
}

TEST_CASE("encode_message enforces the 16-bit payload limit", "[protocol]") {
  SECTION("one byte too many is refused and leaves the buffer untouched") {
    std::vector<std::byte> big(kMaxPayload + 1, std::byte{0x5A});
    std::vector<std::byte> out(3, std::byte{0x11});
    CHECK_FALSE(encode_message(MsgType::Hello, 0, big, out));
    CHECK(out.size() == 3);
  }
  SECTION("exactly the maximum is accepted and decodes") {
    std::vector<std::byte> big(kMaxPayload, std::byte{0x5A});
    std::vector<std::byte> out;
    REQUIRE(encode_message(MsgType::Hello, 0, big, out));
    CHECK(out.size() == kHeaderSize + kMaxPayload);
    const DecodedMessage msg = decode_one(out);
    CHECK(msg.payload.size() == kMaxPayload);
  }
}

TEST_CASE("messages concatenate and decode back to back", "[protocol]") {
  std::vector<std::byte> out;
  REQUIRE(encode_empty(MsgType::Ping, 1, out));
  REQUIRE(encode_pod(MsgType::Hello, 2, make_hello(), out));
  REQUIRE(encode_empty(MsgType::Pong, 3, out));

  std::vector<MsgType> types;
  std::vector<std::uint64_t> stamps;
  std::span<const std::byte> rest = bytes_of(out);
  while (!rest.empty()) {
    DecodedMessage msg;
    std::size_t used = 0;
    REQUIRE(decode_message(rest, msg, used) == DecodeStatus::Ok);
    REQUIRE(used > 0);
    types.push_back(msg.type);
    stamps.push_back(msg.header.timestamp_ns);
    rest = rest.subspan(used);
  }
  REQUIRE(types.size() == 3);
  CHECK(types[0] == MsgType::Ping);
  CHECK(types[1] == MsgType::Hello);
  CHECK(types[2] == MsgType::Pong);
  CHECK(stamps == std::vector<std::uint64_t>{1, 2, 3});
}

TEST_CASE("decode_message distinguishes incomplete data from a broken stream", "[protocol]") {
  std::vector<std::byte> good;
  REQUIRE(encode_pod(MsgType::Hello, 0, make_hello(), good));

  DecodedMessage msg;
  std::size_t used = 0;

  SECTION("short header") {
    for (std::size_t len : {std::size_t{0}, std::size_t{1}, kHeaderSize - 1}) {
      INFO("len " << len);
      CHECK(decode_message(std::span<const std::byte>(good.data(), len), msg, used) == DecodeStatus::NeedMoreData);
    }
  }
  SECTION("complete header, missing payload") {
    CHECK(decode_message(std::span<const std::byte>(good.data(), kHeaderSize), msg, used) ==
          DecodeStatus::NeedMoreData);
    CHECK(decode_message(std::span<const std::byte>(good.data(), good.size() - 1), msg, used) ==
          DecodeStatus::NeedMoreData);
  }
  SECTION("bad magic") {
    auto bad = good;
    bad[0] = std::byte{'X'};
    CHECK(decode_message(bytes_of(bad), msg, used) == DecodeStatus::BadMagic);
  }
  SECTION("bad version") {
    auto bad = good;
    bad[4] = std::byte{kVersion + 1};
    CHECK(decode_message(bytes_of(bad), msg, used) == DecodeStatus::BadVersion);
  }
  SECTION("trailing partial message leaves the first one decodable") {
    auto two = good;
    two.insert(two.end(), good.begin(), good.begin() + 5);
    REQUIRE(decode_message(bytes_of(two), msg, used) == DecodeStatus::Ok);
    CHECK(used == good.size());
    const std::span<const std::byte> rest = bytes_of(two).subspan(used);
    CHECK(decode_message(rest, msg, used) == DecodeStatus::NeedMoreData);
  }
}

TEST_CASE("frame batches round-trip bit-exactly", "[protocol][batch]") {
  const auto frames = make_frames(3, 1000);
  std::vector<std::byte> out;
  REQUIRE(encode_frame_batch(77, 1000, frames, 555, out));

  const DecodedMessage msg = decode_one(out);
  CHECK(msg.type == MsgType::FrameBatch);
  CHECK(msg.header.timestamp_ns == 555);

  BatchHeader header{};
  std::vector<TelemetryFrame> decoded;
  REQUIRE(decode_frame_batch(msg, header, decoded));
  CHECK(header.request_id == 77);
  CHECK(header.frame_count == 3);
  CHECK(header.first_sequence == 1000);
  REQUIRE(decoded.size() == 3);
  for (std::size_t i = 0; i < 3; ++i) CHECK(same_bytes(decoded[i], frames[i]));
}

TEST_CASE("decode_frame_batch appends to the output vector", "[protocol][batch]") {
  const auto frames = make_frames(2, 10);
  std::vector<std::byte> out;
  REQUIRE(encode_frame_batch(0, 10, frames, 0, out));
  const DecodedMessage msg = decode_one(out);

  std::vector<TelemetryFrame> decoded{make_frame(999)};
  BatchHeader header{};
  REQUIRE(decode_frame_batch(msg, header, decoded));
  REQUIRE(decoded.size() == 3);
  CHECK(decoded[0].sequence == 999);
  CHECK(decoded[1].sequence == 10);
  CHECK(decoded[2].sequence == 11);
}

TEST_CASE("a maximal frame batch fits in one message", "[protocol][batch]") {
  const auto frames = make_frames(kMaxFramesPerBatch, 0);
  std::vector<std::byte> out;
  REQUIRE(encode_frame_batch(1, 0, frames, 0, out));
  CHECK(out.size() == kHeaderSize + sizeof(BatchHeader) + kMaxFramesPerBatch * sizeof(TelemetryFrame));

  BatchHeader header{};
  std::vector<TelemetryFrame> decoded;
  REQUIRE(decode_frame_batch(decode_one(out), header, decoded));
  CHECK(header.frame_count == kMaxFramesPerBatch);
  REQUIRE(decoded.size() == kMaxFramesPerBatch);
  CHECK(same_bytes(decoded.back(), frames.back()));
}

TEST_CASE("malformed frame batches are rejected", "[protocol][batch]") {
  const auto frames = make_frames(3, 0);
  std::vector<std::byte> out;
  REQUIRE(encode_frame_batch(1, 0, frames, 0, out));
  const DecodedMessage good = decode_one(out);

  BatchHeader header{};
  std::vector<TelemetryFrame> decoded;

  SECTION("payload shorter than the declared frames") {
    DecodedMessage cut = good;
    cut.payload = cut.payload.first(cut.payload.size() - 1);
    CHECK_FALSE(decode_frame_batch(cut, header, decoded));
  }
  SECTION("payload shorter than the batch header") {
    DecodedMessage cut = good;
    cut.payload = cut.payload.first(sizeof(BatchHeader) - 4);
    CHECK_FALSE(decode_frame_batch(cut, header, decoded));
  }
  SECTION("declared count disagrees with the payload size") {
    std::vector<std::byte> payload(good.payload.begin(), good.payload.end());
    const std::uint32_t lie = 4;
    std::memcpy(payload.data() + offsetof(BatchHeader, frame_count), &lie, sizeof(lie));
    DecodedMessage forged = good;
    forged.payload = std::span<const std::byte>(payload.data(), payload.size());
    CHECK_FALSE(decode_frame_batch(forged, header, decoded));
  }
}

TEST_CASE("anomaly batches round-trip", "[protocol][batch]") {
  std::vector<AnomalyEvent> events;
  for (std::uint64_t i = 1; i <= 3; ++i) events.push_back(make_event(i));

  std::vector<std::byte> out;
  REQUIRE(encode_anomaly_batch(9, events, 321, out));
  const DecodedMessage msg = decode_one(out);
  CHECK(msg.type == MsgType::AnomalyBatch);
  CHECK(msg.header.timestamp_ns == 321);

  AnomalyBatchHeader header{};
  std::vector<AnomalyEvent> decoded;
  REQUIRE(decode_anomaly_batch(msg, header, decoded));
  CHECK(header.request_id == 9);
  CHECK(header.count == 3);
  REQUIRE(decoded.size() == 3);
  for (std::size_t i = 0; i < 3; ++i) CHECK(same_bytes(decoded[i], events[i]));
}

TEST_CASE("a maximal anomaly batch fits in one message", "[protocol][batch]") {
  std::vector<AnomalyEvent> events;
  for (std::uint64_t i = 1; i <= kMaxAnomaliesPerBatch; ++i) events.push_back(make_event(i));

  std::vector<std::byte> out;
  REQUIRE(encode_anomaly_batch(0, events, 0, out));
  CHECK(out.size() == kHeaderSize + sizeof(AnomalyBatchHeader) + kMaxAnomaliesPerBatch * sizeof(AnomalyEvent));

  AnomalyBatchHeader header{};
  std::vector<AnomalyEvent> decoded;
  REQUIRE(decode_anomaly_batch(decode_one(out), header, decoded));
  REQUIRE(decoded.size() == kMaxAnomaliesPerBatch);
  CHECK(same_bytes(decoded.back(), events.back()));
}

TEST_CASE("malformed anomaly batches are rejected", "[protocol][batch]") {
  std::vector<AnomalyEvent> events{make_event(1), make_event(2)};
  std::vector<std::byte> out;
  REQUIRE(encode_anomaly_batch(0, events, 0, out));
  const DecodedMessage good = decode_one(out);

  AnomalyBatchHeader header{};
  std::vector<AnomalyEvent> decoded;

  DecodedMessage cut = good;
  cut.payload = cut.payload.first(cut.payload.size() - 1);
  CHECK_FALSE(decode_anomaly_batch(cut, header, decoded));

  cut.payload = good.payload.first(sizeof(AnomalyBatchHeader) - 1);
  CHECK_FALSE(decode_anomaly_batch(cut, header, decoded));
}

TEST_CASE("fixed-size text helpers truncate, pad and stop at NUL", "[protocol][text]") {
  char buf[8];
  std::memset(buf, 'x', sizeof(buf));

  set_text(buf, "abc");
  CHECK(get_text(buf) == "abc");
  for (std::size_t i = 3; i < sizeof(buf); ++i) CHECK(buf[i] == '\0');  // fully zero padded

  set_text(buf, "0123456789");
  CHECK(get_text(buf) == "0123456");  // N - 1 characters, always NUL terminated
  CHECK(buf[7] == '\0');

  set_text(buf, "");
  CHECK(get_text(buf).empty());

  const char unterminated[4] = {'a', 'b', 'c', 'd'};
  CHECK(get_text(unterminated) == "abcd");
}

TEST_CASE("enum names are stable and unknown values are reported", "[protocol][text]") {
  CHECK(to_string(AnomalyKind::CpuCoreSaturation) == "cpu_core_saturation");
  CHECK(to_string(AnomalyKind::CpuThermalThrottle) == "cpu_thermal_throttle");
  CHECK(to_string(AnomalyKind::GpuThermalThrottle) == "gpu_thermal_throttle");
  CHECK(to_string(AnomalyKind::GpuPowerThrottle) == "gpu_power_throttle");
  CHECK(to_string(AnomalyKind::HardFaultBurst) == "hard_fault_burst");
  CHECK(to_string(AnomalyKind::VramSpike) == "vram_spike");
  CHECK(to_string(AnomalyKind::MicroStutter) == "micro_stutter");
  CHECK(to_string(static_cast<AnomalyKind>(99)) == "unknown");

  CHECK(to_string(Severity::Info) == "info");
  CHECK(to_string(Severity::Warning) == "warning");
  CHECK(to_string(Severity::Critical) == "critical");
  CHECK(to_string(static_cast<Severity>(42)) == "unknown");

  CHECK(to_string(Bottleneck::None) == "none");
  CHECK(to_string(Bottleneck::CpuBound) == "cpu_bound");
  CHECK(to_string(Bottleneck::SingleThreadBound) == "single_thread_bound");
  CHECK(to_string(Bottleneck::MemoryPressure) == "memory_pressure");
  CHECK(to_string(Bottleneck::DiskBound) == "disk_bound");
  CHECK(to_string(Bottleneck::GpuBound) == "gpu_bound");
  CHECK(to_string(Bottleneck::VramPressure) == "vram_pressure");
  CHECK(to_string(Bottleneck::ThermalThrottled) == "thermal_throttled");
  CHECK(to_string(Bottleneck::PowerThrottled) == "power_throttled");
  CHECK(to_string(Bottleneck::Idle) == "idle");
  CHECK(to_string(static_cast<Bottleneck>(200)) == "unknown");
}
