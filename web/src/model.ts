import { FrameStore, AnomalyStore } from './store';
import { IncidentFilter } from './anomaly';
import { FRAME_SIZE, HelloFlag, RunState, type AnomalyEvent, type Hello, type RunStatus, type RunSummary } from './proto';

export class Signal<T = void> {
  private fns: Array<(v: T) => void> = [];
  add(fn: (v: T) => void): void {
    this.fns.push(fn);
  }
  emit(v: T): void {
    for (const f of this.fns) f(v);
  }
}

export type SourceMode = 'live' | 'replay';
export type ConnState = 'connecting' | 'open' | 'reconnecting' | 'failed';
export interface Toast { text: string; kind: 'info' | 'warn' | 'error' | 'ok' }

export class Model {
  mode: SourceMode = 'live';
  conn: ConnState = 'connecting';
  connDetail = '';
  hello: Hello | null = null;
  store = new FrameStore(1, 1);
  anomalies = new AnomalyStore();
  filter = new IncidentFilter();
  runStatus: RunStatus | null = null;
  runSummary: RunSummary | null = null;
  runVersion = 0;
  sessionId = 0;
  replayName = '';
  framesReceived = 0;

  readonly onSession = new Signal();
  readonly onRun = new Signal();
  readonly onToast = new Signal<Toast>();

  get hasGpu(): boolean {
    return !!this.hello && (this.hello.flags & HelloFlag.GpuPresent) !== 0;
  }

  get wrapperMode(): boolean {
    return !!this.runStatus || !!this.runSummary || (!!this.hello && (this.hello.flags & HelloFlag.WrapperMode) !== 0);
  }

  /** Back to an empty live session (used at start-up and by "Back to live"). */
  enterLive(): void {
    this.mode = 'live';
    this.hello = null;
    this.store = new FrameStore(1, 1);
    this.anomalies.clear();
    this.runStatus = null;
    this.runSummary = null;
    this.runVersion++;
    this.replayName = '';
    this.conn = 'connecting';
    this.sessionId++;
    this.onSession.emit();
  }

  beginSession(hello: Hello, mode: SourceMode, capacity: number): void {
    this.mode = mode;
    this.hello = hello;
    this.store = new FrameStore(capacity, hello.coreCount);
    this.anomalies.clear();
    this.runStatus = null;
    this.runSummary = null;
    this.runVersion++;
    this.sessionId++;
    this.onSession.emit();
  }

  /** Same session after a reconnect: keep the data, refresh the header fields. */
  refreshHello(hello: Hello): void {
    this.hello = hello;
  }

  setConn(state: ConnState, detail = ''): void {
    this.conn = state;
    this.connDetail = detail;
  }

  addFrames(v: DataView, off: number, count: number): number {
    let n = 0;
    for (let i = 0; i < count; i++) if (this.store.put(v, off + i * FRAME_SIZE)) n++;
    this.framesReceived += count;
    return n;
  }

  addAnomalies(list: AnomalyEvent[]): void {
    for (const e of list) this.anomalies.add(e);
  }

  setRunStatus(s: RunStatus): void {
    this.runStatus = s;
    this.runVersion++;
    this.onRun.emit();
  }

  setRunSummary(s: RunSummary): void {
    this.runSummary = s;
    this.runVersion++;
    this.onRun.emit();
  }

  /** Time range of the wrapped command (seconds since session start); t1 is null while it runs. */
  runRange(): { t0: number; t1: number | null } | null {
    const st = this.runStatus;
    const su = this.runSummary;
    if (st && st.state === RunState.Running) return { t0: st.startNs / 1e9, t1: null };
    if (su) return { t0: su.startNs / 1e9, t1: su.endNs / 1e9 };
    if (st && st.state !== RunState.Idle) return { t0: st.startNs / 1e9, t1: st.endNs ? st.endNs / 1e9 : null };
    return null;
  }

  wallMs(t: number): number {
    const h = this.hello;
    return (h ? h.sessionStartUnixNs / 1e6 : 0) + t * 1000;
  }

  toast(text: string, kind: Toast['kind'] = 'info'): void {
    this.onToast.emit({ text, kind });
  }
}
