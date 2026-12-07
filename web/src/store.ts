// Columnar ring storage for decoded telemetry. Frames are addressed by their
// (absolute) sequence number; slot = sequence % capacity. A list of contiguous
// ranges tracks which sequences are present, so holes (backfill still in flight,
// dropped frames) are explicit and time lookups stay exact.

import {
  CORE_UTIL_OFFSET,
  FRAME_SIZE,
  FrameFlag,
  MAX_CORES,
  TEMP_UNAVAILABLE,
  readU64,
  type AnomalyEvent,
} from './proto';

export const Ch = {
  CpuTotal: 0, CpuUser: 1, CpuKernel: 2, CpuFreq: 3, CpuTemp: 4,
  RamUsed: 5, RamTotal: 6, CommitUsed: 7, CommitLimit: 8, HardFaults: 9, PageFaults: 10,
  DiskRead: 11, DiskWrite: 12, DiskQueue: 13, DiskBusy: 14,
  VramUsed: 15, VramTotal: 16, GpuPower: 17, PcieTx: 18, PcieRx: 19,
  GpuCoreClk: 20, GpuMemClk: 21, GpuSmClk: 22, GpuThrottle: 23, GpuTemp: 24,
  GpuUtil: 25, GpuMemUtil: 26, GpuFan: 27, GpuPState: 28,
  SwapUsed: 29, SwapTotal: 30, Jitter: 31, Cost: 32, CtxSwitches: 33,
} as const;
export const CHANNEL_COUNT = 34;

const T_U8 = 0;
const T_U16 = 1;
const T_I16 = 2;
const T_U32 = 3;

interface Def { off: number; type: number; scale: number; gate: number; bad: number }
const DEFS: Def[] = [];
function def(id: number, off: number, type: number, scale = 1, gate = 0, bad = Number.NaN): void {
  DEFS[id] = { off, type, scale, gate, bad };
}

const GPU: number = FrameFlag.GpuPresent;
def(Ch.CpuTotal, 32, T_U16, 0.01);
def(Ch.CpuUser, 34, T_U16, 0.01);
def(Ch.CpuKernel, 36, T_U16, 0.01);
def(Ch.CpuFreq, 38, T_U16, 1, FrameFlag.CpuFreqValid);
def(Ch.CpuTemp, 40, T_I16, 0.1, FrameFlag.CpuTempValid, TEMP_UNAVAILABLE);
def(Ch.RamUsed, 44, T_U32);
def(Ch.RamTotal, 48, T_U32);
def(Ch.CommitUsed, 52, T_U32);
def(Ch.CommitLimit, 56, T_U32);
def(Ch.HardFaults, 60, T_U32, 1, FrameFlag.FaultsValid);
def(Ch.PageFaults, 64, T_U32, 1, FrameFlag.FaultsValid);
def(Ch.DiskRead, 68, T_U32, 1 / 1024, FrameFlag.DiskValid); // KB/s -> MB/s
def(Ch.DiskWrite, 72, T_U32, 1 / 1024, FrameFlag.DiskValid);
def(Ch.DiskQueue, 76, T_U16, 0.01, FrameFlag.DiskValid);
def(Ch.DiskBusy, 78, T_U16, 0.01, FrameFlag.DiskValid);
def(Ch.VramUsed, 80, T_U32, 1, GPU);
def(Ch.VramTotal, 84, T_U32, 1, GPU);
def(Ch.GpuPower, 88, T_U32, 0.001, GPU | FrameFlag.GpuPowerValid); // mW -> W
def(Ch.PcieTx, 92, T_U32, 1 / 1024, GPU | FrameFlag.GpuPcieValid);
def(Ch.PcieRx, 96, T_U32, 1 / 1024, GPU | FrameFlag.GpuPcieValid);
def(Ch.GpuCoreClk, 100, T_U16, 1, GPU);
def(Ch.GpuMemClk, 102, T_U16, 1, GPU);
def(Ch.GpuSmClk, 104, T_U16, 1, GPU);
def(Ch.GpuThrottle, 106, T_U16, 1, GPU);
def(Ch.GpuTemp, 108, T_I16, 1, GPU, TEMP_UNAVAILABLE);
def(Ch.GpuUtil, 110, T_U8, 1, GPU);
def(Ch.GpuMemUtil, 111, T_U8, 1, GPU);
def(Ch.GpuFan, 112, T_U8, 1, GPU | FrameFlag.GpuFanValid);
def(Ch.GpuPState, 113, T_U8, 1, GPU);
def(Ch.SwapUsed, 116, T_U32);
def(Ch.SwapTotal, 120, T_U32);
def(Ch.Jitter, 20, T_U32, 0.001); // ns -> us
def(Ch.Cost, 24, T_U32, 0.001);
def(Ch.CtxSwitches, 28, T_U32, 1, FrameFlag.CtxSwitchValid);

export interface Range { a: number; b: number }

export class FrameStore {
  readonly cap: number;
  readonly coreStride: number;
  readonly seqAt: Float64Array;
  readonly time: Float64Array; // seconds since session start
  readonly flags: Uint32Array;
  readonly cols: Float32Array[] = [];
  readonly cores: Uint8Array;
  readonly raw: Uint8Array;
  ranges: Range[] = [];
  hi = -1;
  version = 0; // bumped on every stored frame
  fillVersion = 0; // bumped only when a frame lands at or below the previous head (backfill / gap fill)

  constructor(cap: number, coreStride: number) {
    this.cap = Math.max(1, Math.floor(cap));
    this.coreStride = Math.min(MAX_CORES, Math.max(1, coreStride));
    this.seqAt = new Float64Array(this.cap).fill(-1);
    this.time = new Float64Array(this.cap);
    this.flags = new Uint32Array(this.cap);
    for (let i = 0; i < CHANNEL_COUNT; i++) this.cols.push(new Float32Array(this.cap));
    this.cores = new Uint8Array(this.cap * this.coreStride);
    this.raw = new Uint8Array(this.cap * FRAME_SIZE);
  }

  get lo(): number {
    return this.ranges.length ? this.ranges[0].a : -1;
  }

  get count(): number {
    let n = 0;
    for (const r of this.ranges) n += r.b - r.a + 1;
    return n;
  }

  has(seq: number): boolean {
    return this.ranges.length > 0 && seq >= this.ranges[0].a && seq <= this.hi && this.seqAt[seq % this.cap] === seq;
  }

  firstTime(): number {
    return this.ranges.length ? this.time[this.ranges[0].a % this.cap] : 0;
  }

  latestTime(): number {
    return this.hi >= 0 ? this.time[this.hi % this.cap] : 0;
  }

  /** Decodes one 192-byte frame at `off` and stores it. Returns false if it is older than the window. */
  put(v: DataView, off: number): boolean {
    const seq = readU64(v, off + 8);
    if (this.hi >= 0 && seq < this.hi - this.cap + 1) return false;
    const advancing = seq > this.hi;
    if (advancing) {
      this.hi = seq;
      const lb = seq - this.cap + 1;
      if (this.ranges.length && this.ranges[0].a < lb) this.trim(lb);
    }
    const slot = seq % this.cap;
    const flags = v.getUint32(off + 16, true);
    this.seqAt[slot] = seq;
    this.time[slot] = readU64(v, off) / 1e9;
    this.flags[slot] = flags;
    for (let i = 0; i < CHANNEL_COUNT; i++) {
      const d = DEFS[i];
      if ((flags & d.gate) !== d.gate) {
        this.cols[i][slot] = Number.NaN;
        continue;
      }
      let x: number;
      switch (d.type) {
        case T_U8: x = v.getUint8(off + d.off); break;
        case T_U16: x = v.getUint16(off + d.off, true); break;
        case T_I16: x = v.getInt16(off + d.off, true); break;
        default: x = v.getUint32(off + d.off, true); break;
      }
      this.cols[i][slot] = x === d.bad ? Number.NaN : x * d.scale;
    }
    const cb = slot * this.coreStride;
    for (let k = 0; k < this.coreStride; k++) this.cores[cb + k] = v.getUint8(off + CORE_UTIL_OFFSET + k);
    this.raw.set(new Uint8Array(v.buffer, v.byteOffset + off, FRAME_SIZE), slot * FRAME_SIZE);
    this.addSeq(seq);
    this.version++;
    if (!advancing) this.fillVersion++;
    return true;
  }

  private trim(lb: number): void {
    const r = this.ranges;
    let i = 0;
    while (i < r.length && r[i].b < lb) i++;
    if (i > 0) r.splice(0, i);
    if (r.length && r[0].a < lb) r[0].a = lb;
  }

  private addSeq(s: number): void {
    const r = this.ranges;
    const last = r[r.length - 1];
    if (last && s === last.b + 1) { last.b = s; return; }
    if (last && s >= last.a && s <= last.b) return;
    // first range whose end reaches s - 1
    let a = 0;
    let b = r.length;
    while (a < b) {
      const m = (a + b) >> 1;
      if (r[m].b >= s - 1) b = m; else a = m + 1;
    }
    if (a === r.length) { r.push({ a: s, b: s }); return; }
    const cur = r[a];
    if (s >= cur.a && s <= cur.b) return;
    if (s === cur.b + 1) {
      cur.b = s;
      const next = r[a + 1];
      if (next && next.a <= cur.b + 1) { cur.b = Math.max(cur.b, next.b); r.splice(a + 1, 1); }
      return;
    }
    if (s === cur.a - 1) { cur.a = s; return; }
    r.splice(a, 0, { a: s, b: s });
  }

  /** First present sequence with time >= t, or hi + 1 when every stored sample is earlier. */
  seqForTime(t: number): number {
    if (!this.ranges.length) return 0;
    const cap = this.cap;
    for (const r of this.ranges) {
      if (this.time[r.b % cap] >= t) {
        let a = r.a;
        let b = r.b;
        while (a < b) {
          const m = Math.floor((a + b) / 2);
          if (this.time[m % cap] >= t) b = m; else a = m + 1;
        }
        return a;
      }
    }
    return this.hi + 1;
  }

  /** Sequence of the stored sample closest in time to t, or -1. */
  nearestSeq(t: number): number {
    if (!this.ranges.length) return -1;
    const s = this.seqForTime(t);
    const c1 = s <= this.hi && this.has(s) ? s : -1;
    const c0 = this.has(s - 1) ? s - 1 : -1;
    if (c1 < 0) return c0;
    if (c0 < 0) return c1;
    return Math.abs(this.time[c1 % this.cap] - t) < Math.abs(this.time[c0 % this.cap] - t) ? c1 : c0;
  }

  /** Sequence runs inside [a, b] that are not stored (clamped to what the window can hold). */
  missingRuns(a: number, b: number): Range[] {
    const out: Range[] = [];
    if (this.hi >= 0) a = Math.max(a, this.hi - this.cap + 1);
    a = Math.max(a, 0);
    if (b < a) return out;
    let cur = a;
    for (const r of this.ranges) {
      if (r.b < cur) continue;
      if (r.a > b) break;
      if (r.a > cur) out.push({ a: cur, b: r.a - 1 });
      cur = Math.max(cur, r.b + 1);
      if (cur > b) break;
    }
    if (cur <= b) out.push({ a: cur, b });
    return out;
  }
}

// ---- anomaly storage --------------------------------------------------------------------

const MAX_ANOMALIES = 20000;

export class AnomalyStore {
  events: AnomalyEvent[] = [];
  private ids = new Set<number>();
  version = 0;

  add(ev: AnomalyEvent): boolean {
    if (this.ids.has(ev.eventId)) return false;
    this.ids.add(ev.eventId);
    const e = this.events;
    let i = e.length;
    while (i > 0 && (e[i - 1].t > ev.t || (e[i - 1].t === ev.t && e[i - 1].eventId > ev.eventId))) i--;
    e.splice(i, 0, ev);
    if (e.length > MAX_ANOMALIES) {
      const dropped = e.splice(0, e.length - MAX_ANOMALIES);
      for (const d of dropped) this.ids.delete(d.eventId);
    }
    this.version++;
    return true;
  }

  clear(): void {
    this.events = [];
    this.ids.clear();
    this.version++;
  }

  /** Index of the first event with t >= time. */
  lowerBound(time: number): number {
    const e = this.events;
    let a = 0;
    let b = e.length;
    while (a < b) {
      const m = (a + b) >> 1;
      if (e[m].t >= time) b = m; else a = m + 1;
    }
    return a;
  }

  byId(id: number): AnomalyEvent | undefined {
    if (!this.ids.has(id)) return undefined;
    return this.events.find((x) => x.eventId === id);
  }
}
