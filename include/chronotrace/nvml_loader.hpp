// ChronoTrace - runtime-loaded NVML (NVIDIA Management Library) access.
//
// The binary never links against CUDA or NVML. At startup NvmlLibrary::load()
// opens nvml.dll (Windows) or libnvidia-ml.so.1 (Linux) with LoadLibraryA /
// dlopen and resolves the handful of entry points it needs with
// GetProcAddress / dlsym. If the library, the driver or a GPU is missing,
// load() returns nullptr plus a human-readable reason and the rest of the
// profiler simply runs without GPU telemetry.
//
// Environment overrides:
//   CHRONOTRACE_NVML_PATH=<file>     try this library first
//   CHRONOTRACE_DISABLE_NVML=1       never load NVML

#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include "chronotrace/frame.hpp"

namespace chronotrace {

// Bits of GpuSample::valid_fields.
inline constexpr std::uint32_t kGpuFieldClocks = 1u << 0;
inline constexpr std::uint32_t kGpuFieldUtilization = 1u << 1;
inline constexpr std::uint32_t kGpuFieldMemory = 1u << 2;
inline constexpr std::uint32_t kGpuFieldTemperature = 1u << 3;
inline constexpr std::uint32_t kGpuFieldPower = 1u << 4;
inline constexpr std::uint32_t kGpuFieldFan = 1u << 5;
inline constexpr std::uint32_t kGpuFieldPcie = 1u << 6;
inline constexpr std::uint32_t kGpuFieldThrottle = 1u << 7;
inline constexpr std::uint32_t kGpuFieldPState = 1u << 8;

// One snapshot of a GPU. Trivially copyable and a multiple of 8 bytes so it can
// travel through SpscRing<GpuSample, N> between the GPU poller and the sampler.
struct GpuSample {
  std::uint64_t vram_used_bytes = 0;
  std::uint64_t vram_total_bytes = 0;
  std::uint64_t throttle_reasons = 0;  // NVML clocks-throttle-reason bitmask
  std::uint32_t valid_fields = 0;      // kGpuField* bits; 0 == nothing could be read
  std::uint32_t core_clock_mhz = 0;
  std::uint32_t sm_clock_mhz = 0;
  std::uint32_t mem_clock_mhz = 0;
  std::uint32_t util_pct = 0;
  std::uint32_t mem_util_pct = 0;
  std::uint32_t power_mw = 0;
  std::uint32_t fan_pct = 0;
  std::uint32_t pcie_tx_kbps = 0;
  std::uint32_t pcie_rx_kbps = 0;
  std::uint32_t pstate = 0;
  std::int32_t temperature_c = 0;
};
static_assert(sizeof(GpuSample) % 8 == 0);
static_assert(std::is_trivially_copyable_v<GpuSample>);

class NvmlLibrary {
 public:
  // Loads and initialises NVML. Returns nullptr (and fills *error) on failure.
  [[nodiscard]] static std::unique_ptr<NvmlLibrary> load(std::string* error = nullptr);

  NvmlLibrary(const NvmlLibrary&) = delete;
  NvmlLibrary& operator=(const NvmlLibrary&) = delete;
  ~NvmlLibrary();

  [[nodiscard]] std::uint32_t device_count() const noexcept;
  [[nodiscard]] const std::string& driver_version() const noexcept;
  [[nodiscard]] const std::string& library_path() const noexcept;
  [[nodiscard]] std::string device_name(std::uint32_t index) const;

  // Reads every supported metric of GPU `index` into `out`. Fields the GPU or
  // driver does not support (e.g. fan speed on laptops) are remembered and
  // skipped on later calls. Returns false if nothing could be read.
  //
  // include_pcie = true queries the PCIe throughput counters, which NVML
  // measures over a ~20 ms window: the call can block for tens of
  // milliseconds, so use it from a dedicated poller thread at a low rate.
  // When false, the PCIe fields are left invalid in `out`.
  [[nodiscard]] bool sample(std::uint32_t index, bool include_pcie, GpuSample& out);

 private:
  struct Impl;
  explicit NvmlLibrary(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

// Copies the valid fields of `sample` into `frame` (and sets the matching
// kFrame* flags). Fields that are not valid in `sample` leave `frame` as is.
void apply_gpu_sample(const GpuSample& sample, TelemetryFrame& frame) noexcept;

}  // namespace chronotrace
