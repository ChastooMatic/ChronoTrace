// ChronoTrace - the hub.
//
// A single consumer thread follows the ring buffer with a Cursor. For every
// frame it runs the anomaly detector, feeds registered sinks (process-wrapper
// recorder), and broadcasts the frames and anomalies to all WebSocket clients
// (one WebSocket message per hub wake-up, ~every 4 ms). The hub also answers
// client requests: backfill of the 5-minute history, ping/pong, and the
// /export.ctrace and /api/status HTTP routes.

#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include "chronotrace/anomaly.hpp"
#include "chronotrace/frame.hpp"
#include "chronotrace/protocol.hpp"
#include "chronotrace/provider.hpp"
#include "chronotrace/server.hpp"

namespace chronotrace {

// Receives every frame / anomaly on the hub thread, in order.
class IFrameSink {
 public:
  virtual ~IFrameSink() = default;
  virtual void on_frame(const TelemetryFrame& frame) = 0;
  virtual void on_anomaly(const proto::AnomalyEvent& event) = 0;
};

struct SessionInfo {
  HostInfo host;
  std::string gpu_name;
  bool gpu_present = false;
  std::uint64_t session_start_unix_ns = 0;
  bool wrapper_mode = false;
};

struct HubConfig {
  AnomalyConfig anomaly{};
  std::size_t max_anomaly_log = 8192;
};

class Hub final : public IServerHandler {
 public:
  Hub(FrameRing& ring, SessionInfo info, HubConfig config = {});
  ~Hub() override;

  Hub(const Hub&) = delete;
  Hub& operator=(const Hub&) = delete;

  void attach_server(Server* server) noexcept { server_.store(server, std::memory_order_release); }
  void add_sink(IFrameSink* sink);
  void remove_sink(IFrameSink* sink);

  void start();
  void stop();  // performs a final drain before returning

  // Next ring sequence the hub has not processed yet.
  [[nodiscard]] std::uint64_t processed() const noexcept { return processed_.load(std::memory_order_acquire); }
  // Waits until processed() >= target_sequence. Returns false on timeout.
  [[nodiscard]] bool wait_processed(std::uint64_t target_sequence, std::chrono::milliseconds timeout) const;

  // Process-wrapper state: stored for late joiners and broadcast immediately.
  void set_run_status(const proto::RunStatusPayload& status);
  void set_run_summary(const proto::RunSummaryPayload& summary);

  [[nodiscard]] proto::HelloPayload make_hello(std::uint16_t extra_flags = 0) const;

  // Serialises ring frames [first_sequence, first_sequence + count) and the
  // anomalies inside that range as a .ctrace byte stream.
  [[nodiscard]] std::vector<std::byte> export_trace(std::uint64_t first_sequence, std::size_t count) const;

  [[nodiscard]] std::vector<proto::AnomalyEvent> anomalies_from(std::uint64_t first_sequence) const;

  // IServerHandler
  void on_open(WsClient& client) override;
  void on_message(WsClient& client, std::span<const std::byte> message) override;
  bool on_http(const HttpRequest& request, HttpResponse& response) override;

 private:
  void run(const std::stop_token& stop);
  std::size_t drain(FrameRing::Cursor& cursor, std::vector<TelemetryFrame>& batch,
                    std::vector<proto::AnomalyEvent>& events, std::vector<std::byte>& wire);
  void handle_backfill(WsClient& client, const proto::BackfillRequestPayload& request) const;
  [[nodiscard]] std::string status_json() const;

  FrameRing& ring_;
  SessionInfo info_;
  HubConfig cfg_;
  AnomalyDetector detector_;
  std::atomic<Server*> server_{nullptr};
  std::atomic<std::uint64_t> processed_{0};
  std::atomic<std::uint64_t> dropped_{0};
  std::atomic<std::uint64_t> anomaly_count_{0};

  mutable std::mutex sinks_mu_;
  std::vector<IFrameSink*> sinks_;

  mutable std::mutex log_mu_;
  std::deque<proto::AnomalyEvent> log_;

  mutable std::mutex run_mu_;
  std::optional<proto::RunStatusPayload> run_status_;
  std::optional<proto::RunSummaryPayload> run_summary_;

  bool started_ = false;
  std::jthread thread_;
};

}  // namespace chronotrace
