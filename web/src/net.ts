// Live WebSocket client: handshake (Hello), backfill requests, gap filling and
// ping/pong. One WebSocket binary message may carry several protocol messages
// back to back; they are decoded in a loop exactly like the C++ receivers do.

import {
  ANOMALY_BATCH_HEADER_SIZE,
  ANOMALY_SIZE,
  BATCH_HEADER_SIZE,
  DecodeStatus,
  ERROR_SIZE,
  FRAME_SIZE,
  MsgType,
  decodeMessage,
  encodeBackfillRequest,
  encodeMessage,
  newDecoded,
  readAnomaly,
  readHello,
  readRunStatus,
  readRunSummary,
  readText,
  readU64,
  type AnomalyEvent,
  type Decoded,
  type Hello,
} from './proto';
import type { Model } from './model';
import type { Range } from './store';

interface Pending { id: number; first: number; last: number; received: number; expected: number; sentAt: number }
interface Hole { a: number; b: number; until: number }

const INITIAL_RECENT_FRAMES = 3000; // fetched first so the dashboard paints immediately

function buildCandidates(): string[] {
  const q = new URLSearchParams(location.search);
  const explicit = q.get('ws');
  if (explicit) return [explicit];
  const scheme = location.protocol === 'https:' ? 'wss' : 'ws';
  const host = q.get('host') || location.host;
  const path = q.get('path');
  if (path) return [`${scheme}://${host}${path.startsWith('/') ? path : `/${path}`}`];
  return [`${scheme}://${host}/ws`, `${scheme}://${host}/`];
}

export class LiveClient {
  private ws: WebSocket | null = null;
  private candidates: string[] = [];
  private candIdx = 0;
  private retry = 0;
  private timer: number | undefined;
  private pingTimer: number | undefined;
  private stopped = true;
  private nextReq = 1;
  private pending = new Map<number, Pending>();
  private holes: Hole[] = [];
  private pingSentAt = 0;
  rttMs: number | null = null;
  url = '';

  constructor(private readonly model: Model) {}

  start(): void {
    this.stop();
    this.stopped = false;
    this.candidates = buildCandidates();
    this.candIdx = 0;
    this.retry = 0;
    this.model.setConn('connecting');
    this.open();
  }

  stop(): void {
    this.stopped = true;
    window.clearTimeout(this.timer);
    this.stopPing();
    const ws = this.ws;
    this.ws = null;
    if (ws) {
      ws.onclose = null;
      ws.onmessage = null;
      ws.close();
    }
    this.pending.clear();
    this.holes = [];
  }

  get connected(): boolean {
    return !!this.ws && this.ws.readyState === WebSocket.OPEN;
  }

  // ---- connection -----------------------------------------------------------------
  private open(): void {
    if (this.stopped) return;
    this.url = this.candidates[this.candIdx % this.candidates.length];
    let ws: WebSocket;
    try {
      ws = new WebSocket(this.url);
    } catch {
      this.scheduleReconnect();
      return;
    }
    ws.binaryType = 'arraybuffer';
    this.ws = ws;
    let opened = false;
    ws.onopen = () => {
      opened = true;
      this.retry = 0;
      this.model.setConn('open', this.url);
      this.startPing();
    };
    ws.onmessage = (ev) => {
      if (ev.data instanceof ArrayBuffer) this.onBinary(ev.data);
    };
    ws.onerror = () => {
      /* onclose follows */
    };
    ws.onclose = () => {
      if (this.ws !== ws) return;
      this.ws = null;
      this.stopPing();
      this.pending.clear();
      if (!opened) this.candIdx++;
      if (!this.stopped) this.scheduleReconnect();
    };
  }

  private scheduleReconnect(): void {
    this.model.setConn('reconnecting', this.candidates[this.candIdx % this.candidates.length]);
    const delay = Math.min(5000, 400 * Math.pow(1.5, this.retry++));
    this.timer = window.setTimeout(() => this.open(), delay);
  }

  private startPing(): void {
    this.stopPing();
    this.pingTimer = window.setInterval(() => {
      this.send(encodeMessage(MsgType.Ping, 0, null));
      this.pingSentAt = performance.now();
      const now = performance.now();
      for (const p of [...this.pending.values()]) {
        if (now - p.sentAt > 20000) {
          this.pending.delete(p.id);
          this.holes.push({ a: p.first, b: p.last, until: now + 30000 });
        }
      }
    }, 2000);
  }

  private stopPing(): void {
    window.clearInterval(this.pingTimer);
    this.pingTimer = undefined;
  }

  private send(bytes: Uint8Array): void {
    const ws = this.ws;
    if (ws && ws.readyState === WebSocket.OPEN) ws.send(bytes);
  }

  // ---- receive ----------------------------------------------------------------------
  private onBinary(buf: ArrayBuffer): void {
    const v = new DataView(buf);
    const end = buf.byteLength;
    const d = newDecoded();
    let pos = 0;
    while (pos < end) {
      const st = decodeMessage(v, pos, end, d);
      if (st === DecodeStatus.NeedMore) {
        console.warn('ChronoTrace: truncated WebSocket message ignored');
        return;
      }
      if (st !== DecodeStatus.Ok) {
        this.model.toast(st === DecodeStatus.BadVersion ? 'The server speaks a different protocol version.' : 'The stream lost sync (bad magic). Reconnecting.', 'error');
        this.ws?.close();
        return;
      }
      this.dispatch(v, d);
      pos = d.end;
    }
  }

  private dispatch(v: DataView, d: Decoded): void {
    const m = this.model;
    switch (d.type) {
      case MsgType.Hello: {
        const h = readHello(v, d.off, d.len);
        if (h) this.onHello(h);
        else m.toast('Received a malformed Hello message.', 'error');
        break;
      }
      case MsgType.Frame:
        if (d.len === FRAME_SIZE && m.hello) {
          this.checkGap(readU64(v, d.off + 8));
          m.addFrames(v, d.off, 1);
        }
        break;
      case MsgType.FrameBatch: {
        if (d.len < BATCH_HEADER_SIZE || !m.hello) break;
        const reqId = v.getUint32(d.off, true);
        const count = v.getUint32(d.off + 4, true);
        const first = readU64(v, d.off + 8);
        if (d.len !== BATCH_HEADER_SIZE + count * FRAME_SIZE) {
          console.warn('ChronoTrace: malformed FrameBatch ignored');
          break;
        }
        if (reqId === 0) this.checkGap(first);
        m.addFrames(v, d.off + BATCH_HEADER_SIZE, count);
        const p = this.pending.get(reqId);
        if (p) p.received += count;
        break;
      }
      case MsgType.Anomaly:
        if (d.len === ANOMALY_SIZE) m.addAnomalies([readAnomaly(v, d.off)]);
        break;
      case MsgType.AnomalyBatch: {
        if (d.len < ANOMALY_BATCH_HEADER_SIZE) break;
        const count = v.getUint32(d.off + 4, true);
        if (d.len !== ANOMALY_BATCH_HEADER_SIZE + count * ANOMALY_SIZE) break;
        const list: AnomalyEvent[] = [];
        for (let i = 0; i < count; i++) list.push(readAnomaly(v, d.off + ANOMALY_BATCH_HEADER_SIZE + i * ANOMALY_SIZE));
        m.addAnomalies(list);
        break;
      }
      case MsgType.BackfillEnd:
        if (d.len === 16) this.onBackfillEnd(v.getUint32(d.off, true), readU64(v, d.off + 8));
        break;
      case MsgType.RunStatus: {
        const s = readRunStatus(v, d.off, d.len);
        if (s) m.setRunStatus(s);
        break;
      }
      case MsgType.RunSummary: {
        const s = readRunSummary(v, d.off, d.len);
        if (s) m.setRunSummary(s);
        break;
      }
      case MsgType.Ping:
        this.send(encodeMessage(MsgType.Pong, 0, null));
        break;
      case MsgType.Pong:
        if (this.pingSentAt > 0) this.rttMs = performance.now() - this.pingSentAt;
        break;
      case MsgType.Error:
        if (d.len === ERROR_SIZE) m.toast(`Server error ${v.getUint32(d.off, true)}: ${readText(v, d.off + 4, 124)}`, 'error');
        break;
      default:
        break;
    }
  }

  private onHello(h: Hello): void {
    const m = this.model;
    if (h.frameSize !== FRAME_SIZE) {
      m.toast(`Server frames are ${h.frameSize} bytes but this dashboard decodes ${FRAME_SIZE}. Rebuild both from the same commit.`, 'error');
      m.setConn('failed', 'incompatible frame layout');
      this.stop();
      return;
    }
    const same = !!m.hello && m.mode === 'live' && m.hello.sessionStartUnixNs === h.sessionStartUnixNs && m.hello.hostname === h.hostname;
    if (same) m.refreshHello(h);
    else m.beginSession(h, 'live', Math.min(240000, Math.max(60000, h.ringCapacity * 2)));
    this.pending.clear();
    this.holes = [];
    this.initialBackfill(h);
  }

  // ---- backfill -----------------------------------------------------------------------
  private serverOldest(): number {
    const h = this.model.hello;
    const store = this.model.store;
    if (!h) return 0;
    let o = h.oldestSequence;
    if (store.hi >= 0) o = Math.max(o, store.hi + 1 - h.ringCapacity);
    return o;
  }

  private initialBackfill(h: Hello): void {
    const store = this.model.store;
    const head = h.headSequence;
    const oldest = h.oldestSequence;
    if (store.hi >= 0) {
      // Reconnected to the same session: fill the gap, then anything older that is missing.
      this.ensure(store.hi + 1, head - 1, true);
      this.ensure(oldest, store.lo - 1);
      return;
    }
    if (head <= oldest) return; // ring still empty; live frames will arrive on their own
    const recentFirst = Math.max(oldest, head - INITIAL_RECENT_FRAMES);
    this.ensure(recentFirst, head - 1, true); // newest slice first, open ended
    if (recentFirst > oldest) this.ensure(oldest, recentFirst - 1); // then the rest of the 5 minutes
  }

  private checkGap(first: number): void {
    const store = this.model.store;
    if (store.hi >= 0 && first > store.hi + 1) this.ensure(store.hi + 1, first - 1);
  }

  /** Requests whatever part of [a, b] is neither stored, in flight nor known to be unavailable. */
  ensure(a: number, b: number, openEnded = false): void {
    const h = this.model.hello;
    if (!this.connected || !h) return;
    a = Math.max(a, this.serverOldest(), 0);
    if (b < a) return;
    const runs = this.subtractBusy(this.model.store.missingRuns(a, b));
    for (const r of runs) this.sendBackfill(r.a, openEnded && r.b === b ? Number.POSITIVE_INFINITY : r.b);
  }

  /** Called when the visible window changes: loads history that scrolled into view. */
  ensureViewport(t0: number, t1: number): void {
    const store = this.model.store;
    const h = this.model.hello;
    if (!h || store.hi < 0 || !this.connected) return;
    const rate = h.sampleRateHz || 100;
    const first = store.firstTime();
    const seqOf = (t: number): number => (t >= first ? store.seqForTime(t) : Math.floor(store.lo - (first - t) * rate));
    const margin = Math.round((t1 - t0) * rate * 0.25);
    this.ensure(seqOf(t0) - margin, Math.min(store.hi, seqOf(t1) + margin));
  }

  private subtractBusy(runs: Range[]): Range[] {
    const now = performance.now();
    this.holes = this.holes.filter((x) => x.until > now);
    const busy: Range[] = [];
    for (const p of this.pending.values()) busy.push({ a: p.first, b: p.last });
    for (const x of this.holes) busy.push({ a: x.a, b: x.b });
    let out = runs;
    for (const bz of busy) {
      const next: Range[] = [];
      for (const r of out) {
        if (bz.b < r.a || bz.a > r.b) { next.push(r); continue; }
        if (bz.a > r.a) next.push({ a: r.a, b: bz.a - 1 });
        if (bz.b < r.b) next.push({ a: bz.b + 1, b: r.b });
      }
      out = next;
    }
    return out;
  }

  private sendBackfill(first: number, last: number): void {
    const bounded = Number.isFinite(last);
    const id = this.nextReq++;
    const head = Math.max(this.model.store.hi + 1, this.model.hello?.headSequence ?? 0);
    const expected = bounded ? last - first + 1 : Math.max(1, head - first);
    this.pending.set(id, { id, first, last, received: 0, expected, sentAt: performance.now() });
    this.send(encodeBackfillRequest(first, bounded ? last - first + 1 : 0, id));
  }

  private onBackfillEnd(id: number, nextSequence: number): void {
    const p = this.pending.get(id);
    if (!p) return;
    this.pending.delete(id);
    const upper = Math.min(p.last, nextSequence - 1);
    for (const r of this.model.store.missingRuns(p.first, upper)) {
      this.holes.push({ a: r.a, b: r.b, until: performance.now() + 60000 });
    }
  }

  backfillProgress(): { received: number; expected: number } | null {
    if (!this.pending.size) return null;
    let received = 0;
    let expected = 0;
    for (const p of this.pending.values()) {
      received += p.received;
      expected += Math.max(p.expected, p.received);
    }
    return { received, expected };
  }
}
