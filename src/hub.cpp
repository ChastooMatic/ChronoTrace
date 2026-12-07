#include "chronotrace/hub.hpp"

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <string_view>
#include <thread>

#include "chronotrace/trace_file.hpp"

#ifndef CHRONOTRACE_VERSION_STRING
#define CHRONOTRACE_VERSION_STRING "0"
#endif

namespace chronotrace {

namespace {

constexpr auto kIdleSleep = std::chrono::milliseconds(4);

// Reads `key=<unsigned integer>` out of a raw query string.
[[nodiscard]] std::uint64_t query_u64(std::string_view query, std::string_view key, std::uint64_t fallback) {
  std::size_t pos = 0;
  while (pos <= query.size()) {
    std::size_t amp = query.find('&', pos);
    if (amp == std::string_view::npos) amp = query.size();
    const std::string_view pair = query.substr(pos, amp - pos);
    const std::size_t eq = pair.find('=');
    if (eq != std::string_view::npos && pair.substr(0, eq) == key) {
      const std::string_view value = pair.substr(eq + 1);
      std::uint64_t parsed = 0;
      const auto [end, ec] = std::from_chars(value.data(), value.data() + value.size(), parsed);
      if (ec == std::errc() && end == value.data() + value.size()) return parsed;
      return fallback;
    }
    pos = amp + 1;
  }
  return fallback;
}

}  // namespace

Hub::Hub(FrameRing& ring, SessionInfo info, HubConfig config)
    : ring_(ring), info_(std::move(info)), cfg_(config), detector_(config.anomaly) {}

Hub::~Hub() { stop(); }

void Hub::add_sink(IFrameSink* sink) {
  std::lock_guard lock(sinks_mu_);
  sinks_.push_back(sink);
}

void Hub::remove_sink(IFrameSink* sink) {
  std::lock_guard lock(sinks_mu_);
  sinks_.erase(std::remove(sinks_.begin(), sinks_.end(), sink), sinks_.end());
}

void Hub::start() {
  if (started_) return;
  started_ = true;
  thread_ = std::jthread([this](std::stop_token st) { run(st); });
}

void Hub::stop() {
  if (!started_) return;
  started_ = false;
  thread_.request_stop();
  if (thread_.joinable()) thread_.join();
}

bool Hub::wait_processed(std::uint64_t target_sequence, std::chrono::milliseconds timeout) const {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (processed() < target_sequence) {
    if (std::chrono::steady_clock::now() >= deadline) return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  return true;
}

// ---- consumer loop ----------------------------------------------------------------------------

void Hub::run(const std::stop_token& stop) {
  FrameRing::Cursor cursor = ring_.cursor_at_oldest();
  std::vector<TelemetryFrame> batch;
  batch.reserve(proto::kMaxFramesPerBatch);
  std::vector<proto::AnomalyEvent> events;
  events.reserve(64);
  std::vector<std::byte> wire;
  wire.reserve(64 * 1024);

  while (!stop.stop_requested()) {
    if (drain(cursor, batch, events, wire) < proto::kMaxFramesPerBatch) std::this_thread::sleep_for(kIdleSleep);
  }
  while (drain(cursor, batch, events, wire) > 0) {
  }  // final drain: the sampler has already been stopped
}

std::size_t Hub::drain(FrameRing::Cursor& cursor, std::vector<TelemetryFrame>& batch,
                       std::vector<proto::AnomalyEvent>& events, std::vector<std::byte>& wire) {
  batch.clear();
  events.clear();

  TelemetryFrame frame;
  while (batch.size() < proto::kMaxFramesPerBatch && ring_.poll(cursor, frame)) batch.push_back(frame);
  dropped_.store(cursor.dropped, std::memory_order_relaxed);
  if (batch.empty()) return 0;

  std::vector<IFrameSink*> sinks;
  {
    std::lock_guard lock(sinks_mu_);
    sinks = sinks_;
  }

  for (const TelemetryFrame& f : batch) {
    const std::size_t first_new = events.size();
    detector_.process(f, events);
    for (IFrameSink* sink : sinks) sink->on_frame(f);
    for (std::size_t i = first_new; i < events.size(); ++i) {
      for (IFrameSink* sink : sinks) sink->on_anomaly(events[i]);
    }
  }

  if (!events.empty()) {
    std::lock_guard lock(log_mu_);
    for (const proto::AnomalyEvent& e : events) log_.push_back(e);
    while (log_.size() > cfg_.max_anomaly_log) log_.pop_front();
    anomaly_count_.fetch_add(events.size(), std::memory_order_relaxed);
  }

  if (Server* server = server_.load(std::memory_order_acquire)) {
    wire.clear();
    // Emit runs of consecutive sequence numbers (a lapped cursor can leave a gap inside a batch).
    std::size_t i = 0;
    while (i < batch.size()) {
      std::size_t j = i + 1;
      while (j < batch.size() && batch[j].sequence == batch[j - 1].sequence + 1) ++j;
      if (j - i == 1) {
        (void)proto::encode_pod(proto::MsgType::Frame, batch[i].timestamp_ns, batch[i], wire);
      } else {
        (void)proto::encode_frame_batch(0, batch[i].sequence, std::span<const TelemetryFrame>(batch).subspan(i, j - i),
                                        batch[i].timestamp_ns, wire);
      }
      i = j;
    }
    for (const proto::AnomalyEvent& e : events) (void)proto::encode_pod(proto::MsgType::Anomaly, e.timestamp_ns, e, wire);
    server->broadcast(wire);
  }

  processed_.store(cursor.next, std::memory_order_release);
  return batch.size();
}

// ---- run-mode state ------------------------------------------------------------------------------

void Hub::set_run_status(const proto::RunStatusPayload& status) {
  {
    std::lock_guard lock(run_mu_);
    run_status_ = status;
  }
  if (Server* server = server_.load(std::memory_order_acquire)) {
    std::vector<std::byte> wire;
    (void)proto::encode_pod(proto::MsgType::RunStatus, status.end_ns != 0 ? status.end_ns : status.start_ns, status, wire);
    server->broadcast(wire);
  }
}

void Hub::set_run_summary(const proto::RunSummaryPayload& summary) {
  {
    std::lock_guard lock(run_mu_);
    run_summary_ = summary;
  }
  if (Server* server = server_.load(std::memory_order_acquire)) {
    std::vector<std::byte> wire;
    (void)proto::encode_pod(proto::MsgType::RunSummary, summary.end_ns, summary, wire);
    server->broadcast(wire);
  }
}

// ---- hello / export ----------------------------------------------------------------------------------

proto::HelloPayload Hub::make_hello(std::uint16_t extra_flags) const {
  proto::HelloPayload h{};
  h.sample_rate_hz = static_cast<std::uint16_t>(kSampleRateHz);
  h.core_count = info_.host.core_count;
  h.flags = extra_flags;
  if (info_.gpu_present) h.flags = static_cast<std::uint16_t>(h.flags | proto::kHelloGpuPresent);
  if (info_.wrapper_mode) h.flags = static_cast<std::uint16_t>(h.flags | proto::kHelloWrapperMode);
  h.ring_capacity = static_cast<std::uint32_t>(kRingCapacity);
  h.frame_size = static_cast<std::uint32_t>(sizeof(TelemetryFrame));
  h.head_sequence = ring_.head();
  h.oldest_sequence = ring_.oldest();
  h.session_start_unix_ns = info_.session_start_unix_ns;
  proto::set_text(h.hostname, info_.host.hostname);
  proto::set_text(h.cpu_name, info_.host.cpu_name);
  proto::set_text(h.gpu_name, info_.gpu_name);
  proto::set_text(h.os_name, info_.host.os_name);
  return h;
}

std::vector<proto::AnomalyEvent> Hub::anomalies_from(std::uint64_t first_sequence) const {
  std::vector<proto::AnomalyEvent> out;
  std::lock_guard lock(log_mu_);
  for (const proto::AnomalyEvent& e : log_) {
    if (e.sequence >= first_sequence) out.push_back(e);
  }
  return out;
}

std::vector<std::byte> Hub::export_trace(std::uint64_t first_sequence, std::size_t count) const {
  count = std::min(count, kRingCapacity);
  std::vector<TelemetryFrame> frames;
  frames.reserve(std::min<std::size_t>(count, kRingCapacity));

  std::uint64_t seq = std::max(first_sequence, ring_.oldest());
  std::size_t remaining = count;
  while (remaining > 0) {
    const auto info = ring_.read_range(seq, std::min<std::size_t>(remaining, 4096), frames);
    if (info.count == 0) break;
    seq = info.first_sequence + info.count;
    remaining -= info.count;
  }

  std::vector<proto::AnomalyEvent> anomalies;
  if (!frames.empty()) {
    const std::uint64_t lo = frames.front().sequence;
    const std::uint64_t hi = frames.back().sequence;
    for (const proto::AnomalyEvent& e : anomalies_from(lo)) {
      if (e.sequence <= hi) anomalies.push_back(e);
    }
  }
  return serialize_trace(make_hello(), frames, anomalies, nullptr);
}

// ---- IServerHandler --------------------------------------------------------------------------------------

void Hub::on_open(WsClient& client) {
  std::vector<std::byte> wire;
  const proto::HelloPayload hello = make_hello();
  (void)proto::encode_pod(proto::MsgType::Hello, 0, hello, wire);
  {
    std::lock_guard lock(run_mu_);
    if (run_status_) {
      (void)proto::encode_pod(proto::MsgType::RunStatus, run_status_->start_ns, *run_status_, wire);
    }
    if (run_summary_) {
      (void)proto::encode_pod(proto::MsgType::RunSummary, run_summary_->end_ns, *run_summary_, wire);
    }
  }
  (void)client.send(wire);
}

void Hub::on_message(WsClient& client, std::span<const std::byte> message) {
  std::span<const std::byte> rest = message;
  while (!rest.empty()) {
    proto::DecodedMessage msg;
    std::size_t used = 0;
    if (proto::decode_message(rest, msg, used) != proto::DecodeStatus::Ok) return;
    rest = rest.subspan(used);

    switch (msg.type) {
      case proto::MsgType::Ping: {
        std::vector<std::byte> wire;
        (void)proto::encode_empty(proto::MsgType::Pong, msg.header.timestamp_ns, wire);
        (void)client.send(wire);
        break;
      }
      case proto::MsgType::BackfillRequest:
        if (const auto request = proto::payload_as<proto::BackfillRequestPayload>(msg)) {
          handle_backfill(client, *request);
        }
        break;
      default:
        break;
    }
  }
}

void Hub::handle_backfill(WsClient& client, const proto::BackfillRequestPayload& request) const {
  const std::uint64_t head = ring_.head();
  const std::uint64_t start = request.first_sequence == proto::kBackfillFromOldest
                                  ? ring_.oldest()
                                  : std::max(request.first_sequence, ring_.oldest());
  std::uint64_t end = head;
  if (request.max_frames != 0 && start < head) end = std::min<std::uint64_t>(head, start + request.max_frames);

  std::vector<TelemetryFrame> chunk;
  chunk.reserve(proto::kMaxFramesPerBatch);
  std::vector<std::byte> wire;
  std::uint64_t seq = start;
  std::uint32_t total = 0;

  while (seq < end) {
    chunk.clear();
    const std::size_t want = static_cast<std::size_t>(std::min<std::uint64_t>(proto::kMaxFramesPerBatch, end - seq));
    const auto info = ring_.read_range(seq, want, chunk);
    if (info.count == 0) break;
    wire.clear();
    if (!proto::encode_frame_batch(request.request_id, info.first_sequence, chunk, chunk.front().timestamp_ns, wire)) return;
    if (!client.send(wire)) return;
    total += static_cast<std::uint32_t>(info.count);
    seq = info.first_sequence + info.count;
  }

  // Anomaly markers for the delivered range.
  const std::vector<proto::AnomalyEvent> events = anomalies_from(start);
  for (std::size_t off = 0; off < events.size(); off += proto::kMaxAnomaliesPerBatch) {
    const std::size_t n = std::min(proto::kMaxAnomaliesPerBatch, events.size() - off);
    wire.clear();
    if (!proto::encode_anomaly_batch(request.request_id, std::span<const proto::AnomalyEvent>(events).subspan(off, n),
                                     events[off].timestamp_ns, wire)) {
      return;
    }
    if (!client.send(wire)) return;
  }

  wire.clear();
  const proto::BackfillEndPayload end_payload{request.request_id, total, seq};
  (void)proto::encode_pod(proto::MsgType::BackfillEnd, 0, end_payload, wire);
  (void)client.send(wire);
}

std::string Hub::status_json() const {
  char buf[1024];
  std::snprintf(buf, sizeof(buf),
                "{\"tool\":\"chronotrace\",\"version\":\"%s\",\"sample_rate_hz\":%u,\"ring_capacity\":%zu,"
                "\"head\":%llu,\"oldest\":%llu,\"processed\":%llu,\"dropped\":%llu,\"anomalies\":%llu,"
                "\"gpu_present\":%s,\"wrapper_mode\":%s,",
                CHRONOTRACE_VERSION_STRING, static_cast<unsigned>(kSampleRateHz), kRingCapacity,
                static_cast<unsigned long long>(ring_.head()), static_cast<unsigned long long>(ring_.oldest()),
                static_cast<unsigned long long>(processed()), static_cast<unsigned long long>(dropped_.load()),
                static_cast<unsigned long long>(anomaly_count_.load()), info_.gpu_present ? "true" : "false",
                info_.wrapper_mode ? "true" : "false");
  std::string json = buf;
  json += "\"hostname\":\"" + json_escape(info_.host.hostname) + "\",";
  json += "\"cpu\":\"" + json_escape(info_.host.cpu_name) + "\",";
  json += "\"gpu\":\"" + json_escape(info_.gpu_name) + "\",";
  json += "\"os\":\"" + json_escape(info_.host.os_name) + "\",";
  json += "\"logical_cores\":" + std::to_string(info_.host.core_count) + "}\n";
  return json;
}

bool Hub::on_http(const HttpRequest& request, HttpResponse& response) {
  if (request.path == "/api/status") {
    const std::string json = status_json();
    response.status = 200;
    response.content_type = "application/json; charset=utf-8";
    response.body.assign(reinterpret_cast<const std::byte*>(json.data()),
                         reinterpret_cast<const std::byte*>(json.data()) + json.size());
    return true;
  }
  if (request.path == "/export.ctrace") {
    const std::uint64_t from = query_u64(request.query, "from", ring_.oldest());
    const std::uint64_t count = query_u64(request.query, "count", kRingCapacity);
    response.body = export_trace(from, static_cast<std::size_t>(std::min<std::uint64_t>(count, kRingCapacity)));
    response.status = 200;
    response.content_type = "application/octet-stream";
    response.headers.emplace_back("Content-Disposition", "attachment; filename=\"chronotrace-" + std::to_string(from) + ".ctrace\"");
    return true;
  }
  return false;
}

}  // namespace chronotrace
