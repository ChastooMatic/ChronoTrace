#include "chronotrace/session.hpp"

#include <utility>

namespace chronotrace {

Session::Session(SessionOptions options) : options_(std::move(options)) {}

Session::~Session() { stop(); }

bool Session::start(std::string& error) {
  if (started_) return true;

  provider_ = make_platform_provider();
  if (!provider_) {
    error = "this platform has no telemetry provider (supported: Windows, Linux)";
    return false;
  }
  if (!provider_->initialize(error)) {
    provider_.reset();
    return false;
  }

  // GPU telemetry is optional: any failure just means "no GPU panel".
  if (options_.enable_gpu) {
    std::string why;
    nvml_ = NvmlLibrary::load(&why);
    if (nvml_ && options_.gpu_index >= nvml_->device_count()) {
      why = "GPU index " + std::to_string(options_.gpu_index) + " out of range (" + std::to_string(nvml_->device_count()) +
            " device(s) found)";
      nvml_.reset();
    }
    if (nvml_) {
      info_.gpu_name = nvml_->device_name(options_.gpu_index);
      gpu_status_ = info_.gpu_name + " (driver " + nvml_->driver_version() + ", " + nvml_->library_path() + ")";
    } else {
      gpu_status_ = "no GPU telemetry: " + why;
    }
  } else {
    gpu_status_ = "GPU telemetry disabled (--no-gpu)";
  }

  SamplerConfig sampler_cfg;
  sampler_cfg.gpu_index = options_.gpu_index;
  sampler_cfg.enable_gpu = options_.enable_gpu;
  sampler_ = std::make_unique<Sampler>(ring_, *provider_, nvml_.get(), sampler_cfg);
  sampler_->start();

  info_.host = provider_->host_info();
  info_.gpu_present = sampler_->gpu_active();
  info_.session_start_unix_ns = sampler_->session_start_unix_ns();
  info_.wrapper_mode = options_.wrapper_mode;

  HubConfig hub_cfg;
  hub_cfg.anomaly = options_.anomaly;
  hub_ = std::make_unique<Hub>(ring_, info_, hub_cfg);  // the hub's cursor starts at the oldest frame, nothing is lost

  if (options_.enable_server) {
    server_ = std::make_unique<Server>(options_.server, *hub_);
    hub_->attach_server(server_.get());
    if (!server_->start(error)) {
      hub_->attach_server(nullptr);
      server_.reset();
      sampler_->stop();
      hub_.reset();
      sampler_.reset();
      nvml_.reset();
      provider_.reset();
      return false;
    }
  }

  hub_->start();
  started_ = true;
  return true;
}

void Session::stop() {
  if (!started_) return;
  started_ = false;
  sampler_->stop();  // no more frames...
  hub_->stop();      // ...so the hub's final drain sees everything (and broadcasts it)
  if (server_) server_->stop();
}

}  // namespace chronotrace
