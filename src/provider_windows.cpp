// Windows telemetry provider.
//
//   every tick (100 Hz)  GetSystemTimes (aggregate user/kernel/idle) and
//                        NtQuerySystemInformation(SystemProcessorPerformanceInformation)
//                        for per-core load - both are cheap kernel counters.
//   slow tier  (10 Hz)   GlobalMemoryStatusEx (RAM + commit), the page-file
//                        usage (NtQuerySystemInformation) and one PDH query with
//                        the counters that have no cheap Win32 equivalent:
//                          context switches/s, hard faults (page reads)/s, page
//                          faults/s, disk read/write bytes/s, disk queue length,
//                          disk busy %, processor frequency & performance.
//
// PdhCollectQueryData costs on the order of a millisecond, which is why PDH is
// only touched at 10 Hz and its results are cached between polls.
//
// CPU utilisation is computed over a short trailing window (kCpuWindow samples)
// to smooth counter granularity. CPU package temperature has no user-mode API on
// Windows without a kernel driver, so cpu_temp is reported as unavailable and
// the CPU throttle detector relies on frequency collapse alone.

#include "chronotrace/provider.hpp"

#ifndef _WIN32
#  error "provider_windows.cpp can only be built for Windows"
#endif

#ifndef WIN32_LEAN_AND_MEAN
#  define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#  define NOMINMAX
#endif
#include <windows.h>
// pdh.h must come after windows.h
#include <pdh.h>
#include <pdhmsg.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#if defined(_MSC_VER)
#  pragma comment(lib, "pdh.lib")
#  pragma comment(lib, "advapi32.lib")
#endif

namespace chronotrace {

namespace {

constexpr std::size_t kCpuWindow = 4;  // 40 ms trailing window

// ---- ntdll: declared locally so we do not depend on winternl.h / the DDK ---------------------------
struct NtProcessorPerformance {
  LARGE_INTEGER IdleTime;
  LARGE_INTEGER KernelTime;  // includes IdleTime
  LARGE_INTEGER UserTime;
  LARGE_INTEGER DpcTime;
  LARGE_INTEGER InterruptTime;
  ULONG InterruptCount;
};
struct NtPageFileInformation {
  ULONG NextEntryOffset;
  ULONG TotalSize;   // pages
  ULONG TotalInUse;  // pages
  ULONG PeakUsage;   // pages
};
using NtQuerySystemInformationFn = LONG(NTAPI*)(ULONG, PVOID, ULONG, PULONG);
constexpr ULONG kSystemProcessorPerformanceInformation = 8;
constexpr ULONG kSystemPageFileInformation = 18;

[[nodiscard]] std::uint64_t filetime_to_u64(const FILETIME& ft) noexcept {
  return (static_cast<std::uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
}

struct CpuSnapshot {
  std::uint64_t ts_ns = 0;
  std::uint64_t idle = 0;
  std::uint64_t kernel = 0;  // includes idle
  std::uint64_t user = 0;
  std::size_t cores = 0;
  std::array<std::uint64_t, kMaxCores> core_busy{};
  std::array<std::uint64_t, kMaxCores> core_total{};
};

[[nodiscard]] double ratio(std::uint64_t part, std::uint64_t whole) noexcept {
  return whole == 0 ? 0.0 : static_cast<double>(part) / static_cast<double>(whole);
}

// ---- PDH -----------------------------------------------------------------------------------------------
enum Counter : std::size_t {
  kCtxSwitches,
  kPageReads,
  kPageFaults,
  kDiskRead,
  kDiskWrite,
  kDiskQueue,
  kDiskTime,
  kCpuFreq,
  kCpuPerf,
  kCounterCount
};

constexpr const wchar_t* kCounterPaths[kCounterCount] = {
    L"\\System\\Context Switches/sec",
    L"\\Memory\\Page Reads/sec",
    L"\\Memory\\Page Faults/sec",
    L"\\PhysicalDisk(_Total)\\Disk Read Bytes/sec",
    L"\\PhysicalDisk(_Total)\\Disk Write Bytes/sec",
    L"\\PhysicalDisk(_Total)\\Current Disk Queue Length",
    L"\\PhysicalDisk(_Total)\\% Disk Time",
    L"\\Processor Information(_Total)\\Processor Frequency",
    L"\\Processor Information(_Total)\\% Processor Performance",
};

class PdhQuery {
 public:
  PdhQuery() = default;
  PdhQuery(const PdhQuery&) = delete;
  PdhQuery& operator=(const PdhQuery&) = delete;
  ~PdhQuery() {
    if (query_ != nullptr) ::PdhCloseQuery(query_);
  }

  // Counters that cannot be added (missing on this system / localised names are
  // avoided by PdhAddEnglishCounter) are simply reported as unavailable.
  bool open() {
    if (::PdhOpenQueryW(nullptr, 0, &query_) != ERROR_SUCCESS) {
      query_ = nullptr;
      return false;
    }
    bool any = false;
    for (std::size_t i = 0; i < kCounterCount; ++i) {
      if (::PdhAddEnglishCounterW(query_, kCounterPaths[i], 0, &handles_[i]) == ERROR_SUCCESS) {
        any = true;
      } else {
        handles_[i] = nullptr;
      }
    }
    if (any) (void)::PdhCollectQueryData(query_);  // baseline for rate counters
    return any;
  }

  [[nodiscard]] bool collect() noexcept { return query_ != nullptr && ::PdhCollectQueryData(query_) == ERROR_SUCCESS; }

  [[nodiscard]] bool value(Counter c, double& out) const noexcept {
    if (handles_[c] == nullptr) return false;
    PDH_FMT_COUNTERVALUE v{};
    DWORD type = 0;
    if (::PdhGetFormattedCounterValue(handles_[c], PDH_FMT_DOUBLE | PDH_FMT_NOCAP100, &type, &v) != ERROR_SUCCESS) return false;
    if (v.CStatus != PDH_CSTATUS_VALID_DATA && v.CStatus != PDH_CSTATUS_NEW_DATA) return false;
    out = v.doubleValue;
    return true;
  }

 private:
  PDH_HQUERY query_ = nullptr;
  std::array<PDH_HCOUNTER, kCounterCount> handles_{};
};

struct Cached {
  std::uint32_t ram_used_mb = 0;
  std::uint32_t ram_total_mb = 0;
  std::uint32_t commit_used_mb = 0;
  std::uint32_t commit_limit_mb = 0;
  std::uint32_t swap_used_mb = 0;
  std::uint32_t swap_total_mb = 0;
  std::uint32_t ctx_switches_ps = 0;
  std::uint32_t hard_faults_ps = 0;
  std::uint32_t page_faults_ps = 0;
  std::uint32_t disk_read_kbps = 0;
  std::uint32_t disk_write_kbps = 0;
  std::uint16_t disk_queue_x100 = 0;
  std::uint16_t disk_busy_x100 = 0;
  std::uint16_t freq_mhz = 0;
  bool ctx_valid = false;
  bool faults_valid = false;
  bool disk_valid = false;
  bool freq_valid = false;
};

[[nodiscard]] std::string registry_string(const char* subkey, const char* name) {
  char buf[256] = {};
  DWORD size = sizeof(buf);
  if (::RegGetValueA(HKEY_LOCAL_MACHINE, subkey, name, RRF_RT_REG_SZ, nullptr, buf, &size) != ERROR_SUCCESS) return {};
  return buf;
}

class WindowsProvider final : public ITelemetryProvider {
 public:
  bool initialize(std::string& error) override;
  [[nodiscard]] const HostInfo& host_info() const noexcept override { return host_; }
  void sample(TelemetryFrame& f, std::uint64_t tick, std::uint64_t dt_ns) noexcept override;

 private:
  void sample_cpu(TelemetryFrame& f) noexcept;
  void poll_slow() noexcept;
  void fill_host_info();

  HostInfo host_;
  Cached cache_;
  PdhQuery pdh_;
  bool pdh_ok_ = false;

  NtQuerySystemInformationFn nt_query_ = nullptr;
  std::vector<NtProcessorPerformance> perf_buf_;
  std::vector<char> pagefile_buf_;
  std::uint64_t page_size_ = 4096;

  std::size_t logical_cores_ = 0;
  std::size_t cores_ = 0;
  std::array<CpuSnapshot, kCpuWindow + 1> hist_{};
  std::uint64_t cpu_n_ = 0;
};

bool WindowsProvider::initialize(std::string& error) {
  logical_cores_ = ::GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
  if (logical_cores_ == 0) {
    error = "GetActiveProcessorCount returned 0";
    return false;
  }
  cores_ = std::min<std::size_t>(logical_cores_, kMaxCores);

  FILETIME idle{}, kernel{}, user{};
  if (!::GetSystemTimes(&idle, &kernel, &user)) {
    error = "GetSystemTimes failed (error " + std::to_string(::GetLastError()) + ")";
    return false;
  }

  if (HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll")) {
    nt_query_ = reinterpret_cast<NtQuerySystemInformationFn>(::GetProcAddress(ntdll, "NtQuerySystemInformation"));
  }
  perf_buf_.resize(logical_cores_);
  pagefile_buf_.resize(8192);

  SYSTEM_INFO si{};
  ::GetSystemInfo(&si);
  page_size_ = si.dwPageSize != 0 ? si.dwPageSize : 4096;

  pdh_ok_ = pdh_.open();  // optional: without PDH the corresponding metrics are just flagged invalid

  fill_host_info();
  host_.core_count = static_cast<std::uint16_t>(cores_);
  return true;
}

void WindowsProvider::fill_host_info() {
  char name[MAX_COMPUTERNAME_LENGTH + 1] = {};
  DWORD size = static_cast<DWORD>(sizeof(name));
  if (::GetComputerNameA(name, &size)) host_.hostname = name;

  host_.cpu_name = registry_string("HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", "ProcessorNameString");
  while (!host_.cpu_name.empty() && host_.cpu_name.front() == ' ') host_.cpu_name.erase(host_.cpu_name.begin());

  const char* nt = "SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion";
  std::string product = registry_string(nt, "ProductName");
  const std::string build = registry_string(nt, "CurrentBuildNumber");
  const std::string display = registry_string(nt, "DisplayVersion");
  if (product.empty()) product = "Windows";
  // ProductName still says "Windows 10" on Windows 11; builds >= 22000 are Windows 11.
  if (!build.empty() && std::strtol(build.c_str(), nullptr, 10) >= 22000) {
    const std::size_t pos = product.find("Windows 10");
    if (pos != std::string::npos) product.replace(pos, 10, "Windows 11");
  }
  host_.os_name = product;
  if (!display.empty()) host_.os_name += " " + display;
  if (!build.empty()) host_.os_name += " (build " + build + ")";
}

void WindowsProvider::sample_cpu(TelemetryFrame& f) noexcept {
  CpuSnapshot& cur = hist_[cpu_n_ % hist_.size()];
  FILETIME idle{}, kernel{}, user{};
  f.core_count = static_cast<std::uint16_t>(cores_);
  if (!::GetSystemTimes(&idle, &kernel, &user)) return;

  cur.ts_ns = f.timestamp_ns;
  cur.idle = filetime_to_u64(idle);
  cur.kernel = filetime_to_u64(kernel);
  cur.user = filetime_to_u64(user);
  cur.cores = 0;

  if (nt_query_ != nullptr) {
    ULONG returned = 0;
    const LONG status = nt_query_(kSystemProcessorPerformanceInformation, perf_buf_.data(),
                                  static_cast<ULONG>(perf_buf_.size() * sizeof(NtProcessorPerformance)), &returned);
    if (status >= 0) {
      const std::size_t n = std::min<std::size_t>(returned / sizeof(NtProcessorPerformance), cores_);
      for (std::size_t i = 0; i < n; ++i) {
        const auto& p = perf_buf_[i];
        const auto idle_t = static_cast<std::uint64_t>(p.IdleTime.QuadPart);
        const auto kernel_t = static_cast<std::uint64_t>(p.KernelTime.QuadPart);
        const auto user_t = static_cast<std::uint64_t>(p.UserTime.QuadPart);
        cur.core_busy[i] = (kernel_t - std::min(kernel_t, idle_t)) + user_t;
        cur.core_total[i] = kernel_t + user_t;
      }
      cur.cores = n;
    }
  }

  const std::size_t span = static_cast<std::size_t>(std::min<std::uint64_t>(cpu_n_, kCpuWindow));
  const CpuSnapshot& base = hist_[(cpu_n_ - span) % hist_.size()];
  if (span > 0) {
    const std::uint64_t d_idle = cur.idle - base.idle;
    const std::uint64_t d_kernel = cur.kernel - base.kernel;
    const std::uint64_t d_user = cur.user - base.user;
    const std::uint64_t d_total = d_kernel + d_user;  // kernel already contains idle
    if (d_total > 0) {
      const std::uint64_t d_kernel_busy = d_kernel - std::min(d_kernel, d_idle);
      f.cpu_total_x100 = x100_from_pct(100.0 * ratio(d_kernel_busy + d_user, d_total));
      f.cpu_user_x100 = x100_from_pct(100.0 * ratio(d_user, d_total));
      f.cpu_kernel_x100 = x100_from_pct(100.0 * ratio(d_kernel_busy, d_total));
    }
    const std::size_t n = std::min(cur.cores, base.cores);
    for (std::size_t i = 0; i < n; ++i) {
      f.core_util_q8[i] = q8_from_pct(100.0 * ratio(cur.core_busy[i] - base.core_busy[i], cur.core_total[i] - base.core_total[i]));
    }
  }
  ++cpu_n_;
}

void WindowsProvider::poll_slow() noexcept {
  MEMORYSTATUSEX mem{};
  mem.dwLength = sizeof(mem);
  if (::GlobalMemoryStatusEx(&mem)) {
    cache_.ram_total_mb = saturate_u32(mem.ullTotalPhys >> 20);
    cache_.ram_used_mb = saturate_u32((mem.ullTotalPhys - std::min(mem.ullTotalPhys, mem.ullAvailPhys)) >> 20);
    cache_.commit_limit_mb = saturate_u32(mem.ullTotalPageFile >> 20);
    cache_.commit_used_mb = saturate_u32((mem.ullTotalPageFile - std::min(mem.ullTotalPageFile, mem.ullAvailPageFile)) >> 20);
  }

  if (nt_query_ != nullptr) {
    ULONG returned = 0;
    const LONG status = nt_query_(kSystemPageFileInformation, pagefile_buf_.data(), static_cast<ULONG>(pagefile_buf_.size()), &returned);
    if (status >= 0) {
      std::uint64_t total_pages = 0;
      std::uint64_t used_pages = 0;
      const char* p = pagefile_buf_.data();
      for (;;) {
        NtPageFileInformation info{};
        std::memcpy(&info, p, sizeof(info));
        total_pages += info.TotalSize;
        used_pages += info.TotalInUse;
        if (info.NextEntryOffset == 0) break;
        p += info.NextEntryOffset;
        if (p + sizeof(info) > pagefile_buf_.data() + pagefile_buf_.size()) break;
      }
      cache_.swap_total_mb = saturate_u32((total_pages * page_size_) >> 20);
      cache_.swap_used_mb = saturate_u32((used_pages * page_size_) >> 20);
    }
  }

  if (!pdh_ok_ || !pdh_.collect()) return;
  double v = 0.0;
  if (pdh_.value(kCtxSwitches, v)) {
    cache_.ctx_switches_ps = saturate_u32(static_cast<std::uint64_t>(std::max(v, 0.0)));
    cache_.ctx_valid = true;
  }
  double reads = 0.0;
  double faults = 0.0;
  const bool have_reads = pdh_.value(kPageReads, reads);
  const bool have_faults = pdh_.value(kPageFaults, faults);
  if (have_reads) cache_.hard_faults_ps = saturate_u32(static_cast<std::uint64_t>(std::max(reads, 0.0)));
  if (have_faults) cache_.page_faults_ps = saturate_u32(static_cast<std::uint64_t>(std::max(faults, 0.0)));
  cache_.faults_valid = have_reads;

  double rd = 0.0, wr = 0.0, q = 0.0, busy = 0.0;
  const bool have_rd = pdh_.value(kDiskRead, rd);
  const bool have_wr = pdh_.value(kDiskWrite, wr);
  if (have_rd) cache_.disk_read_kbps = saturate_u32(static_cast<std::uint64_t>(std::max(rd, 0.0) / 1024.0));
  if (have_wr) cache_.disk_write_kbps = saturate_u32(static_cast<std::uint64_t>(std::max(wr, 0.0) / 1024.0));
  if (pdh_.value(kDiskQueue, q)) cache_.disk_queue_x100 = x100_saturating(q);
  if (pdh_.value(kDiskTime, busy)) cache_.disk_busy_x100 = x100_from_pct(busy);  // % Disk Time may exceed 100; clamped
  cache_.disk_valid = have_rd || have_wr;

  double freq = 0.0;
  double perf = 100.0;
  if (pdh_.value(kCpuFreq, freq) && freq > 0.0) {
    if (!pdh_.value(kCpuPerf, perf) || perf <= 0.0) perf = 100.0;
    cache_.freq_mhz = saturate_u16(static_cast<std::uint64_t>(freq * perf / 100.0));  // effective frequency incl. boost
    cache_.freq_valid = cache_.freq_mhz > 0;
  }
}

void WindowsProvider::sample(TelemetryFrame& f, std::uint64_t tick, std::uint64_t /*dt_ns*/) noexcept {
  sample_cpu(f);
  if (tick % kSlowTickDivisor == 0) poll_slow();

  f.ram_used_mb = cache_.ram_used_mb;
  f.ram_total_mb = cache_.ram_total_mb;
  f.commit_used_mb = cache_.commit_used_mb;
  f.commit_limit_mb = cache_.commit_limit_mb;
  f.swap_used_mb = cache_.swap_used_mb;
  f.swap_total_mb = cache_.swap_total_mb;
  if (cache_.ctx_valid) {
    f.context_switches_ps = cache_.ctx_switches_ps;
    f.flags |= kFrameCtxSwitchValid;
  }
  if (cache_.faults_valid) {
    f.hard_faults_ps = cache_.hard_faults_ps;
    f.page_faults_ps = cache_.page_faults_ps;
    f.flags |= kFrameFaultsValid;
  }
  if (cache_.disk_valid) {
    f.disk_read_kbps = cache_.disk_read_kbps;
    f.disk_write_kbps = cache_.disk_write_kbps;
    f.disk_queue_x100 = cache_.disk_queue_x100;
    f.disk_busy_x100 = cache_.disk_busy_x100;
    f.flags |= kFrameDiskValid;
  }
  if (cache_.freq_valid) {
    f.cpu_freq_mhz = cache_.freq_mhz;
    f.flags |= kFrameCpuFreqValid;
  }
  // cpu_temp_x10 stays kTempUnavailable (see the file comment).
}

}  // namespace

std::unique_ptr<ITelemetryProvider> make_platform_provider() { return std::make_unique<WindowsProvider>(); }

double process_cpu_seconds() noexcept {
  FILETIME creation{}, exit_time{}, kernel{}, user{};
  if (!::GetProcessTimes(::GetCurrentProcess(), &creation, &exit_time, &kernel, &user)) return 0.0;
  return static_cast<double>(filetime_to_u64(kernel) + filetime_to_u64(user)) * 1e-7;  // 100 ns units
}

}  // namespace chronotrace
