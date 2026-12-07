// ChronoTrace binary protocol v1 - a byte-exact TypeScript mirror of
// include/chronotrace/frame.hpp and include/chronotrace/protocol.hpp.
// Everything is little-endian. Offsets in the readers are offsets into the
// packed C++ structs (each one is covered by a static_assert on the C++ side).

export const PROTO_VERSION = 1;
export const HEADER_SIZE = 16;
export const MAX_PAYLOAD = 0xffff;
export const FRAME_SIZE = 192;
export const MAX_FRAMES_PER_BATCH = 256;
export const MAX_ANOMALIES_PER_BATCH = 1024;
export const MAX_CORES = 64;
export const NO_CORE = 0xff;
export const TEMP_UNAVAILABLE = -32768;
export const CORE_UTIL_OFFSET = 128;
export const BATCH_HEADER_SIZE = 16;
export const ANOMALY_BATCH_HEADER_SIZE = 8;
export const ANOMALY_SIZE = 48;
export const HELLO_SIZE = 248;
export const BACKFILL_REQUEST_SIZE = 16;
export const BACKFILL_END_SIZE = 16;
export const RUN_STATUS_SIZE = 160;
export const RUN_SUMMARY_SIZE = 464;
export const ERROR_SIZE = 128;

const MAGIC = [0x43, 0x54, 0x52, 0x43]; // "CTRC"
const TWO32 = 4294967296;

export const MsgType = {
  Hello: 0x01,
  Frame: 0x02,
  FrameBatch: 0x03,
  Anomaly: 0x04,
  AnomalyBatch: 0x05,
  BackfillRequest: 0x10,
  BackfillEnd: 0x11,
  RunStatus: 0x20,
  RunSummary: 0x21,
  Ping: 0x40,
  Pong: 0x41,
  Error: 0x7f,
} as const;

export const FrameFlag = {
  GpuPresent: 1 << 0,
  CpuTempValid: 1 << 1,
  CpuFreqValid: 1 << 2,
  Late: 1 << 3,
  MissedTicks: 1 << 4,
  DiskValid: 1 << 5,
  FaultsValid: 1 << 6,
  CtxSwitchValid: 1 << 7,
  GpuPcieValid: 1 << 8,
  GpuPowerValid: 1 << 9,
  GpuFanValid: 1 << 10,
} as const;

// Mirrors the low 16 bits of NVML's clocks-throttle-reason bitmask.
export const Throttle = {
  Idle: 0x0001,
  AppClocks: 0x0002,
  SwPowerCap: 0x0004,
  HwSlowdown: 0x0008,
  SyncBoost: 0x0010,
  SwThermal: 0x0020,
  HwThermal: 0x0040,
  HwPowerBrake: 0x0080,
  DisplayClock: 0x0100,
} as const;

export const HelloFlag = { GpuPresent: 1 << 0, Replay: 1 << 1, WrapperMode: 1 << 2 } as const;

export const AnomalyKind = {
  CpuCoreSaturation: 1,
  CpuThermalThrottle: 2,
  GpuThermalThrottle: 3,
  GpuPowerThrottle: 4,
  HardFaultBurst: 5,
  VramSpike: 6,
  MicroStutter: 7,
} as const;

export const Severity = { Info: 0, Warning: 1, Critical: 2 } as const;
export const RunState = { Idle: 0, Running: 1, Exited: 2, LaunchFailed: 3, Killed: 4 } as const;

export const BOTTLENECK_LABEL: string[] = [
  'No bottleneck detected',
  'CPU bound',
  'Single-thread bound',
  'Memory pressure',
  'Disk bound',
  'GPU bound',
  'VRAM pressure',
  'Thermally throttled',
  'Power throttled',
  'Mostly idle',
];

export const RUN_STATE_LABEL: string[] = ['Idle', 'Running', 'Exited', 'Failed to launch', 'Killed'];

// ---- primitive access -------------------------------------------------------------

export function readU64(v: DataView, o: number): number {
  return v.getUint32(o, true) + v.getUint32(o + 4, true) * TWO32;
}

export function writeU64(v: DataView, o: number, n: number): void {
  v.setUint32(o, n >>> 0, true);
  v.setUint32(o + 4, Math.floor(n / TWO32) >>> 0, true);
}

const utf8 = new TextDecoder('utf-8');

export function readText(v: DataView, off: number, max: number): string {
  const bytes = new Uint8Array(v.buffer, v.byteOffset + off, max);
  let n = 0;
  while (n < max && bytes[n] !== 0) n++;
  return utf8.decode(bytes.subarray(0, n));
}

function copyBytes(v: DataView, off: number, len: number): Uint8Array {
  return new Uint8Array(v.buffer.slice(v.byteOffset + off, v.byteOffset + off + len));
}

// ---- message framing ---------------------------------------------------------------

export const DecodeStatus = { Ok: 0, NeedMore: 1, BadMagic: 2, BadVersion: 3 } as const;

export interface Decoded {
  type: number;
  ts: number; // header timestamp_ns
  off: number; // payload offset inside the DataView
  len: number; // payload length
  end: number; // offset of the next message
}

export const newDecoded = (): Decoded => ({ type: 0, ts: 0, off: 0, len: 0, end: 0 });

// Decodes the header of the message starting at `pos`. Mirrors proto::decode_message().
export function decodeMessage(v: DataView, pos: number, end: number, out: Decoded): number {
  if (end - pos < HEADER_SIZE) return DecodeStatus.NeedMore;
  for (let i = 0; i < 4; i++) if (v.getUint8(pos + i) !== MAGIC[i]) return DecodeStatus.BadMagic;
  if (v.getUint8(pos + 4) !== PROTO_VERSION) return DecodeStatus.BadVersion;
  const len = v.getUint16(pos + 6, true);
  if (end - pos < HEADER_SIZE + len) return DecodeStatus.NeedMore;
  out.type = v.getUint8(pos + 5);
  out.ts = readU64(v, pos + 8);
  out.off = pos + HEADER_SIZE;
  out.len = len;
  out.end = pos + HEADER_SIZE + len;
  return DecodeStatus.Ok;
}

// ---- payload structs -----------------------------------------------------------------

export interface Hello {
  sampleRateHz: number;
  coreCount: number;
  flags: number;
  ringCapacity: number;
  frameSize: number;
  headSequence: number;
  oldestSequence: number;
  sessionStartUnixNs: number;
  hostname: string;
  cpuName: string;
  gpuName: string;
  osName: string;
  raw: Uint8Array; // the original 248 payload bytes (used when re-saving traces)
}

export function readHello(v: DataView, off: number, len: number): Hello | null {
  if (len !== HELLO_SIZE) return null;
  return {
    sampleRateHz: v.getUint16(off, true),
    coreCount: v.getUint16(off + 2, true),
    flags: v.getUint16(off + 4, true),
    ringCapacity: v.getUint32(off + 8, true),
    frameSize: v.getUint32(off + 12, true),
    headSequence: readU64(v, off + 16),
    oldestSequence: readU64(v, off + 24),
    sessionStartUnixNs: readU64(v, off + 32),
    hostname: readText(v, off + 40, 48),
    cpuName: readText(v, off + 88, 64),
    gpuName: readText(v, off + 152, 64),
    osName: readText(v, off + 216, 32),
    raw: copyBytes(v, off, len),
  };
}

export interface AnomalyEvent {
  timestampNs: number;
  t: number; // seconds since session start
  sequence: number;
  eventId: number;
  durationMs: number;
  kind: number;
  severity: number;
  coreIndex: number;
  value: number;
  threshold: number;
  baseline: number;
}

export function readAnomaly(v: DataView, o: number): AnomalyEvent {
  const timestampNs = readU64(v, o);
  return {
    timestampNs,
    t: timestampNs / 1e9,
    sequence: readU64(v, o + 8),
    eventId: readU64(v, o + 16),
    durationMs: v.getUint32(o + 24, true),
    kind: v.getUint16(o + 28, true),
    severity: v.getUint8(o + 30),
    coreIndex: v.getUint8(o + 31),
    value: v.getFloat32(o + 32, true),
    threshold: v.getFloat32(o + 36, true),
    baseline: v.getFloat32(o + 40, true),
  };
}

export interface RunStatus {
  pid: number;
  exitCode: number;
  state: number;
  startNs: number;
  endNs: number;
  command: string;
}

export function readRunStatus(v: DataView, o: number, len: number): RunStatus | null {
  if (len !== RUN_STATUS_SIZE) return null;
  return {
    pid: v.getUint32(o, true),
    exitCode: v.getInt32(o + 4, true),
    state: v.getUint8(o + 8),
    startNs: readU64(v, o + 16),
    endNs: readU64(v, o + 24),
    command: readText(v, o + 32, 128),
  };
}

export interface RunSummary {
  startNs: number;
  endNs: number;
  firstSequence: number;
  lastSequence: number;
  frameCount: number;
  exitCode: number;
  pid: number;
  bottleneck: number;
  confidencePct: number;
  anomalyTotal: number;
  anomalyByKind: number[];
  cpuAvgPct: number;
  cpuPeakPct: number;
  hottestCoreAvgPct: number;
  hottestCore: number;
  ramAvgMb: number;
  ramPeakMb: number;
  diskReadPeakMbps: number;
  diskWritePeakMbps: number;
  gpuUtilAvgPct: number;
  gpuUtilPeakPct: number;
  vramPeakMb: number;
  gpuPowerAvgW: number;
  gpuPowerPeakW: number;
  gpuTempPeakC: number;
  gpuEnergyJoules: number;
  hardFaultsTotal: number;
  command: string;
  explanation: string;
  raw: Uint8Array;
}

export function readRunSummary(v: DataView, o: number, len: number): RunSummary | null {
  if (len !== RUN_SUMMARY_SIZE) return null;
  const byKind: number[] = [];
  for (let i = 0; i < 16; i++) byKind.push(v.getUint16(o + 48 + i * 2, true));
  return {
    startNs: readU64(v, o),
    endNs: readU64(v, o + 8),
    firstSequence: readU64(v, o + 16),
    lastSequence: readU64(v, o + 24),
    frameCount: v.getUint32(o + 32, true),
    exitCode: v.getInt32(o + 36, true),
    pid: v.getUint32(o + 40, true),
    bottleneck: v.getUint8(o + 44),
    confidencePct: v.getUint8(o + 45),
    anomalyTotal: v.getUint16(o + 46, true),
    anomalyByKind: byKind,
    cpuAvgPct: v.getFloat32(o + 80, true),
    cpuPeakPct: v.getFloat32(o + 84, true),
    hottestCoreAvgPct: v.getFloat32(o + 88, true),
    hottestCore: v.getUint16(o + 92, true),
    ramAvgMb: v.getFloat32(o + 96, true),
    ramPeakMb: v.getFloat32(o + 100, true),
    diskReadPeakMbps: v.getFloat32(o + 104, true),
    diskWritePeakMbps: v.getFloat32(o + 108, true),
    gpuUtilAvgPct: v.getFloat32(o + 112, true),
    gpuUtilPeakPct: v.getFloat32(o + 116, true),
    vramPeakMb: v.getFloat32(o + 120, true),
    gpuPowerAvgW: v.getFloat32(o + 124, true),
    gpuPowerPeakW: v.getFloat32(o + 128, true),
    gpuTempPeakC: v.getFloat32(o + 132, true),
    gpuEnergyJoules: v.getFloat32(o + 136, true),
    hardFaultsTotal: v.getUint32(o + 140, true),
    command: readText(v, o + 144, 128),
    explanation: readText(v, o + 272, 192),
    raw: copyBytes(v, o, len),
  };
}

// ---- encoding ----------------------------------------------------------------------------

export function encodeMessage(type: number, tsNs: number, payload: Uint8Array | null): Uint8Array {
  const len = payload ? payload.byteLength : 0;
  if (len > MAX_PAYLOAD) throw new RangeError('payload exceeds the 16-bit length field');
  const out = new Uint8Array(HEADER_SIZE + len);
  const v = new DataView(out.buffer);
  for (let i = 0; i < 4; i++) out[i] = MAGIC[i];
  v.setUint8(4, PROTO_VERSION);
  v.setUint8(5, type);
  v.setUint16(6, len, true);
  writeU64(v, 8, tsNs);
  if (payload) out.set(payload, HEADER_SIZE);
  return out;
}

// first === null requests "from the oldest frame" (kBackfillFromOldest == ~0).
export function encodeBackfillRequest(first: number | null, maxFrames: number, requestId: number): Uint8Array {
  const p = new Uint8Array(BACKFILL_REQUEST_SIZE);
  const v = new DataView(p.buffer);
  if (first === null) {
    v.setUint32(0, 0xffffffff, true);
    v.setUint32(4, 0xffffffff, true);
  } else {
    writeU64(v, 0, first);
  }
  v.setUint32(8, maxFrames >>> 0, true);
  v.setUint32(12, requestId >>> 0, true);
  return encodeMessage(MsgType.BackfillRequest, 0, p);
}

export function encodeAnomalyBatch(requestId: number, events: AnomalyEvent[], tsNs: number): Uint8Array {
  const p = new Uint8Array(ANOMALY_BATCH_HEADER_SIZE + events.length * ANOMALY_SIZE);
  const v = new DataView(p.buffer);
  v.setUint32(0, requestId >>> 0, true);
  v.setUint32(4, events.length, true);
  events.forEach((e, i) => {
    const o = ANOMALY_BATCH_HEADER_SIZE + i * ANOMALY_SIZE;
    writeU64(v, o, e.timestampNs);
    writeU64(v, o + 8, e.sequence);
    writeU64(v, o + 16, e.eventId);
    v.setUint32(o + 24, e.durationMs >>> 0, true);
    v.setUint16(o + 28, e.kind, true);
    v.setUint8(o + 30, e.severity);
    v.setUint8(o + 31, e.coreIndex);
    v.setFloat32(o + 32, e.value, true);
    v.setFloat32(o + 36, e.threshold, true);
    v.setFloat32(o + 40, e.baseline, true);
    v.setUint32(o + 44, 0, true);
  });
  return encodeMessage(MsgType.AnomalyBatch, tsNs, p);
}
