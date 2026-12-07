# ChronoTrace

A production-grade, **100 Hz system & GPU telemetry profiler** with a 60 fps canvas dashboard.
ChronoTrace samples CPU, memory, disk and GPU counters ten milliseconds apart, keeps the last
**five minutes (30,000 frames)** in a lock-free ring buffer, flags anomalies and micro-stutters in real
time, and lets you scrub back through history in the browser.

- **C++23**, CMake 3.25+, Windows (MSVC) and Linux (GCC / Clang)
- Target overhead: **< 1 % of one core**
- **TypeScript + Vite + HTML5 Canvas** dashboard (no charting libraries), embedded into the executable
- Catppuccin Mocha dark theme, set in JetBrains Mono Nerd Font
- NVML is loaded at run time (`dlopen` / `LoadLibrary`), so there is no hard CUDA/NVIDIA dependency
- One binary wire protocol for the live stream, backfill replies and `.ctrace` snapshot files

## Features

| Feature | What it does |
| --- | --- |
| Time-travel scrubber | Drag through the 5-minute ring buffer; the dashboard backfills history over the same socket as the live stream |
| Anomaly / micro-stutter engine | Deterministic state machine: core saturation, CPU and GPU throttling, hard page-fault bursts, VRAM spikes, sampler stalls |
| Wrapper mode | `chronotrace run -- <command>` profiles a command and produces a post-mortem report with a bottleneck verdict |
| `.ctrace` export / replay | Snapshot the ring buffer to a file; drag a `.ctrace` file onto the dashboard to replay it offline |

## Architecture

```mermaid
flowchart LR
  subgraph Host["Host machine"]
    direction TB
    PROV["Platform provider<br/>Windows: GetSystemTimes, NtQuerySystemInformation, PDH<br/>Linux: /proc, /sys"]
    NVML["NVML loader<br/>(dlopen / LoadLibrary)"]
  end

  subgraph Core["chronotrace process"]
    direction TB
    SAMP["Sampler<br/>100 Hz tick"]
    RING[("SPSC ring buffer<br/>30,000 frames · seqlock slots")]
    HUB["Hub thread<br/>polls the ring, batches per tick"]
    ANOM["Anomaly engine<br/>latches · cooldowns · baselines"]
    SRV["HTTP + WebSocket server<br/>serves the embedded dashboard"]
    RUN["Run mode<br/>child process + post-mortem report"]
    FILE["Trace files<br/>.ctrace · JSON · Markdown"]
  end

  WEB["Browser dashboard<br/>TypeScript · Canvas · 60 fps"]

  PROV --> SAMP
  NVML --> SAMP
  SAMP -- "push() wait-free" --> RING
  RING -- "Cursor poll / read_range" --> HUB
  HUB -- "frames in order" --> ANOM
  ANOM -- "AnomalyEvent" --> HUB
  HUB -- "binary protocol batches" --> SRV
  SRV <-- "WebSocket (binary)" --> WEB
  RUN --> SAMP
  RING --> FILE
  ANOM --> FILE
  FILE -- "drag & drop replay" --> WEB
```

Design notes:

- **The producer never blocks.** `SpscRing::push()` is wait-free; when the ring is full the oldest frame
  is overwritten. Every slot is guarded by a sequence lock whose stamp encodes the absolute sequence
  number, so a reader either gets a complete frame or learns that it was overwritten (`Overwritten`),
  and can never observe a torn value. Slot payloads are relaxed atomics, which keeps the seqlock free of
  data races under the C++ memory model (and clean under the sanitizers).
- **Slow counters are cached.** Cheap kernel counters are read every tick; expensive ones (PDH on Windows)
  are read at 10 Hz and cached between polls.
- **The anomaly engine only looks at frame timestamps**, never the wall clock, so it behaves identically
  live, on replayed traces and in unit tests.

## Anomaly detectors

| Kind | Fires when | Re-arm |
| --- | --- | --- |
| `cpu_core_saturation` | A core is ≥ 97 % for 50 frames (500 ms), or aggregate CPU is ≥ 95 % (`core_index = 255`) | Falls below 85 % for 20 frames |
| `cpu_thermal_throttle` | Effective frequency < 75 % of the session peak while ≥ 60 % loaded, or CPU temperature ≥ 95 °C | Condition clears for 50 frames |
| `gpu_thermal_throttle` | Hardware thermal / slowdown reasons (always **critical**), or the software thermal reason while the GPU is busy (≥ 20 % util) and hot (≥ 75 °C) and not reporting *idle* | Reasons clear for 5 frames |
| `gpu_power_throttle` | Hardware power brake (always **critical**), or the software power cap while the GPU is busy (≥ 20 % util) and drawing ≥ 25 W and not reporting *idle* | Reasons clear for 5 frames |
| `hard_fault_burst` | Hard faults/s ≥ max(500, 8 × adaptive baseline); critical at 4× the trigger | 1 s cooldown |
| `vram_spike` | VRAM grows by ≥ max(512 MB, 5 % of total) inside a 1 s window; critical when ≥ 95 % full | 2 s cooldown |
| `micro_stutter` | Sampler wake-up jitter or timestamp gap ≥ 5 ms (warning ≥ 10 ms, critical ≥ 50 ms) | 250 ms cooldown |

State-based detectors fire once on the rising edge, so a long throttling episode is a single marker, not
thousands. The software-throttle gates exist because an idle GPU parks its clocks and NVML reports power-cap
and thermal reasons for it; an idle card at 11 W / 53 °C is not an incident.

## Building

Requirements: a C++23 compiler (GCC 13+, Clang 17+, MSVC 19.37+), CMake 3.25+, and Node.js 18+ if you want
the dashboard rebuilt. Catch2 is fetched automatically for the tests.

```sh
cmake --preset default && cmake --build --preset default
```

or, without presets:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure
```

The executable lands in `build/bin/` (`build/bin/Release/` with multi-config generators such as Visual Studio).

| CMake option | Default | Meaning |
| --- | --- | --- |
| `CHRONOTRACE_BUILD_APP` | `ON` | Build the `chronotrace` executable |
| `CHRONOTRACE_BUILD_TESTS` | `ON` | Build the Catch2 unit tests (downloads Catch2) |
| `CHRONOTRACE_BUILD_WEB` | `ON` | Run `npm install && npm run build` in `web/` and embed `web/dist` |
| `CHRONOTRACE_ENABLE_ASAN_UBSAN` | `OFF` | AddressSanitizer + UBSan (GCC / Clang) |
| `CHRONOTRACE_WARNINGS_AS_ERRORS` | `OFF` | Treat compiler warnings as errors |

Pass `-DCHRONOTRACE_BUILD_WEB=OFF` to build without Node.js.

## Usage

```text
chronotrace serve              live telemetry + dashboard
chronotrace run -- <command>   profile a command, then write a post-mortem report
chronotrace info               host, provider and GPU/NVML diagnostics
```

Run `chronotrace --help` (or `chronotrace <command> --help`) for the exact options of your build.

### `serve`

Starts the 100 Hz sampler and the embedded web server, then prints the dashboard URL. Open it in a browser
to see live charts, the anomaly timeline and the time-travel scrubber. Use the dashboard's export button to
save the ring buffer as a `.ctrace` file, and drop any `.ctrace` file onto the page to replay it.

### `run -- <command>`

Wraps a command (everything after `--`), samples the machine for the lifetime of the process and produces a
post-mortem: a verdict (`cpu_bound`, `single_thread_bound`, `memory_pressure`, `disk_bound`, `gpu_bound`,
`vram_pressure`, `thermal_throttled`, `power_throttled` or `idle`) with a confidence percentage, averages and
peaks, the anomalies that fired during the run, and a one-line explanation. Reports are available as JSON and
Markdown, and the run can be saved as a `.ctrace` for replay.

```sh
chronotrace run -- cargo build --release
chronotrace run -- python train.py
```

### `info`

Prints the host name, CPU, OS, the telemetry provider in use, core count, and whether NVML was found
(plus driver version and device names).

### Environment variables

| Variable | Effect |
| --- | --- |
| `CHRONOTRACE_NVML_PATH` | Load NVML from this path before the default locations |
| `CHRONOTRACE_DISABLE_NVML` | Any value except `0` disables GPU telemetry entirely |

NVML lookup order: `CHRONOTRACE_NVML_PATH`, then `libnvidia-ml.so.1` / `libnvidia-ml.so` /
`/usr/lib/wsl/lib/libnvidia-ml.so.1` on Linux and WSL2, or `%SystemRoot%\System32\nvml.dll` and
`%ProgramFiles%\NVIDIA Corporation\NVSMI\nvml.dll` on Windows. Absolute paths are tried first on Windows so a
stray `nvml.dll` in the working directory cannot win.

Windows note: CPU package temperature has no user-mode API without a kernel driver, so it is reported as
unavailable and the CPU throttle detector relies on frequency collapse alone.

## Wire protocol (version 1)

Every message on the live WebSocket, in backfill replies and inside `.ctrace` files uses the same 16-byte
header followed by `payload_len` bytes. All integers are **little-endian** and every payload struct is
padding-free, so payloads are `memcpy`'d straight into structs (C++) and read with `DataView` (browser).
One WebSocket binary message carries one or more complete protocol messages back to back.

### Header

| Offset | Size | Field | Notes |
| ---: | ---: | --- | --- |
| 0 | 4 | `magic` | `"CTRC"` = `43 54 52 43` |
| 4 | 1 | `version` | `1` |
| 5 | 1 | `msg_type` | see below |
| 6 | 2 | `payload_len` | bytes after the header, max 65,535 |
| 8 | 8 | `timestamp_ns` | session-relative nanoseconds (0 if not applicable) |
| 16 | N | payload | one of the structs below |

### Message types

| Value | Name | Direction | Payload |
| ---: | --- | --- | --- |
| `0x01` | Hello | server → client | `HelloPayload` (248 B) |
| `0x02` | Frame | server → client | one `TelemetryFrame` (192 B) |
| `0x03` | FrameBatch | server → client | `BatchHeader` (16 B) + N × 192 B frames, N ≤ 256 |
| `0x04` | Anomaly | server → client | one `AnomalyEvent` (48 B) |
| `0x05` | AnomalyBatch | server → client | `AnomalyBatchHeader` (8 B) + N × 48 B events, N ≤ 1024 |
| `0x10` | BackfillRequest | client → server | `BackfillRequestPayload` (16 B) |
| `0x11` | BackfillEnd | server → client | `BackfillEndPayload` (16 B) |
| `0x20` | RunStatus | server → client | `RunStatusPayload` (160 B) |
| `0x21` | RunSummary | server → client | `RunSummaryPayload` (464 B) |
| `0x40` | Ping | either | empty |
| `0x41` | Pong | either | empty |
| `0x7F` | Error | server → client | `ErrorPayload` (128 B) |

### `HelloPayload` (248 bytes)

| Offset | Size | Field |
| ---: | ---: | --- |
| 0 | 2 | `sample_rate_hz` |
| 2 | 2 | `core_count` |
| 4 | 2 | `flags` (bit 0 GPU present, bit 1 replay, bit 2 wrapper mode) |
| 6 | 2 | `reserved` |
| 8 | 4 | `ring_capacity` |
| 12 | 4 | `frame_size` (`sizeof(TelemetryFrame)`; decoders must check it) |
| 16 | 8 | `head_sequence` (sequence the next live frame will carry) |
| 24 | 8 | `oldest_sequence` (oldest sequence available for backfill) |
| 32 | 8 | `session_start_unix_ns` |
| 40 | 48 | `hostname` (NUL-padded) |
| 88 | 64 | `cpu_name` |
| 152 | 64 | `gpu_name` |
| 216 | 32 | `os_name` |

### `AnomalyEvent` (48 bytes)

| Offset | Size | Field |
| ---: | ---: | --- |
| 0 | 8 | `timestamp_ns` |
| 8 | 8 | `sequence` (frame sequence at which the event fired) |
| 16 | 8 | `event_id` (unique, monotonic per session) |
| 24 | 4 | `duration_ms` (how long the condition had persisted) |
| 28 | 2 | `kind` (1 core saturation, 2 CPU throttle, 3 GPU thermal, 4 GPU power, 5 hard-fault burst, 6 VRAM spike, 7 micro-stutter) |
| 30 | 1 | `severity` (0 info, 1 warning, 2 critical) |
| 31 | 1 | `core_index` (255 = not applicable) |
| 32 | 4 | `value` (float) |
| 36 | 4 | `threshold` (float) |
| 40 | 4 | `baseline` (float) |
| 44 | 4 | `reserved` |

`value` / `threshold` / `baseline` by kind:

| Kind | `value` | `threshold` | `baseline` |
| --- | --- | --- | --- |
| `cpu_core_saturation` | load % | trigger % | aggregate CPU % |
| `cpu_thermal_throttle` | MHz (°C if temperature-triggered) | limit | peak MHz |
| `gpu_thermal_throttle` | °C | active reason bitmask | SM clock MHz |
| `gpu_power_throttle` | watts | active reason bitmask | SM clock MHz |
| `hard_fault_burst` | faults/s | trigger faults/s | EMA baseline |
| `vram_spike` | MB gained in window | trigger MB | MB at window start |
| `micro_stutter` | stall ms | trigger ms | nominal period ms |

### Other payloads

| Struct | Size | Layout |
| --- | ---: | --- |
| `BatchHeader` | 16 | `u32 request_id` (0 = live), `u32 frame_count`, `u64 first_sequence` |
| `AnomalyBatchHeader` | 8 | `u32 request_id`, `u32 count` |
| `BackfillRequestPayload` | 16 | `u64 first_sequence` (`0xFFFF…FFFF` = from oldest), `u32 max_frames` (0 = everything), `u32 request_id` |
| `BackfillEndPayload` | 16 | `u32 request_id`, `u32 frame_count`, `u64 next_sequence` |
| `RunStatusPayload` | 160 | `u32 pid`, `i32 exit_code`, `u8 state`, 7 pad bytes, `u64 start_ns`, `u64 end_ns`, `char command[128]` |
| `RunSummaryPayload` | 464 | run totals, bottleneck verdict, per-kind anomaly counts, CPU / RAM / disk / GPU averages and peaks, `char command[128]`, `char explanation[192]` |
| `ErrorPayload` | 128 | `u32 code`, `char message[124]` |

The 192-byte `TelemetryFrame` layout is defined in `include/chronotrace/frame.hpp`.

### `.ctrace` files

A `.ctrace` file is simply a concatenation of ordinary protocol messages: a `Hello` (with the replay flag
set), `AnomalyBatch` messages, `FrameBatch` messages and optionally a `RunSummary`. The browser reads a trace
with exactly the same decoder it uses for the live stream.

## Tests

```sh
ctest --test-dir build -C Release --output-on-failure
```

The Catch2 suite lives in `tests/`:

| Suite | Covers |
| --- | --- |
| `test_spsc_ring` | Ordering, wrap-around, `Overwritten` reporting, lapped consumers, and a multi-threaded stress test that checks no reader ever sees a torn element |
| `test_protocol` | Header byte layout, round-trips of every payload, 16-bit length limit, batch limits, malformed input |
| `test_anomaly` | Latches and hysteresis, cooldowns, adaptive baselines, every detector including the idle-GPU false-positive gates |
| `test_trace_file` | `.ctrace` round-trips, chunking, truncation / corruption detection, file helpers, JSON escaping, reports |

Continuous integration (`.github/workflows/ci.yml`) builds and runs `ctest` on `ubuntu-latest` with
`-DCHRONOTRACE_ENABLE_ASAN_UBSAN=ON`, and on `windows-latest` with MSVC and the Vite dashboard build.

## Repository layout

```text
include/chronotrace/   public headers (protocol, ring buffer, anomaly engine, trace files, ...)
src/                   protocol, anomaly, NVML loader, providers, sampler, hub, server, run mode, main
web/                   TypeScript + Vite dashboard (builds to web/dist, embedded at build time)
cmake/EmbedAssets.cmake  turns web/dist into a generated C++ source
tests/                 Catch2 unit tests
.github/workflows/     CI
```
