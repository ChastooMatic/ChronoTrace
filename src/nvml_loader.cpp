#include "chronotrace/nvml_loader.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#else
#  include <dlfcn.h>
#endif

namespace chronotrace {

namespace {

// ---- minimal NVML ABI (mirrors nvml.h; we deliberately do not include it) -----------
namespace abi {

using Return = int;
constexpr Return kSuccess = 0;
constexpr Return kNotSupported = 3;
using Device = void*;

struct Utilization {
  unsigned int gpu;
  unsigned int memory;
};
struct Memory {
  unsigned long long total;
  unsigned long long free;
  unsigned long long used;
};

constexpr unsigned int kClockGraphics = 0;
constexpr unsigned int kClockSm = 1;
constexpr unsigned int kClockMem = 2;
constexpr unsigned int kTemperatureGpu = 0;
constexpr unsigned int kPcieTx = 0;
constexpr unsigned int kPcieRx = 1;

using InitFn = Return (*)();
using ShutdownFn = Return (*)();
using GetCountFn = Return (*)(unsigned int*);
using GetHandleFn = Return (*)(unsigned int, Device*);
using GetNameFn = Return (*)(Device, char*, unsigned int);
using GetClockFn = Return (*)(Device, unsigned int, unsigned int*);
using GetUtilFn = Return (*)(Device, Utilization*);
using GetMemFn = Return (*)(Device, Memory*);
using GetTempFn = Return (*)(Device, unsigned int, unsigned int*);
using GetUIntFn = Return (*)(Device, unsigned int*);
using GetPcieFn = Return (*)(Device, unsigned int, unsigned int*);
using GetU64Fn = Return (*)(Device, unsigned long long*);
using GetPStateFn = Return (*)(Device, int*);
using GetDriverFn = Return (*)(char*, unsigned int);
using ErrorStringFn = const char* (*)(Return);

}  // namespace abi

// ---- tiny RAII wrapper over LoadLibraryA / dlopen ----------------------------------
class DynLib {
 public:
  DynLib() = default;
  DynLib(const DynLib&) = delete;
  DynLib& operator=(const DynLib&) = delete;
  ~DynLib() { close(); }

  bool open(const char* path) {
    close();
#if defined(_WIN32)
    handle_ = reinterpret_cast<void*>(::LoadLibraryA(path));
#else
    handle_ = ::dlopen(path, RTLD_NOW | RTLD_LOCAL);
#endif
    return handle_ != nullptr;
  }

  void close() noexcept {
    if (handle_ == nullptr) return;
#if defined(_WIN32)
    ::FreeLibrary(static_cast<HMODULE>(handle_));
#else
    ::dlclose(handle_);
#endif
    handle_ = nullptr;
  }

  [[nodiscard]] bool is_open() const noexcept { return handle_ != nullptr; }

  template <typename Fn>
  [[nodiscard]] Fn sym(const char* name) const noexcept {
    if (handle_ == nullptr) return nullptr;
#if defined(_WIN32)
    return reinterpret_cast<Fn>(::GetProcAddress(static_cast<HMODULE>(handle_), name));
#else
    return reinterpret_cast<Fn>(::dlsym(handle_, name));
#endif
  }

 private:
  void* handle_ = nullptr;
};

struct Api {
  abi::InitFn init = nullptr;
  abi::ShutdownFn shutdown = nullptr;
  abi::GetCountFn get_count = nullptr;
  abi::GetHandleFn get_handle = nullptr;
  abi::GetNameFn get_name = nullptr;
  abi::GetClockFn get_clock = nullptr;
  abi::GetUtilFn get_util = nullptr;
  abi::GetMemFn get_mem = nullptr;
  abi::GetTempFn get_temp = nullptr;
  abi::GetUIntFn get_power = nullptr;
  abi::GetUIntFn get_fan = nullptr;
  abi::GetPcieFn get_pcie = nullptr;
  abi::GetU64Fn get_throttle = nullptr;
  abi::GetPStateFn get_pstate = nullptr;
  abi::GetDriverFn get_driver = nullptr;
  abi::ErrorStringFn error_string = nullptr;
};

[[nodiscard]] std::vector<std::string> candidate_paths() {
  std::vector<std::string> paths;
  if (const char* env = std::getenv("CHRONOTRACE_NVML_PATH"); env != nullptr && *env != '\0') {
    paths.emplace_back(env);
  }
#if defined(_WIN32)
  // Prefer absolute paths so a rogue nvml.dll next to the binary / in the CWD cannot win.
  char sysdir[MAX_PATH] = {};
  const UINT n = ::GetSystemDirectoryA(sysdir, MAX_PATH);
  if (n > 0 && n < MAX_PATH) paths.emplace_back(std::string(sysdir) + "\\nvml.dll");
  if (const char* pf = std::getenv("ProgramFiles"); pf != nullptr && *pf != '\0') {
    paths.emplace_back(std::string(pf) + "\\NVIDIA Corporation\\NVSMI\\nvml.dll");
  }
  paths.emplace_back("nvml.dll");
#else
  paths.emplace_back("libnvidia-ml.so.1");
  paths.emplace_back("libnvidia-ml.so");
  paths.emplace_back("/usr/lib/wsl/lib/libnvidia-ml.so.1");  // WSL2
#endif
  return paths;
}

[[nodiscard]] std::uint32_t clamp_mhz(unsigned int v) noexcept { return v; }

}  // namespace

struct NvmlLibrary::Impl {
  DynLib lib;
  Api api;
  std::string path;
  std::string driver;
  std::vector<abi::Device> devices;
  std::vector<std::uint32_t> unsupported;  // per device: kGpuField* bits known to be unsupported
  bool initialized = false;

  Impl() = default;
  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;
  ~Impl() {
    if (initialized && api.shutdown != nullptr) api.shutdown();
  }
};

NvmlLibrary::NvmlLibrary(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
NvmlLibrary::~NvmlLibrary() = default;

std::unique_ptr<NvmlLibrary> NvmlLibrary::load(std::string* error) {
  auto fail = [&](std::string message) -> std::unique_ptr<NvmlLibrary> {
    if (error != nullptr) *error = std::move(message);
    return nullptr;
  };

  if (const char* off = std::getenv("CHRONOTRACE_DISABLE_NVML");
      off != nullptr && *off != '\0' && std::strcmp(off, "0") != 0) {
    return fail("disabled via CHRONOTRACE_DISABLE_NVML");
  }

  auto impl = std::make_unique<Impl>();

  std::string tried;
  for (const std::string& candidate : candidate_paths()) {
    if (impl->lib.open(candidate.c_str())) {
      impl->path = candidate;
      break;
    }
    if (!tried.empty()) tried += ", ";
    tried += candidate;
  }
  if (!impl->lib.is_open()) return fail("NVML library not found (tried: " + tried + ")");

  Api& a = impl->api;
  DynLib& lib = impl->lib;
  a.init = lib.sym<abi::InitFn>("nvmlInit_v2");
  if (a.init == nullptr) a.init = lib.sym<abi::InitFn>("nvmlInit");
  a.shutdown = lib.sym<abi::ShutdownFn>("nvmlShutdown");
  a.get_count = lib.sym<abi::GetCountFn>("nvmlDeviceGetCount_v2");
  if (a.get_count == nullptr) a.get_count = lib.sym<abi::GetCountFn>("nvmlDeviceGetCount");
  a.get_handle = lib.sym<abi::GetHandleFn>("nvmlDeviceGetHandleByIndex_v2");
  if (a.get_handle == nullptr) a.get_handle = lib.sym<abi::GetHandleFn>("nvmlDeviceGetHandleByIndex");
  a.get_name = lib.sym<abi::GetNameFn>("nvmlDeviceGetName");
  a.get_clock = lib.sym<abi::GetClockFn>("nvmlDeviceGetClockInfo");
  a.get_util = lib.sym<abi::GetUtilFn>("nvmlDeviceGetUtilizationRates");
  a.get_mem = lib.sym<abi::GetMemFn>("nvmlDeviceGetMemoryInfo");
  a.get_temp = lib.sym<abi::GetTempFn>("nvmlDeviceGetTemperature");
  a.get_power = lib.sym<abi::GetUIntFn>("nvmlDeviceGetPowerUsage");
  a.get_fan = lib.sym<abi::GetUIntFn>("nvmlDeviceGetFanSpeed");
  a.get_pcie = lib.sym<abi::GetPcieFn>("nvmlDeviceGetPcieThroughput");
  a.get_throttle = lib.sym<abi::GetU64Fn>("nvmlDeviceGetCurrentClocksEventReasons");
  if (a.get_throttle == nullptr) {
    a.get_throttle = lib.sym<abi::GetU64Fn>("nvmlDeviceGetCurrentClocksThrottleReasons");
  }
  a.get_pstate = lib.sym<abi::GetPStateFn>("nvmlDeviceGetPerformanceState");
  a.get_driver = lib.sym<abi::GetDriverFn>("nvmlSystemGetDriverVersion");
  a.error_string = lib.sym<abi::ErrorStringFn>("nvmlErrorString");

  if (a.init == nullptr || a.shutdown == nullptr || a.get_count == nullptr || a.get_handle == nullptr) {
    return fail("NVML library '" + impl->path + "' is missing required entry points");
  }

  if (const int rc = a.init(); rc != abi::kSuccess) {
    std::string msg = "nvmlInit failed (code " + std::to_string(rc) + ")";
    if (a.error_string != nullptr) {
      if (const char* text = a.error_string(rc); text != nullptr) msg += std::string(": ") + text;
    }
    return fail(std::move(msg));
  }
  impl->initialized = true;  // from here on ~Impl() calls nvmlShutdown

  unsigned int count = 0;
  if (const int rc = a.get_count(&count); rc != abi::kSuccess) {
    return fail("nvmlDeviceGetCount failed (code " + std::to_string(rc) + ")");
  }
  if (count == 0) return fail("NVML loaded but no NVIDIA GPU was found");

  constexpr unsigned int kMaxDevices = 16;
  for (unsigned int i = 0; i < std::min(count, kMaxDevices); ++i) {
    abi::Device dev = nullptr;
    if (a.get_handle(i, &dev) == abi::kSuccess && dev != nullptr) impl->devices.push_back(dev);
  }
  if (impl->devices.empty()) return fail("NVML could not open any GPU handle");
  impl->unsupported.assign(impl->devices.size(), 0);

  if (a.get_driver != nullptr) {
    char buf[96] = {};
    if (a.get_driver(buf, sizeof(buf)) == abi::kSuccess) impl->driver = buf;
  }

  return std::unique_ptr<NvmlLibrary>(new NvmlLibrary(std::move(impl)));
}

std::uint32_t NvmlLibrary::device_count() const noexcept {
  return static_cast<std::uint32_t>(impl_->devices.size());
}

const std::string& NvmlLibrary::driver_version() const noexcept { return impl_->driver; }
const std::string& NvmlLibrary::library_path() const noexcept { return impl_->path; }

std::string NvmlLibrary::device_name(std::uint32_t index) const {
  if (index >= impl_->devices.size() || impl_->api.get_name == nullptr) return {};
  char buf[96] = {};
  if (impl_->api.get_name(impl_->devices[index], buf, sizeof(buf)) != abi::kSuccess) return {};
  return buf;
}

bool NvmlLibrary::sample(std::uint32_t index, bool include_pcie, GpuSample& out) {
  out = GpuSample{};
  Impl& m = *impl_;
  if (index >= m.devices.size()) return false;
  const abi::Device dev = m.devices[index];
  const Api& api = m.api;
  std::uint32_t& unsupported = m.unsupported[index];

  // Runs `call` unless the field is known to be unsupported. A call that
  // reports NOT_SUPPORTED permanently disables that field for this GPU.
  auto run = [&](std::uint32_t field, bool available, auto&& call) -> bool {
    if (!available || (unsupported & field) != 0) return false;
    const int rc = call();
    if (rc == abi::kSuccess) {
      out.valid_fields |= field;
      return true;
    }
    if (rc == abi::kNotSupported) unsupported |= field;
    return false;
  };

  run(kGpuFieldClocks, api.get_clock != nullptr, [&] {
    unsigned int core = 0;
    const int rc = api.get_clock(dev, abi::kClockGraphics, &core);
    if (rc != abi::kSuccess) return rc;
    out.core_clock_mhz = clamp_mhz(core);
    unsigned int sm = 0;
    out.sm_clock_mhz = api.get_clock(dev, abi::kClockSm, &sm) == abi::kSuccess ? clamp_mhz(sm) : out.core_clock_mhz;
    unsigned int mem = 0;
    if (api.get_clock(dev, abi::kClockMem, &mem) == abi::kSuccess) out.mem_clock_mhz = clamp_mhz(mem);
    return rc;
  });

  run(kGpuFieldUtilization, api.get_util != nullptr, [&] {
    abi::Utilization u{};
    const int rc = api.get_util(dev, &u);
    if (rc == abi::kSuccess) {
      out.util_pct = u.gpu;
      out.mem_util_pct = u.memory;
    }
    return rc;
  });

  run(kGpuFieldMemory, api.get_mem != nullptr, [&] {
    abi::Memory mem{};
    const int rc = api.get_mem(dev, &mem);
    if (rc == abi::kSuccess) {
      out.vram_used_bytes = mem.used;
      out.vram_total_bytes = mem.total;
    }
    return rc;
  });

  run(kGpuFieldTemperature, api.get_temp != nullptr, [&] {
    unsigned int t = 0;
    const int rc = api.get_temp(dev, abi::kTemperatureGpu, &t);
    if (rc == abi::kSuccess) out.temperature_c = static_cast<std::int32_t>(t);
    return rc;
  });

  run(kGpuFieldPower, api.get_power != nullptr, [&] {
    unsigned int mw = 0;
    const int rc = api.get_power(dev, &mw);
    if (rc == abi::kSuccess) out.power_mw = mw;
    return rc;
  });

  run(kGpuFieldFan, api.get_fan != nullptr, [&] {
    unsigned int pct = 0;
    const int rc = api.get_fan(dev, &pct);
    if (rc == abi::kSuccess) out.fan_pct = pct;
    return rc;
  });

  run(kGpuFieldThrottle, api.get_throttle != nullptr, [&] {
    unsigned long long reasons = 0;
    const int rc = api.get_throttle(dev, &reasons);
    if (rc == abi::kSuccess) out.throttle_reasons = reasons;
    return rc;
  });

  run(kGpuFieldPState, api.get_pstate != nullptr, [&] {
    int ps = 0;
    const int rc = api.get_pstate(dev, &ps);
    if (rc == abi::kSuccess) out.pstate = ps < 0 ? 0u : static_cast<std::uint32_t>(ps);
    return rc;
  });

  run(kGpuFieldPcie, include_pcie && api.get_pcie != nullptr, [&] {
    unsigned int tx = 0;
    unsigned int rx = 0;
    int rc = api.get_pcie(dev, abi::kPcieTx, &tx);
    if (rc != abi::kSuccess) return rc;
    rc = api.get_pcie(dev, abi::kPcieRx, &rx);
    if (rc == abi::kSuccess) {
      out.pcie_tx_kbps = tx;
      out.pcie_rx_kbps = rx;
    }
    return rc;
  });

  return out.valid_fields != 0;
}

void apply_gpu_sample(const GpuSample& s, TelemetryFrame& f) noexcept {
  if (s.valid_fields == 0) return;
  f.flags |= kFrameGpuPresent;

  if ((s.valid_fields & kGpuFieldClocks) != 0) {
    f.gpu_core_clock_mhz = saturate_u16(s.core_clock_mhz);
    f.gpu_sm_clock_mhz = saturate_u16(s.sm_clock_mhz);
    f.gpu_mem_clock_mhz = saturate_u16(s.mem_clock_mhz);
  }
  if ((s.valid_fields & kGpuFieldUtilization) != 0) {
    f.gpu_util_pct = static_cast<std::uint8_t>(std::min<std::uint32_t>(s.util_pct, 100));
    f.gpu_mem_util_pct = static_cast<std::uint8_t>(std::min<std::uint32_t>(s.mem_util_pct, 100));
  }
  if ((s.valid_fields & kGpuFieldMemory) != 0) {
    f.gpu_vram_used_mb = saturate_u32(s.vram_used_bytes >> 20);
    f.gpu_vram_total_mb = saturate_u32(s.vram_total_bytes >> 20);
  }
  if ((s.valid_fields & kGpuFieldTemperature) != 0) {
    f.gpu_temp_c = static_cast<std::int16_t>(std::clamp<std::int32_t>(s.temperature_c, -200, 1000));
  }
  if ((s.valid_fields & kGpuFieldPower) != 0) {
    f.gpu_power_mw = s.power_mw;
    f.flags |= kFrameGpuPowerValid;
  }
  if ((s.valid_fields & kGpuFieldFan) != 0) {
    f.gpu_fan_pct = static_cast<std::uint8_t>(std::min<std::uint32_t>(s.fan_pct, 100));
    f.flags |= kFrameGpuFanValid;
  }
  if ((s.valid_fields & kGpuFieldPcie) != 0) {
    f.gpu_pcie_tx_kbps = s.pcie_tx_kbps;
    f.gpu_pcie_rx_kbps = s.pcie_rx_kbps;
    f.flags |= kFrameGpuPcieValid;
  }
  if ((s.valid_fields & kGpuFieldThrottle) != 0) {
    f.gpu_throttle_flags = static_cast<std::uint16_t>(s.throttle_reasons & 0xFFFFu);
  }
  if ((s.valid_fields & kGpuFieldPState) != 0) {
    f.gpu_pstate = static_cast<std::uint8_t>(std::min<std::uint32_t>(s.pstate, 255));
  }
}

}  // namespace chronotrace
