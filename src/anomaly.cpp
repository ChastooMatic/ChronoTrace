#include "chronotrace/anomaly.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

namespace chronotrace {

namespace {

constexpr double kPeriodMs = static_cast<double>(kSamplePeriodNs) / 1e6;

[[nodiscard]] constexpr std::size_t kind_index(proto::AnomalyKind kind) noexcept {
  return static_cast<std::size_t>(std::to_underlying(kind)) & 15u;
}

[[nodiscard]] std::uint32_t frames_to_ms(std::uint32_t frames) noexcept {
  return static_cast<std::uint32_t>(static_cast<double>(frames) * kPeriodMs + 0.5);
}

}  // namespace

bool AnomalyDetector::Latch::update(bool trigger, bool release, std::uint32_t on_frames,
                                    std::uint32_t off_frames) noexcept {
  on_frames = std::max<std::uint32_t>(on_frames, 1);
  off_frames = std::max<std::uint32_t>(off_frames, 1);
  if (!active) {
    on_run = trigger ? on_run + 1 : 0;
    if (on_run >= on_frames) {
      active = true;
      off_run = 0;
      return true;  // rising edge
    }
    return false;
  }
  off_run = release ? off_run + 1 : 0;
  if (off_run >= off_frames) {
    active = false;
    on_run = 0;
    off_run = 0;
  }
  return false;
}

AnomalyDetector::AnomalyDetector(const AnomalyConfig& config) : cfg_(config) {
  cfg_.vram_window_frames = std::max<std::uint32_t>(cfg_.vram_window_frames, 1);
  reset();
}

void AnomalyDetector::reset() {
  have_prev_ = false;
  prev_ts_ = 0;
  next_event_id_ = 1;
  last_emit_ns_.fill(0);
  ever_emitted_.fill(false);
  cores_.fill(Latch{});
  all_cores_ = Latch{};
  cpu_throttle_ = Latch{};
  freq_peak_mhz_ = 0.0f;
  freq_samples_ = 0;
  gpu_thermal_ = Latch{};
  gpu_power_ = Latch{};
  faults_init_ = false;
  faults_baseline_ = 0.0f;
  vram_hist_.assign(cfg_.vram_window_frames, 0);
  vram_pos_ = 0;
  vram_filled_ = 0;
}

bool AnomalyDetector::cooled_down(proto::AnomalyKind kind, std::uint64_t now_ns,
                                  std::uint32_t cooldown_ms) const noexcept {
  const std::size_t i = kind_index(kind);
  if (!ever_emitted_[i]) return true;
  const std::uint64_t last = last_emit_ns_[i];
  if (now_ns < last) return true;  // clock restarted (new session)
  return now_ns - last >= static_cast<std::uint64_t>(cooldown_ms) * 1'000'000ULL;
}

void AnomalyDetector::emit(std::vector<proto::AnomalyEvent>& out, const TelemetryFrame& frame,
                           proto::AnomalyKind kind, proto::Severity severity, std::uint8_t core,
                           std::uint32_t duration_ms, float value, float threshold, float baseline) {
  proto::AnomalyEvent e{};
  e.timestamp_ns = frame.timestamp_ns;
  e.sequence = frame.sequence;
  e.event_id = next_event_id_++;
  e.duration_ms = duration_ms;
  e.kind = kind;
  e.severity = severity;
  e.core_index = core;
  e.value = value;
  e.threshold = threshold;
  e.baseline = baseline;
  const std::size_t i = kind_index(kind);
  last_emit_ns_[i] = frame.timestamp_ns;
  ever_emitted_[i] = true;
  out.push_back(e);
}

std::size_t AnomalyDetector::process(const TelemetryFrame& f, std::vector<proto::AnomalyEvent>& out) {
  using proto::AnomalyKind;
  using proto::Severity;

  const std::size_t before = out.size();
  const std::uint64_t ts = f.timestamp_ns;
  const float total_pct = pct_from_x100(f.cpu_total_x100);

  double dt_ns = static_cast<double>(kSamplePeriodNs);
  if (have_prev_ && ts > prev_ts_) dt_ns = static_cast<double>(ts - prev_ts_);

  // ---- 1. micro-stutter ---------------------------------------------------------
  if (have_prev_) {
    const double jitter_ms = static_cast<double>(f.sample_jitter_ns) / 1e6;
    const double excess_ms = ts > prev_ts_ ? (dt_ns - static_cast<double>(kSamplePeriodNs)) / 1e6 : 0.0;
    const double stall_ms = std::max(jitter_ms, excess_ms);
    if (stall_ms >= cfg_.stutter_jitter_ms && cooled_down(AnomalyKind::MicroStutter, ts, cfg_.stutter_cooldown_ms)) {
      const Severity sev = stall_ms >= cfg_.stutter_critical_ms          ? Severity::Critical
                           : stall_ms >= 2.0 * cfg_.stutter_jitter_ms ? Severity::Warning
                                                                       : Severity::Info;
      emit(out, f, AnomalyKind::MicroStutter, sev, kNoCore, 0, static_cast<float>(stall_ms),
           cfg_.stutter_jitter_ms, static_cast<float>(kPeriodMs));
    }
  }

  // ---- 2. CPU core saturation ---------------------------------------------------
  const std::size_t cores = std::min<std::size_t>(f.core_count, kMaxCores);
  for (std::size_t i = 0; i < cores; ++i) {
    const float pct = pct_from_q8(f.core_util_q8[i]);
    if (cores_[i].update(pct >= cfg_.core_saturation_pct, pct < cfg_.core_saturation_clear_pct,
                         cfg_.core_saturation_frames, cfg_.core_saturation_clear_frames)) {
      emit(out, f, AnomalyKind::CpuCoreSaturation, Severity::Warning, static_cast<std::uint8_t>(i),
           frames_to_ms(cores_[i].on_run), pct, cfg_.core_saturation_pct, total_pct);
    }
  }
  if (all_cores_.update(total_pct >= cfg_.all_core_saturation_pct,
                        total_pct < cfg_.core_saturation_clear_pct, cfg_.core_saturation_frames,
                        cfg_.core_saturation_clear_frames)) {
    emit(out, f, AnomalyKind::CpuCoreSaturation, Severity::Warning, kNoCore,
         frames_to_ms(all_cores_.on_run), total_pct, cfg_.all_core_saturation_pct, total_pct);
  }

  // ---- 3. CPU thermal throttling ------------------------------------------------
  {
    const bool have_freq = (f.flags & kFrameCpuFreqValid) != 0 && f.cpu_freq_mhz > 0;
    const bool have_temp = (f.flags & kFrameCpuTempValid) != 0 && f.cpu_temp_x10 != kTempUnavailable;
    const float freq = static_cast<float>(f.cpu_freq_mhz);
    const float temp_c = have_temp ? static_cast<float>(f.cpu_temp_x10) / 10.0f : 0.0f;

    bool freq_cond = false;
    bool temp_cond = false;
    if (have_freq) {
      freq_peak_mhz_ = std::max(freq_peak_mhz_, freq);
      ++freq_samples_;
      freq_cond = freq_samples_ >= cfg_.cpu_freq_warmup_frames &&
                  freq < cfg_.cpu_throttle_freq_ratio * freq_peak_mhz_ &&
                  total_pct >= cfg_.cpu_throttle_min_load_pct;
    }
    if (have_temp) temp_cond = temp_c >= cfg_.cpu_temp_limit_c;

    const bool cond = freq_cond || temp_cond;
    if (cpu_throttle_.update(cond, !cond, cfg_.cpu_throttle_frames, cfg_.cpu_throttle_clear_frames)) {
      if (temp_cond) {
        emit(out, f, AnomalyKind::CpuThermalThrottle, Severity::Critical, kNoCore,
             frames_to_ms(cpu_throttle_.on_run), temp_c, cfg_.cpu_temp_limit_c, freq_peak_mhz_);
      } else {
        emit(out, f, AnomalyKind::CpuThermalThrottle, Severity::Warning, kNoCore,
             frames_to_ms(cpu_throttle_.on_run), freq, cfg_.cpu_throttle_freq_ratio * freq_peak_mhz_,
             freq_peak_mhz_);
      }
    }
  }

  // ---- 4. GPU thermal / power throttling ---------------------------------------
  if ((f.flags & kFrameGpuPresent) != 0) {
    // Mobile NVIDIA drivers transiently assert SwPowerCap (0x04) and
    // SwThermalSlowdown (0x20) during idle/P-state wakeups (e.g. 11 W / 53 C).
    // Hardware slowdown bits always alert; software caps require active load
    // and realistic thermal/power floors.
    constexpr std::uint16_t kNvmlGpuIdle = 0x0001u;
    constexpr std::uint16_t kNvmlHwPowerBrake = 0x0080u;

    const bool gpu_idle = (f.gpu_throttle_flags & kNvmlGpuIdle) != 0;
    const bool gpu_loaded = !gpu_idle && f.gpu_util_pct >= 20;

    const std::uint16_t raw_thermal = static_cast<std::uint16_t>(f.gpu_throttle_flags & kGpuThermalMask);
    const std::uint16_t hw_thermal =
        static_cast<std::uint16_t>(raw_thermal & (kGpuThrottleHwThermal | kGpuThrottleHwSlowdown));
    const std::uint16_t sw_thermal = static_cast<std::uint16_t>(raw_thermal & ~hw_thermal);
    const bool temp_valid = f.gpu_temp_c != kTempUnavailable;
    const bool sw_thermal_real = sw_thermal != 0 && gpu_loaded && (!temp_valid || f.gpu_temp_c >= 75);
    const std::uint16_t thermal =
        hw_thermal != 0 ? raw_thermal : (sw_thermal_real ? sw_thermal : std::uint16_t{0});

    const std::uint16_t raw_power = static_cast<std::uint16_t>(f.gpu_throttle_flags & kGpuPowerMask);
    const std::uint16_t hw_power = static_cast<std::uint16_t>(raw_power & kNvmlHwPowerBrake);
    const std::uint16_t sw_power = static_cast<std::uint16_t>(raw_power & ~hw_power);
    const bool power_valid = (f.flags & kFrameGpuPowerValid) != 0;
    const bool sw_power_real = sw_power != 0 && gpu_loaded && (!power_valid || f.gpu_power_mw >= 25'000u);
    const std::uint16_t power =
        hw_power != 0 ? raw_power : (sw_power_real ? sw_power : std::uint16_t{0});

    const float sm_clock =
        static_cast<float>(f.gpu_sm_clock_mhz != 0 ? f.gpu_sm_clock_mhz : f.gpu_core_clock_mhz);

    if (gpu_thermal_.update(thermal != 0, thermal == 0, cfg_.gpu_throttle_frames, cfg_.gpu_throttle_frames)) {
      const bool hard = hw_thermal != 0;
      const float temp = temp_valid ? static_cast<float>(f.gpu_temp_c) : 0.0f;
      emit(out, f, AnomalyKind::GpuThermalThrottle, hard ? Severity::Critical : Severity::Warning, kNoCore,
           frames_to_ms(gpu_thermal_.on_run), temp, static_cast<float>(thermal), sm_clock);
    }
    if (gpu_power_.update(power != 0, power == 0, cfg_.gpu_throttle_frames, cfg_.gpu_throttle_frames)) {
      const bool hard = hw_power != 0;
      emit(out, f, AnomalyKind::GpuPowerThrottle, hard ? Severity::Critical : Severity::Warning, kNoCore,
           frames_to_ms(gpu_power_.on_run), static_cast<float>(f.gpu_power_mw) / 1000.0f,
           static_cast<float>(power), sm_clock);
    }
  }

  // ---- 5. hard page-fault bursts ------------------------------------------------
  if ((f.flags & kFrameFaultsValid) != 0) {
    const float faults = static_cast<float>(f.hard_faults_ps);
    if (!faults_init_) {
      faults_baseline_ = faults;
      faults_init_ = true;
    } else {
      const float threshold = std::max(static_cast<float>(cfg_.hard_fault_abs_per_sec),
                                       cfg_.hard_fault_baseline_ratio * std::max(faults_baseline_, 1.0f));
      if (faults >= threshold && cooled_down(AnomalyKind::HardFaultBurst, ts, cfg_.hard_fault_cooldown_ms)) {
        emit(out, f, AnomalyKind::HardFaultBurst, faults >= 4.0f * threshold ? Severity::Critical : Severity::Warning,
             kNoCore, 0, faults, threshold, faults_baseline_);
      }
      const double dt_s = std::clamp(dt_ns * 1e-9, 0.0, 1.0);
      const double tau = std::max(static_cast<double>(cfg_.hard_fault_baseline_tau_s), 1e-3);
      const float alpha = static_cast<float>(1.0 - std::exp(-dt_s / tau));
      faults_baseline_ += alpha * (faults - faults_baseline_);
    }
  }

  // ---- 6. VRAM allocation spikes ------------------------------------------------
  if ((f.flags & kFrameGpuPresent) != 0 && f.gpu_vram_total_mb > 0) {
    const std::uint32_t used = f.gpu_vram_used_mb;
    if (vram_filled_ == vram_hist_.size()) {
      const std::uint32_t past = vram_hist_[vram_pos_];  // value one window ago
      const float delta = static_cast<float>(used) - static_cast<float>(past);
      const float threshold = std::max(static_cast<float>(cfg_.vram_spike_mb),
                                       cfg_.vram_spike_fraction * static_cast<float>(f.gpu_vram_total_mb));
      if (delta >= threshold && cooled_down(AnomalyKind::VramSpike, ts, cfg_.vram_cooldown_ms)) {
        const bool nearly_full = static_cast<double>(used) >= 0.95 * static_cast<double>(f.gpu_vram_total_mb);
        emit(out, f, AnomalyKind::VramSpike, nearly_full ? Severity::Critical : Severity::Warning, kNoCore,
             frames_to_ms(cfg_.vram_window_frames), delta, threshold, static_cast<float>(past));
      }
    }
    vram_hist_[vram_pos_] = used;
    vram_pos_ = (vram_pos_ + 1) % vram_hist_.size();
    if (vram_filled_ < vram_hist_.size()) ++vram_filled_;
  }

  have_prev_ = true;
  prev_ts_ = ts;
  return out.size() - before;
}

}  // namespace chronotrace