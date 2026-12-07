import type { App } from '../app';
import { Ch } from '../store';
import { FRAME_SIZE, FrameFlag } from '../proto';
import { serializeTrace } from '../trace';
import { byId, downloadBlob, el, fmtClock, fmtDuration, fmtInt, fmtMicros, fmtWall } from '../util';

export class SessionPanel {
  private readonly root = byId('tab-session');
  private readonly vals = new Map<string, HTMLElement>();
  private last = 0;

  constructor(private readonly app: App) {
    const rows: Array<[string, string]> = [
      ['host', 'Host'], ['os', 'Operating system'], ['cpu', 'CPU'], ['gpu', 'GPU'], ['source', 'Source'],
      ['start', 'Session started'], ['rate', 'Sample rate'], ['ring', 'Server ring'], ['held', 'Held in this tab'],
    ];
    const health: Array<[string, string]> = [
      ['jitter', 'Jitter, average / worst'], ['cost', 'Sample cost, average / worst'],
      ['late', 'Late frames'], ['missed', 'Frames after skipped ticks'], ['rtt', 'Round trip to server'],
    ];
    const mk = (title: string, list: Array<[string, string]>): void => {
      this.root.append(el('div', 'section-title', title));
      const dl = el('dl', 'kv');
      for (const [id, label] of list) {
        const dd = el('dd');
        this.vals.set(id, dd);
        dl.append(el('dt', undefined, label), dd);
      }
      this.root.append(dl);
    };
    mk('Session', rows);
    mk('Sampler health (newest 1,000 frames)', health);
    const save = el('button', undefined, 'Save everything held as .ctrace');
    save.type = 'button';
    save.style.marginTop = '14px';
    save.addEventListener('click', () => {
      const { model } = this.app;
      const s = model.store;
      const blob = serializeTrace(model, s.lo, s.hi, true);
      if (!blob) { model.toast('There is nothing to save yet.', 'warn'); return; }
      downloadBlob(blob, `chronotrace-full-${new Date().toISOString().replace(/[:.]/g, '-')}.ctrace`);
    });
    this.root.append(save);
  }

  private set(id: string, text: string): void {
    const e = this.vals.get(id);
    if (e && e.textContent !== text) e.textContent = text;
  }

  refresh(now: number): void {
    if (now - this.last < 500) return;
    this.last = now;
    const { model, client } = this.app;
    const h = model.hello;
    const s = model.store;
    const dash = '\u2014';
    this.set('host', h?.hostname || dash);
    this.set('os', h?.osName || dash);
    this.set('cpu', h ? `${h.cpuName || dash} (${h.coreCount} logical cores)` : dash);
    this.set('gpu', h?.gpuName || (model.hasGpu ? 'Present' : 'None detected'));
    this.set('source', model.mode === 'replay' ? model.replayName : client.url || dash);
    this.set('start', h && h.sessionStartUnixNs ? new Date(h.sessionStartUnixNs / 1e6).toLocaleString() : dash);
    this.set('rate', h ? `${h.sampleRateHz} Hz, ${FRAME_SIZE}-byte frames` : dash);
    this.set('ring', h ? `${fmtInt(h.ringCapacity)} frames` : dash);
    if (s.hi >= 0) {
      this.set('held', `${fmtInt(s.count)} frames, ${fmtDuration(s.latestTime() - s.firstTime())}`);
      let n = 0;
      let jSum = 0;
      let jMax = 0;
      let cSum = 0;
      let cMax = 0;
      let late = 0;
      let missed = 0;
      const jit = s.cols[Ch.Jitter];
      const cost = s.cols[Ch.Cost];
      for (let i = 0; i < 1000; i++) {
        const q = s.hi - i;
        if (!s.has(q)) continue;
        const slot = q % s.cap;
        n++;
        jSum += jit[slot];
        cSum += cost[slot];
        if (jit[slot] > jMax) jMax = jit[slot];
        if (cost[slot] > cMax) cMax = cost[slot];
        if (s.flags[slot] & FrameFlag.Late) late++;
        if (s.flags[slot] & FrameFlag.MissedTicks) missed++;
      }
      if (n) {
        this.set('jitter', `${fmtMicros(jSum / n)} / ${fmtMicros(jMax)}`);
        this.set('cost', `${fmtMicros(cSum / n)} / ${fmtMicros(cMax)}`);
        this.set('late', `${late} (${((late / n) * 100).toFixed(1)}%)`);
        this.set('missed', String(missed));
      }
    } else {
      this.set('held', dash);
    }
    this.set('rtt', model.mode === 'live' && client.rttMs !== null ? `${client.rttMs.toFixed(0)} ms` : dash);
    void fmtClock;
    void fmtWall;
  }
}
