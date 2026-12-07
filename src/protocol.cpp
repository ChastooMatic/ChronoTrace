#include "chronotrace/protocol.hpp"

#include <utility>

namespace chronotrace::proto {

namespace {

MessageHeader make_header(MsgType type, std::uint64_t timestamp_ns, std::size_t payload_len) noexcept {
  MessageHeader h{};
  h.magic = kMagic;
  h.version = kVersion;
  h.type = std::to_underlying(type);
  h.payload_len = static_cast<std::uint16_t>(payload_len);
  h.timestamp_ns = timestamp_ns;
  return h;
}

}  // namespace

bool encode_message(MsgType type, std::uint64_t timestamp_ns, std::span<const std::byte> payload,
                    std::vector<std::byte>& out) {
  if (payload.size() > kMaxPayload) return false;
  const MessageHeader h = make_header(type, timestamp_ns, payload.size());
  const std::size_t base = out.size();
  out.resize(base + kHeaderSize + payload.size());
  std::memcpy(out.data() + base, &h, kHeaderSize);
  if (!payload.empty()) {
    std::memcpy(out.data() + base + kHeaderSize, payload.data(), payload.size());
  }
  return true;
}

bool encode_empty(MsgType type, std::uint64_t timestamp_ns, std::vector<std::byte>& out) {
  return encode_message(type, timestamp_ns, {}, out);
}

bool encode_frame_batch(std::uint32_t request_id, std::uint64_t first_sequence,
                        std::span<const TelemetryFrame> frames, std::uint64_t timestamp_ns,
                        std::vector<std::byte>& out) {
  if (frames.size() > kMaxFramesPerBatch) return false;
  const std::size_t payload_len = sizeof(BatchHeader) + frames.size() * sizeof(TelemetryFrame);
  const MessageHeader h = make_header(MsgType::FrameBatch, timestamp_ns, payload_len);
  const BatchHeader bh{request_id, static_cast<std::uint32_t>(frames.size()), first_sequence};

  const std::size_t base = out.size();
  out.resize(base + kHeaderSize + payload_len);
  std::byte* p = out.data() + base;
  std::memcpy(p, &h, kHeaderSize);
  p += kHeaderSize;
  std::memcpy(p, &bh, sizeof(bh));
  p += sizeof(bh);
  if (!frames.empty()) std::memcpy(p, frames.data(), frames.size() * sizeof(TelemetryFrame));
  return true;
}

bool encode_anomaly_batch(std::uint32_t request_id, std::span<const AnomalyEvent> events,
                          std::uint64_t timestamp_ns, std::vector<std::byte>& out) {
  if (events.size() > kMaxAnomaliesPerBatch) return false;
  const std::size_t payload_len = sizeof(AnomalyBatchHeader) + events.size() * sizeof(AnomalyEvent);
  const MessageHeader h = make_header(MsgType::AnomalyBatch, timestamp_ns, payload_len);
  const AnomalyBatchHeader bh{request_id, static_cast<std::uint32_t>(events.size())};

  const std::size_t base = out.size();
  out.resize(base + kHeaderSize + payload_len);
  std::byte* p = out.data() + base;
  std::memcpy(p, &h, kHeaderSize);
  p += kHeaderSize;
  std::memcpy(p, &bh, sizeof(bh));
  p += sizeof(bh);
  if (!events.empty()) std::memcpy(p, events.data(), events.size() * sizeof(AnomalyEvent));
  return true;
}

DecodeStatus decode_message(std::span<const std::byte> bytes, DecodedMessage& out,
                            std::size_t& consumed) noexcept {
  consumed = 0;

  // Reject garbage as early as possible, even before a full header arrived.
  const std::size_t probe = std::min<std::size_t>(bytes.size(), kMagic.size());
  for (std::size_t i = 0; i < probe; ++i) {
    if (static_cast<std::uint8_t>(bytes[i]) != kMagic[i]) return DecodeStatus::BadMagic;
  }
  if (bytes.size() < kHeaderSize) return DecodeStatus::NeedMoreData;

  MessageHeader h{};
  std::memcpy(&h, bytes.data(), kHeaderSize);
  if (h.version != kVersion) return DecodeStatus::BadVersion;

  const std::size_t total = kHeaderSize + h.payload_len;
  if (bytes.size() < total) return DecodeStatus::NeedMoreData;

  out.header = h;
  out.type = static_cast<MsgType>(h.type);
  out.payload = bytes.subspan(kHeaderSize, h.payload_len);
  consumed = total;
  return DecodeStatus::Ok;
}

bool decode_frame_batch(const DecodedMessage& msg, BatchHeader& header,
                        std::vector<TelemetryFrame>& frames) {
  if (msg.type != MsgType::FrameBatch || msg.payload.size() < sizeof(BatchHeader)) return false;
  BatchHeader bh{};
  std::memcpy(&bh, msg.payload.data(), sizeof(bh));
  if (bh.frame_count > kMaxFramesPerBatch) return false;
  const std::size_t expected = sizeof(BatchHeader) + std::size_t{bh.frame_count} * sizeof(TelemetryFrame);
  if (msg.payload.size() != expected) return false;

  const std::size_t base = frames.size();
  frames.resize(base + bh.frame_count);
  if (bh.frame_count != 0) {
    std::memcpy(frames.data() + base, msg.payload.data() + sizeof(BatchHeader),
                std::size_t{bh.frame_count} * sizeof(TelemetryFrame));
  }
  header = bh;
  return true;
}

bool decode_anomaly_batch(const DecodedMessage& msg, AnomalyBatchHeader& header,
                          std::vector<AnomalyEvent>& events) {
  if (msg.type != MsgType::AnomalyBatch || msg.payload.size() < sizeof(AnomalyBatchHeader)) return false;
  AnomalyBatchHeader bh{};
  std::memcpy(&bh, msg.payload.data(), sizeof(bh));
  if (bh.count > kMaxAnomaliesPerBatch) return false;
  const std::size_t expected = sizeof(AnomalyBatchHeader) + std::size_t{bh.count} * sizeof(AnomalyEvent);
  if (msg.payload.size() != expected) return false;

  const std::size_t base = events.size();
  events.resize(base + bh.count);
  if (bh.count != 0) {
    std::memcpy(events.data() + base, msg.payload.data() + sizeof(AnomalyBatchHeader),
                std::size_t{bh.count} * sizeof(AnomalyEvent));
  }
  header = bh;
  return true;
}

}  // namespace chronotrace::proto
