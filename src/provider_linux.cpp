// Linux telemetry provider: /proc/stat, /proc/meminfo, /proc/vmstat,
// /proc/diskstats and a few /sys files.
//
// Files are opened once and re-read with pread(fd, ..., 0), which avoids an
// open/close pair per sample. All parsing is hand-rolled and allocation-free.
//
// CPU accuracy note: most kernels account CPU time per scheduler tick
// (USER_HZ = 100, i.e. 10 ms granularity), so a single 10 ms sample can only
// ever see 0% or 100% per core. Utilisation is therefore computed over a
// trailing window of kCpuWindow samples (100 ms), which gives 10% resolution
// per core and a smooth aggregate while the chart still updates every 10 ms.

#include "chronotrace/provider.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace chronotrace {

namespace {

constexpr std::size_t kCpuWindow = 10;
constexpr std::size_t kMaxDisks = 32;

// ---- small helpers -------------------------------------------------------------------

class ProcFile {
 public:
  ProcFile() = default;
  ProcFile(const ProcFile&) = delete;
  ProcFile& operator=(const ProcFile&) = delete;
  ProcFile(ProcFile&& other) noexcept : fd_(other.fd_), buf_(std::move(other.buf_)) { other.fd_ = -1; }
  ProcFile& operator=(ProcFile&& other) noexcept {
    if (this != &other) {
      if (fd_ >= 0) ::close(fd_);
      fd_ = other.fd_;
      buf_ = std::move(other.buf_);
      other.fd_ = -1;
    }
    return *this;
  }
  ~ProcFile() {
    if (fd_ >= 0) ::close(fd_);
  }

  bool open(const char* path, std::size_t capacity) {
    if (fd_ >= 0) ::close(fd_);
    fd_ = ::open(path, O_RDONLY | O_CLOEXEC);
    buf_.assign(capacity + 1, '\0');
    return fd_ >= 0;
  }

  [[nodiscard]] bool is_open() const noexcept { return fd_ >= 0; }

  // Re-reads the file from offset 0. Returns the number of bytes read (the
  // buffer is NUL-terminated) or -1 on error.
  [[nodiscard]] long read() noexcept {
    if (fd_ < 0) return -1;
    const ssize_t n = ::pread(fd_, buf_.data(), buf_.size() - 1, 0);
    if (n < 0) return -1;
    buf_[static_cast<std::size_t>(n)] = '\0';
    return static_cast<long>(n);
  }

  [[nodiscard]] const char* data() const noexcept { return buf_.data(); }

 private:
  int fd_ = -1;
  std::vector<char> buf_;
};

[[nodiscard]] const char* skip_blanks(const char* p) noexcept {
  while (*p == ' ' || *p == '\t') ++p;
  return p;
}

[[nodiscard]] bool parse_u64(const char*& p, std::uint64_t& out) noexcept {
  p = skip_blanks(p);
  if (*p < '0' || *p > '9') return false;
  std::uint64_t v = 0;
  while (*p >= '0' && *p <= '9') {
    v = v * 10 + static_cast<std::uint64_t>(*p - '0');
    ++p;
  }
  out = v;
  return true;
}

[[nodiscard]] bool starts_with(const char* p, const char* prefix) noexcept {
  return std::strncmp(p, prefix, std::strlen(prefix)) == 0;
}

[[nodiscard]] const char* next_line(const char* p) noexcept {
  const char* eol = std::strchr(p, '\n');
  return eol != nullptr ? eol + 1 : p + std::strlen(p);
}

[[nodiscard]] bool read_small_file(const std::string& path, std::string& out) {
  out.clear();
  const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) return false;
  char buf[256];
  const ssize_t n = ::read(fd, buf, sizeof(buf) - 1);
  ::close(fd);
  if (n <= 0) return false;
  out.assign(buf, static_cast<std::size_t>(n));
  while (!out.empty() && (out.back() == '\n' || out.back() == '\r' || out.back() == ' ')) out.pop_back();
  return true;
}

[[nodiscard]] double steady_seconds(std::uint64_t ns) noexcept { return static_cast<double>(ns) * 1e-9; }

// ---- CPU snapshots -------------------------------------------------------------------

struct CpuTimes {
  std::uint64_t active = 0;
  std::uint64_t idle = 0;
  std::uint64_t user = 0;
  std::uint64_t kernel = 0;
};

struct CpuSnapshot {
  std::uint64_t ts_ns = 0;
  std::uint64_t ctxt = 0;
  bool ctxt_valid = false;
  std::size_t cores = 0;
  CpuTimes total;
  std::array<CpuTimes, kMaxCores> core;
};

[[nodiscard]] bool parse_cpu_fields(const char* p, CpuTimes& t) noexcept {
  std::uint64_t v[8] = {};
  int n = 0;
  while (n < 8 && parse_u64(p, v[n])) ++n;
  if (n < 4) return false;
  // user nice system idle iowait irq softirq steal (guest time is already part of user)
  t.active = v[0] + v[1] + v[2] + v[5] + v[6] + v[7];
  t.idle = v[3] + v[4];
  t.user = v[0] + v[1];
  t.kernel = v[2] + v[5] + v[6];
  return true;
}

void parse_proc_stat(const char* text, CpuSnapshot& snap) noexcept {
  snap.cores = 0;
  snap.ctxt_valid = false;
  for (const char* p = text; *p != '\0'; p = next_line(p)) {
    if (starts_with(p, "cpu")) {
      if (p[3] == ' ') {
        (void)parse_cpu_fields(p + 3, snap.total);
      } else if (p[3] >= '0' && p[3] <= '9' && snap.cores < kMaxCores) {
        const char* q = p + 3;
        while (*q >= '0' && *q <= '9') ++q;  // skip the cpu id; cores are indexed by order of appearance
        if (parse_cpu_fields(q, snap.core[snap.cores])) ++snap.cores;
      }
    } else if (starts_with(p, "ctxt ")) {
      const char* q = p + 5;
      snap.ctxt_valid = parse_u64(q, snap.ctxt);
    }
  }
}

[[nodiscard]] double ratio(std::uint64_t part, std::uint64_t whole) noexcept {
  return whole == 0 ? 0.0 : static_cast<double>(part) / static_cast<double>(whole);
}

// ---- values cached between polls of the slower tiers ------------------------------------

struct Cached {
  std::uint32_t ram_used_mb = 0;
  std::uint32_t ram_total_mb = 0;
  std::uint32_t commit_used_mb = 0;
  std::uint32_t commit_limit_mb = 0;
  std::uint32_t swap_used_mb = 0;
  std::uint32_t swap_total_mb = 0;
  std::uint32_t hard_faults_ps = 0;
  std::uint32_t page_faults_ps = 0;
  std::uint32_t disk_read_kbps = 0;
  std::uint32_t disk_write_kbps = 0;
  std::uint16_t disk_queue_x100 = 0;
  std::uint16_t disk_busy_x100 = 0;
  std::uint16_t freq_mhz = 0;
  std::int16_t temp_x10 = kTempUnavailable;
  bool faults_valid = false;
  bool disk_valid = false;
  bool freq_valid = false;
  bool temp_valid = false;
};

struct DiskDevice {
  char name[32] = {};
  std::uint64_t prev_io_ms = 0;
};

[[nodiscard]] bool is_physical_disk_name(std::string_view name) noexcept {
  for (std::string_view prefix : {"loop", "ram", "zram", "dm-", "md", "fd", "sr", "nbd"}) {
    if (name.substr(0, prefix.size()) == prefix) return false;
  }
  return true;
}

class LinuxProvider final : public ITelemetryProvider {
 public:
  bool initialize(std::string& error) override;
  [[nodiscard]] const HostInfo& host_info() const noexcept override { return host_; }
  void sample(TelemetryFrame& f, std::uint64_t tick, std::uint64_t dt_ns) noexcept override;

 private:
  void sample_cpu(TelemetryFrame& f) noexcept;
  void poll_disk(std::uint64_t ts_ns) noexcept;
  void poll_memory() noexcept;
  void poll_vmstat(std::uint64_t ts_ns) noexcept;
  void poll_freq_and_temp() noexcept;
  void select_disks();
  void discover_temperature_sensor();
  void fill_host_info();

  HostInfo host_;
  Cached cache_;

  ProcFile stat_;
  ProcFile meminfo_;
  ProcFile vmstat_;
  ProcFile diskstats_;
  ProcFile temp_;
  std::vector<ProcFile> freq_files_;

  std::array<CpuSnapshot, kCpuWindow + 1> cpu_hist_{};
  std::uint64_t cpu_n_ = 0;
  std::size_t cores_ = 0;

  // disk
  std::array<DiskDevice, kMaxDisks> disks_{};
  std::size_t disk_count_ = 0;
  bool disk_primed_ = false;
  std::uint64_t prev_disk_ts_ = 0;
  std::uint64_t prev_sect_r_ = 0;
  std::uint64_t prev_sect_w_ = 0;
  std::uint64_t prev_weighted_ms_ = 0;

  // vmstat
  bool vm_primed_ = false;
  std::uint64_t prev_vm_ts_ = 0;
  std::uint64_t prev_pgfault_ = 0;
  std::uint64_t prev_pgmajfault_ = 0;
};

bool LinuxProvider::initialize(std::string& error) {
  if (!stat_.open("/proc/stat", 256 * 1024)) {
    error = "cannot open /proc/stat";
    return false;
  }
  if (stat_.read() <= 0) {
    error = "cannot read /proc/stat";
    return false;
  }
  CpuSnapshot probe{};
  parse_proc_stat(stat_.data(), probe);
  if (probe.cores == 0) {
    error = "/proc/stat contains no per-core CPU lines";
    return false;
  }
  cores_ = probe.cores;

  (void)meminfo_.open("/proc/meminfo", 16 * 1024);
  (void)vmstat_.open("/proc/vmstat", 32 * 1024);
  (void)diskstats_.open("/proc/diskstats", 64 * 1024);
  select_disks();
  discover_temperature_sensor();

  freq_files_.resize(cores_);
  std::size_t usable = 0;
  for (std::size_t i = 0; i < cores_; ++i) {
    const std::string path = "/sys/devices/system/cpu/cpu" + std::to_string(i) + "/cpufreq/scaling_cur_freq";
    if (freq_files_[i].open(path.c_str(), 31)) ++usable;
  }
  if (usable == 0) freq_files_.clear();

  fill_host_info();
  host_.core_count = static_cast<std::uint16_t>(cores_);
  return true;
}

void LinuxProvider::select_disks() {
  disk_count_ = 0;
  if (!diskstats_.is_open() || diskstats_.read() <= 0) return;
  for (const char* p = diskstats_.data(); *p != '\0' && disk_count_ < kMaxDisks; p = next_line(p)) {
    std::uint64_t major = 0;
    std::uint64_t minor = 0;
    const char* q = p;
    if (!parse_u64(q, major) || !parse_u64(q, minor)) continue;
    q = skip_blanks(q);
    const char* end = q;
    while (*end != '\0' && *end != ' ' && *end != '\t' && *end != '\n') ++end;
    const std::string_view name(q, static_cast<std::size_t>(end - q));
    if (name.empty() || name.size() >= sizeof(DiskDevice::name) || !is_physical_disk_name(name)) continue;
    struct stat st {};
    const std::string sys_path = "/sys/block/" + std::string(name);  // only whole disks live here
    if (::stat(sys_path.c_str(), &st) != 0) continue;
    std::memcpy(disks_[disk_count_].name, name.data(), name.size());
    disks_[disk_count_].name[name.size()] = '\0';
    ++disk_count_;
  }
}

void LinuxProvider::discover_temperature_sensor() {
  std::string name;
  std::string path;
  // Preferred: hwmon drivers that report the CPU package temperature as temp1_input.
  for (int i = 0; i < 32; ++i) {
    const std::string base = "/sys/class/hwmon/hwmon" + std::to_string(i);
    if (!read_small_file(base + "/name", name)) continue;
    if (name == "coretemp" || name == "k10temp" || name == "zenpower" || name == "cpu_thermal") {
      path = base + "/temp1_input";
      if (temp_.open(path.c_str(), 31)) return;
    }
  }
  for (int i = 0; i < 32; ++i) {
    const std::string base = "/sys/class/thermal/thermal_zone" + std::to_string(i);
    if (read_small_file(base + "/type", name) && name == "x86_pkg_temp") {
      path = base + "/temp";
      if (temp_.open(path.c_str(), 31)) return;
    }
  }
}

void LinuxProvider::fill_host_info() {
  char host[256] = {};
  if (::gethostname(host, sizeof(host) - 1) == 0) host_.hostname = host;

  if (std::FILE* f = std::fopen("/proc/cpuinfo", "r")) {
    char line[512];
    while (std::fgets(line, sizeof(line), f) != nullptr) {
      if (starts_with(line, "model name") || starts_with(line, "Model\t") || starts_with(line, "Hardware")) {
        if (const char* colon = std::strchr(line, ':')) {
          std::string value = skip_blanks(colon + 1);
          while (!value.empty() && (value.back() == '\n' || value.back() == ' ')) value.pop_back();
          host_.cpu_name = value;
          break;
        }
      }
    }
    std::fclose(f);
  }

  std::string pretty;
  if (std::FILE* f = std::fopen("/etc/os-release", "r")) {
    char line[512];
    while (std::fgets(line, sizeof(line), f) != nullptr) {
      if (starts_with(line, "PRETTY_NAME=")) {
        pretty = line + std::strlen("PRETTY_NAME=");
        while (!pretty.empty() && (pretty.back() == '\n' || pretty.back() == '"')) pretty.pop_back();
        if (!pretty.empty() && pretty.front() == '"') pretty.erase(pretty.begin());
        break;
      }
    }
    std::fclose(f);
  }
  struct utsname u {};
  if (::uname(&u) == 0) {
    if (pretty.empty()) pretty = u.sysname;
    pretty += std::string(" (kernel ") + u.release + ")";
  }
  host_.os_name = pretty;
}

void LinuxProvider::sample_cpu(TelemetryFrame& f) noexcept {
  CpuSnapshot& cur = cpu_hist_[cpu_n_ % cpu_hist_.size()];
  if (stat_.read() <= 0) {
    f.core_count = static_cast<std::uint16_t>(cores_);
    return;  // keep the zeroed CPU fields; the next tick tries again
  }
  cur.ts_ns = f.timestamp_ns;
  parse_proc_stat(stat_.data(), cur);

  const std::size_t span = static_cast<std::size_t>(std::min<std::uint64_t>(cpu_n_, kCpuWindow));
  const CpuSnapshot& base = cpu_hist_[(cpu_n_ - span) % cpu_hist_.size()];

  const std::uint64_t d_active = cur.total.active - base.total.active;
  const std::uint64_t d_idle = cur.total.idle - base.total.idle;
  const std::uint64_t d_total = d_active + d_idle;
  if (span > 0 && d_total > 0) {
    f.cpu_total_x100 = x100_from_pct(100.0 * ratio(d_active, d_total));
    f.cpu_user_x100 = x100_from_pct(100.0 * ratio(cur.total.user - base.total.user, d_total));
    f.cpu_kernel_x100 = x100_from_pct(100.0 * ratio(cur.total.kernel - base.total.kernel, d_total));
  }

  const std::size_t cores = std::min(cur.cores, base.cores == 0 ? cur.cores : base.cores);
  f.core_count = static_cast<std::uint16_t>(cur.cores);
  if (span > 0) {
    for (std::size_t i = 0; i < cores; ++i) {
      const std::uint64_t ca = cur.core[i].active - base.core[i].active;
      const std::uint64_t ci = cur.core[i].idle - base.core[i].idle;
      f.core_util_q8[i] = q8_from_pct(100.0 * ratio(ca, ca + ci));
    }
  }

  if (span > 0 && cur.ctxt_valid && base.ctxt_valid && cur.ts_ns > base.ts_ns) {
    const double secs = steady_seconds(cur.ts_ns - base.ts_ns);
    f.context_switches_ps = saturate_u32(static_cast<std::uint64_t>(static_cast<double>(cur.ctxt - base.ctxt) / secs));
    f.flags |= kFrameCtxSwitchValid;
  }
  ++cpu_n_;
}

void LinuxProvider::poll_disk(std::uint64_t ts_ns) noexcept {
  if (disk_count_ == 0 || diskstats_.read() <= 0) return;

  std::uint64_t sect_r = 0;
  std::uint64_t sect_w = 0;
  std::uint64_t weighted_ms = 0;
  std::array<std::uint64_t, kMaxDisks> io_ms{};
  std::array<bool, kMaxDisks> seen{};

  for (const char* p = diskstats_.data(); *p != '\0'; p = next_line(p)) {
    std::uint64_t major = 0;
    std::uint64_t minor = 0;
    const char* q = p;
    if (!parse_u64(q, major) || !parse_u64(q, minor)) continue;
    q = skip_blanks(q);
    const char* end = q;
    while (*end != '\0' && *end != ' ' && *end != '\t' && *end != '\n') ++end;
    const std::string_view name(q, static_cast<std::size_t>(end - q));
    std::size_t dev = kMaxDisks;
    for (std::size_t i = 0; i < disk_count_; ++i) {
      if (name == disks_[i].name) {
        dev = i;
        break;
      }
    }
    if (dev == kMaxDisks) continue;

    // reads, reads merged, sectors read, ms reading, writes, writes merged,
    // sectors written, ms writing, in flight, ms doing I/O, weighted ms
    std::uint64_t v[11] = {};
    const char* r = end;
    int n = 0;
    while (n < 11 && parse_u64(r, v[n])) ++n;
    if (n < 11) continue;
    sect_r += v[2];
    sect_w += v[6];
    weighted_ms += v[10];
    io_ms[dev] = v[9];
    seen[dev] = true;
  }

  if (disk_primed_ && ts_ns > prev_disk_ts_) {
    const double dt_s = steady_seconds(ts_ns - prev_disk_ts_);
    const double dt_ms = dt_s * 1000.0;
    // 512-byte sectors -> KiB/s
    cache_.disk_read_kbps = saturate_u32(static_cast<std::uint64_t>(static_cast<double>(sect_r - prev_sect_r_) * 0.5 / dt_s));
    cache_.disk_write_kbps = saturate_u32(static_cast<std::uint64_t>(static_cast<double>(sect_w - prev_sect_w_) * 0.5 / dt_s));
    cache_.disk_queue_x100 = x100_saturating(static_cast<double>(weighted_ms - prev_weighted_ms_) / dt_ms);
    double busiest = 0.0;
    for (std::size_t i = 0; i < disk_count_; ++i) {
      if (!seen[i]) continue;
      busiest = std::max(busiest, 100.0 * static_cast<double>(io_ms[i] - disks_[i].prev_io_ms) / dt_ms);
    }
    cache_.disk_busy_x100 = x100_from_pct(busiest);
    cache_.disk_valid = true;
  }
  for (std::size_t i = 0; i < disk_count_; ++i) {
    if (seen[i]) disks_[i].prev_io_ms = io_ms[i];
  }
  prev_sect_r_ = sect_r;
  prev_sect_w_ = sect_w;
  prev_weighted_ms_ = weighted_ms;
  prev_disk_ts_ = ts_ns;
  disk_primed_ = true;
}

void LinuxProvider::poll_memory() noexcept {
  if (!meminfo_.is_open() || meminfo_.read() <= 0) return;
  std::uint64_t mem_total = 0, mem_avail = 0, swap_total = 0, swap_free = 0, commit_limit = 0, committed = 0;
  bool have_avail = false;
  for (const char* p = meminfo_.data(); *p != '\0'; p = next_line(p)) {
    const char* q = nullptr;
    std::uint64_t* target = nullptr;
    if (starts_with(p, "MemTotal:")) { q = p + 9; target = &mem_total; }
    else if (starts_with(p, "MemAvailable:")) { q = p + 13; target = &mem_avail; have_avail = true; }
    else if (starts_with(p, "SwapTotal:")) { q = p + 10; target = &swap_total; }
    else if (starts_with(p, "SwapFree:")) { q = p + 9; target = &swap_free; }
    else if (starts_with(p, "CommitLimit:")) { q = p + 12; target = &commit_limit; }
    else if (starts_with(p, "Committed_AS:")) { q = p + 13; target = &committed; }
    if (target != nullptr) (void)parse_u64(q, *target);  // values are in kB
  }
  if (!have_avail) return;  // pre-3.14 kernel: no reliable "used" figure
  cache_.ram_total_mb = saturate_u32(mem_total >> 10);
  cache_.ram_used_mb = saturate_u32((mem_total - std::min(mem_total, mem_avail)) >> 10);
  cache_.swap_total_mb = saturate_u32(swap_total >> 10);
  cache_.swap_used_mb = saturate_u32((swap_total - std::min(swap_total, swap_free)) >> 10);
  cache_.commit_limit_mb = saturate_u32(commit_limit >> 10);
  cache_.commit_used_mb = saturate_u32(committed >> 10);
}

void LinuxProvider::poll_vmstat(std::uint64_t ts_ns) noexcept {
  if (!vmstat_.is_open() || vmstat_.read() <= 0) return;
  std::uint64_t pgfault = 0;
  std::uint64_t pgmajfault = 0;
  bool have_fault = false;
  bool have_major = false;
  for (const char* p = vmstat_.data(); *p != '\0'; p = next_line(p)) {
    if (starts_with(p, "pgfault ")) {
      const char* q = p + 8;
      have_fault = parse_u64(q, pgfault);
    } else if (starts_with(p, "pgmajfault ")) {
      const char* q = p + 11;
      have_major = parse_u64(q, pgmajfault);
    }
    if (have_fault && have_major) break;
  }
  if (!have_fault || !have_major) return;
  if (vm_primed_ && ts_ns > prev_vm_ts_) {
    const double dt_s = steady_seconds(ts_ns - prev_vm_ts_);
    cache_.page_faults_ps = saturate_u32(static_cast<std::uint64_t>(static_cast<double>(pgfault - prev_pgfault_) / dt_s));
    cache_.hard_faults_ps = saturate_u32(static_cast<std::uint64_t>(static_cast<double>(pgmajfault - prev_pgmajfault_) / dt_s));
    cache_.faults_valid = true;
  }
  prev_pgfault_ = pgfault;
  prev_pgmajfault_ = pgmajfault;
  prev_vm_ts_ = ts_ns;
  vm_primed_ = true;
}

void LinuxProvider::poll_freq_and_temp() noexcept {
  if (!freq_files_.empty()) {
    std::uint64_t sum_khz = 0;
    std::uint64_t count = 0;
    for (ProcFile& file : freq_files_) {
      if (!file.is_open() || file.read() <= 0) continue;
      const char* p = file.data();
      std::uint64_t khz = 0;
      if (parse_u64(p, khz)) {
        sum_khz += khz;
        ++count;
      }
    }
    if (count > 0) {
      cache_.freq_mhz = saturate_u16(sum_khz / count / 1000);
      cache_.freq_valid = cache_.freq_mhz > 0;
    }
  }
  if (temp_.is_open() && temp_.read() > 0) {
    const long milli_c = std::strtol(temp_.data(), nullptr, 10);
    if (milli_c > -50'000 && milli_c < 200'000) {
      cache_.temp_x10 = static_cast<std::int16_t>(milli_c / 100);  // deg C * 10
      cache_.temp_valid = true;
    }
  }
}

void LinuxProvider::sample(TelemetryFrame& f, std::uint64_t tick, std::uint64_t /*dt_ns*/) noexcept {
  sample_cpu(f);
  if (tick % kMediumTickDivisor == 0) poll_disk(f.timestamp_ns);
  if (tick % kSlowTickDivisor == 0) {
    poll_memory();
    poll_vmstat(f.timestamp_ns);
    poll_freq_and_temp();
  }

  f.ram_used_mb = cache_.ram_used_mb;
  f.ram_total_mb = cache_.ram_total_mb;
  f.commit_used_mb = cache_.commit_used_mb;
  f.commit_limit_mb = cache_.commit_limit_mb;
  f.swap_used_mb = cache_.swap_used_mb;
  f.swap_total_mb = cache_.swap_total_mb;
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
  if (cache_.temp_valid) {
    f.cpu_temp_x10 = cache_.temp_x10;
    f.flags |= kFrameCpuTempValid;
  }
}

}  // namespace

std::unique_ptr<ITelemetryProvider> make_platform_provider() { return std::make_unique<LinuxProvider>(); }

double process_cpu_seconds() noexcept {
  timespec ts{};
  if (::clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts) != 0) return 0.0;
  return static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) * 1e-9;
}

}  // namespace chronotrace
