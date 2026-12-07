// ChronoTrace - a profiling session: owns the ring buffer and wires the OS
// provider, optional NVML, the 100 Hz sampler, the hub and the HTTP/WebSocket
// server together. Both CLI modes (`serve`, `run`) are built on it.

#pragma once

#include <memory>
#include <string>

#include "chronotrace/anomaly.hpp"
#include "chronotrace/frame.hpp"
#include "chronotrace/hub.hpp"
#include "chronotrace/nvml_loader.hpp"
#include "chronotrace/provider.hpp"
#include "chronotrace/sampler.hpp"
#include "chronotrace/server.hpp"

namespace chronotrace {

struct SessionOptions {
  bool enable_gpu = true;
  std::uint32_t gpu_index = 0;
  bool enable_server = true;
  ServerConfig server;
  AnomalyConfig anomaly;
  bool wrapper_mode = false;
};

class Session {
 public:
  explicit Session(SessionOptions options);
  ~Session();

  Session(const Session&) = delete;
  Session& operator=(const Session&) = delete;

  // Initialises the provider, loads NVML (optional), starts sampler, hub and
  // server. On failure everything is torn down and `error` explains why.
  [[nodiscard]] bool start(std::string& error);
  void stop();  // sampler -> hub (final drain) -> server

  [[nodiscard]] FrameRing& ring() noexcept { return ring_; }
  [[nodiscard]] Sampler& sampler() noexcept { return *sampler_; }
  [[nodiscard]] Hub& hub() noexcept { return *hub_; }
  [[nodiscard]] Server* server() noexcept { return server_.get(); }
  [[nodiscard]] const SessionInfo& info() const noexcept { return info_; }
  [[nodiscard]] const SessionOptions& options() const noexcept { return options_; }
  // Human-readable GPU telemetry status ("NVIDIA ... (driver ...)" or why it is unavailable).
  [[nodiscard]] const std::string& gpu_status() const noexcept { return gpu_status_; }

 private:
  SessionOptions options_;
  FrameRing ring_;
  std::unique_ptr<ITelemetryProvider> provider_;
  std::unique_ptr<NvmlLibrary> nvml_;
  std::unique_ptr<Sampler> sampler_;
  std::unique_ptr<Hub> hub_;
  std::unique_ptr<Server> server_;
  SessionInfo info_;
  std::string gpu_status_;
  bool started_ = false;
};

}  // namespace chronotrace
