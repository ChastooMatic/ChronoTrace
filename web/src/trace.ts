// .ctrace files: a concatenation of ordinary protocol messages (see trace_file.hpp).
// Hello (replay flag), AnomalyBatch*, FrameBatch*, optionally RunSummary.

import {
  ANOMALY_BATCH_HEADER_SIZE,
  ANOMALY_SIZE,
  BATCH_HEADER_SIZE,
  DecodeStatus,
  FRAME_SIZE,
  HelloFlag,
  MAX_ANOMALIES_PER_BATCH,
  MAX_FRAMES_PER_BATCH,
  MsgType,
  decodeMessage,
  encodeAnomalyBatch,
  encodeMessage,
  newDecoded,
  readAnomaly,
  readHello,
  readRunStatus,
  readRunSummary,
  writeU64,
  type AnomalyEvent,
  type Hello,
  type RunStatus,
  type RunSummary,
} from './proto';
import type { Model } from './model';
import type { Range } from './store';

export type TraceStatus = 'ok' | 'truncated' | 'corrupt' | 'missing-hello' | 'unsupported-frame-size';

export interface TraceParse {
  status: TraceStatus;
  hello: Hello | null;
  frameBlocks: Array<{ off: number; count: number }>;
  frameCount: number;
  anomalies: AnomalyEvent[];
  summary: RunSummary | null;
  runStatus: RunStatus | null;
}

export function parseTrace(buf: ArrayBuffer): TraceParse {
  const out: TraceParse = { status: 'ok', hello: null, frameBlocks: [], frameCount: 0, anomalies: [], summary: null, runStatus: null };
  const v = new DataView(buf);
  const end = buf.byteLength;
  const d = newDecoded();
  let pos = 0;
  while (pos < end) {
    const st = decodeMessage(v, pos, end, d);
    if (st === DecodeStatus.NeedMore) {
      out.status = out.hello ? 'truncated' : 'missing-hello';
      return out;
    }
    if (st !== DecodeStatus.Ok) {
      out.status = 'corrupt';
      return out;
    }
    if (!out.hello) {
      if (d.type !== MsgType.Hello) { out.status = 'missing-hello'; return out; }
      const h = readHello(v, d.off, d.len);
      if (!h) { out.status = 'corrupt'; return out; }
      if (h.frameSize !== FRAME_SIZE) { out.status = 'unsupported-frame-size'; out.hello = h; return out; }
      out.hello = h;
      pos = d.end;
      continue;
    }
    switch (d.type) {
      case MsgType.FrameBatch: {
        if (d.len < BATCH_HEADER_SIZE) { out.status = 'corrupt'; return out; }
        const count = v.getUint32(d.off + 4, true);
        if (d.len !== BATCH_HEADER_SIZE + count * FRAME_SIZE) { out.status = 'corrupt'; return out; }
        out.frameBlocks.push({ off: d.off + BATCH_HEADER_SIZE, count });
        out.frameCount += count;
        break;
      }
      case MsgType.Frame:
        if (d.len !== FRAME_SIZE) { out.status = 'corrupt'; return out; }
        out.frameBlocks.push({ off: d.off, count: 1 });
        out.frameCount += 1;
        break;
      case MsgType.AnomalyBatch: {
        if (d.len < ANOMALY_BATCH_HEADER_SIZE) { out.status = 'corrupt'; return out; }
        const count = v.getUint32(d.off + 4, true);
        if (d.len !== ANOMALY_BATCH_HEADER_SIZE + count * ANOMALY_SIZE) { out.status = 'corrupt'; return out; }
        for (let i = 0; i < count; i++) out.anomalies.push(readAnomaly(v, d.off + ANOMALY_BATCH_HEADER_SIZE + i * ANOMALY_SIZE));
        break;
      }
      case MsgType.Anomaly:
        if (d.len === ANOMALY_SIZE) out.anomalies.push(readAnomaly(v, d.off));
        break;
      case MsgType.RunSummary: {
        const s = readRunSummary(v, d.off, d.len);
        if (!s) { out.status = 'corrupt'; return out; }
        out.summary = s;
        break;
      }
      case MsgType.RunStatus: {
        const s = readRunStatus(v, d.off, d.len);
        if (s) out.runStatus = s;
        break;
      }
      default:
        break;
    }
    pos = d.end;
  }
  return out;
}

const STATUS_TEXT: Record<TraceStatus, string> = {
  ok: 'ok',
  truncated: 'The file ends mid-message; everything before that point was loaded.',
  corrupt: 'The file contains a bad message (magic, version or payload length).',
  'missing-hello': 'This is not a .ctrace file: it does not start with a Hello message.',
  'unsupported-frame-size': 'The file was written with an incompatible frame layout.',
};

/** Parses and opens a .ctrace file. `beforeApply` runs once the file is known to be usable (it stops the live client). */
export async function loadTraceFile(model: Model, file: File, beforeApply: () => void): Promise<boolean> {
  let buf: ArrayBuffer;
  try {
    buf = await file.arrayBuffer();
  } catch {
    model.toast(`Could not read ${file.name}.`, 'error');
    return false;
  }
  const p = parseTrace(buf);
  const usable = p.hello !== null && p.frameCount > 0 && (p.status === 'ok' || p.status === 'truncated' || p.status === 'corrupt');
  if (!usable || !p.hello) {
    model.toast(p.status === 'ok' ? `${file.name} has no frames.` : `${file.name}: ${STATUS_TEXT[p.status]}`, 'error');
    return false;
  }
  beforeApply();
  const cap = Math.min(2_000_000, Math.max(60000, p.frameCount));
  model.beginSession(p.hello, 'replay', cap);
  model.replayName = file.name;
  const v = new DataView(buf);
  for (const b of p.frameBlocks) model.addFrames(v, b.off, b.count);
  model.addAnomalies(p.anomalies);
  if (p.runStatus) model.setRunStatus(p.runStatus);
  if (p.summary) model.setRunSummary(p.summary);
  model.onSession.emit(); // data is in place now: let the view fit it
  if (p.status !== 'ok') model.toast(`${file.name}: ${STATUS_TEXT[p.status]}`, 'warn');
  else model.toast(`Opened ${file.name}: ${p.frameCount.toLocaleString('en-US')} frames, ${p.anomalies.length} incidents.`, 'ok');
  if (p.frameCount > cap) model.toast('The trace is larger than the replay buffer; the newest frames were kept.', 'warn');
  return true;
}

/** Builds a .ctrace from locally held frames in [firstSeq, lastSeq] (same layout the server writes). */
export function serializeTrace(model: Model, firstSeq: number, lastSeq: number, includeSummary: boolean): Blob | null {
  const hello = model.hello;
  const store = model.store;
  if (!hello || store.hi < 0) return null;
  const a = Math.max(firstSeq, store.lo);
  const b = Math.min(lastSeq, store.hi);
  if (b < a) return null;
  const runs: Range[] = [];
  for (const r of store.ranges) {
    const ra = Math.max(r.a, a);
    const rb = Math.min(r.b, b);
    if (rb >= ra) runs.push({ a: ra, b: rb });
  }
  if (!runs.length) return null;
  const first = runs[0].a;
  const last = runs[runs.length - 1].b;
  const parts: Uint8Array[] = [];

  const hp = hello.raw.slice();
  const hv = new DataView(hp.buffer, hp.byteOffset, hp.byteLength);
  hv.setUint16(4, hello.flags | HelloFlag.Replay, true);
  writeU64(hv, 16, last + 1);
  writeU64(hv, 24, first);
  parts.push(encodeMessage(MsgType.Hello, 0, hp));

  const evs = model.anomalies.events.filter((e) => e.sequence >= first && e.sequence <= last);
  for (let i = 0; i < evs.length; i += MAX_ANOMALIES_PER_BATCH) {
    const chunk = evs.slice(i, i + MAX_ANOMALIES_PER_BATCH);
    parts.push(encodeAnomalyBatch(0, chunk, chunk[0].timestampNs));
  }

  for (const run of runs) {
    for (let s = run.a; s <= run.b; s += MAX_FRAMES_PER_BATCH) {
      const n = Math.min(MAX_FRAMES_PER_BATCH, run.b - s + 1);
      const payload = new Uint8Array(BATCH_HEADER_SIZE + n * FRAME_SIZE);
      const pv = new DataView(payload.buffer);
      pv.setUint32(0, 0, true);
      pv.setUint32(4, n, true);
      writeU64(pv, 8, s);
      for (let j = 0; j < n; j++) {
        const slot = (s + j) % store.cap;
        payload.set(store.raw.subarray(slot * FRAME_SIZE, (slot + 1) * FRAME_SIZE), BATCH_HEADER_SIZE + j * FRAME_SIZE);
      }
      parts.push(encodeMessage(MsgType.FrameBatch, Math.round(store.time[s % store.cap] * 1e9), payload));
    }
  }

  if (includeSummary && model.runSummary) parts.push(encodeMessage(MsgType.RunSummary, model.runSummary.endNs, model.runSummary.raw));
  return new Blob(parts as BlobPart[], { type: 'application/octet-stream' });
}
