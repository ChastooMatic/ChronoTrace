import type { App } from '../app';
import { Chart, type Env } from './base';
import { C, FONT_MONO, FONT_TINY, FONT_UI } from '../theme';
import { niceScale, withAlpha, type Scale } from '../util';
import type { FrameStore } from '../store';

export interface AxisDef { fmt: (v: number) => string; zero?: boolean; min?: number; max?: number }
export interface SeriesDef {
  name: string;
  ch: number;
  color: string;
  kind?: 'line' | 'area' | 'bars' | 'limit';
  axis?: 0 | 1;
  scale?: number;
  fmt?: (v: number) => string;
  band?: boolean;
}
export interface LineChartOpts { title: string; sub?: string; height: number; axes: AxisDef[]; series: SeriesDef[] }

const GAP_SECONDS = 0.06; // a hole longer than ~6 sample periods breaks the line

export class LineChart extends Chart {
  private cap = 0;
  private X = new Float32Array(0);
  private AV: Float32Array[] = [];
  private MN: Float32Array[] = [];
  private MX: Float32Array[] = [];
  private SUM: Float64Array[] = [];
  private CNT: Uint16Array[] = [];
  private prev: Array<{ max: number; step: number } | null> = [null, null];

  constructor(app: App, private readonly cfg: LineChartOpts) {
    super(app, { title: cfg.title, sub: cfg.sub, height: cfg.height });
  }

  private ensureCap(n: number): void {
    if (this.cap >= n) return;
    const cap = Math.max(n, 256);
    this.cap = cap;
    this.X = new Float32Array(cap);
    this.AV = [];
    this.MN = [];
    this.MX = [];
    this.SUM = [];
    this.CNT = [];
    for (let k = 0; k < this.cfg.series.length; k++) {
      this.AV.push(new Float32Array(cap));
      this.MN.push(new Float32Array(cap));
      this.MX.push(new Float32Array(cap));
      this.SUM.push(new Float64Array(cap));
      this.CNT.push(new Uint16Array(cap));
    }
  }

  private breakAt(i: number, ns: number): void {
    this.X[i] = 0;
    for (let k = 0; k < ns; k++) this.AV[k][i] = Number.NaN;
  }

  private fillDirect(store: FrameStore, cols: Float32Array[], scales: number[], s0: number, s1: number, env: Env, L: number, plotW: number): number {
    const ns = cols.length;
    const cap = store.cap;
    this.ensureCap((s1 - s0 + 1) * 2 + 4);
    const pxPerSec = plotW / env.span;
    let n = 0;
    let prevT = 0;
    let open = false;
    for (let s = s0; s <= s1; s++) {
      const slot = s % cap;
      if (store.seqAt[slot] !== s) {
        if (open) { this.breakAt(n++, ns); open = false; }
        continue;
      }
      const t = store.time[slot];
      if (open && t - prevT > GAP_SECONDS) this.breakAt(n++, ns);
      this.X[n] = L + (t - env.t0) * pxPerSec;
      for (let k = 0; k < ns; k++) this.AV[k][n] = cols[k][slot] * scales[k];
      n++;
      prevT = t;
      open = true;
    }
    return n;
  }

  private fillBuckets(store: FrameStore, cols: Float32Array[], scales: number[], s0: number, s1: number, env: Env, L: number, plotW: number): number {
    const ns = cols.length;
    const cap = store.cap;
    const nb = Math.max(1, Math.floor(plotW));
    this.ensureCap(nb);
    for (let k = 0; k < ns; k++) {
      this.MN[k].fill(Number.POSITIVE_INFINITY, 0, nb);
      this.MX[k].fill(Number.NEGATIVE_INFINITY, 0, nb);
      this.SUM[k].fill(0, 0, nb);
      this.CNT[k].fill(0, 0, nb);
    }
    const pxPerSec = nb / env.span;
    for (let s = s0; s <= s1; s++) {
      const slot = s % cap;
      if (store.seqAt[slot] !== s) continue;
      const px = Math.floor((store.time[slot] - env.t0) * pxPerSec);
      if (px < 0 || px >= nb) continue;
      for (let k = 0; k < ns; k++) {
        const v = cols[k][slot] * scales[k];
        if (v !== v) continue;
        if (v < this.MN[k][px]) this.MN[k][px] = v;
        if (v > this.MX[k][px]) this.MX[k][px] = v;
        this.SUM[k][px] += v;
        this.CNT[k][px]++;
      }
    }
    const bw = plotW / nb;
    for (let px = 0; px < nb; px++) {
      this.X[px] = L + (px + 0.5) * bw;
      for (let k = 0; k < ns; k++) {
        const c = this.CNT[k][px];
        if (c === 0) {
          this.AV[k][px] = Number.NaN;
          this.MN[k][px] = Number.NaN;
          this.MX[k][px] = Number.NaN;
        } else {
          this.AV[k][px] = this.SUM[k][px] / c;
        }
      }
    }
    return nb;
  }

  private tracePath(g: CanvasRenderingContext2D, V: Float32Array, n: number, y: (v: number) => number, baseY: number | null): void {
    const X = this.X;
    let i = 0;
    while (i < n) {
      while (i < n && V[i] !== V[i]) i++;
      if (i >= n) break;
      const start = i;
      g.moveTo(X[i], y(V[i]));
      i++;
      while (i < n && V[i] === V[i]) { g.lineTo(X[i], y(V[i])); i++; }
      if (i - start === 1) g.lineTo(X[start] + 0.01, y(V[start]));
      if (baseY !== null) {
        g.lineTo(X[i - 1], baseY);
        g.lineTo(X[start], baseY);
        g.closePath();
      }
    }
  }

  private traceBand(g: CanvasRenderingContext2D, MN: Float32Array, MX: Float32Array, n: number, y: (v: number) => number): void {
    const X = this.X;
    let i = 0;
    while (i < n) {
      while (i < n && MX[i] !== MX[i]) i++;
      if (i >= n) break;
      const start = i;
      g.moveTo(X[i], y(MX[i]));
      i++;
      while (i < n && MX[i] === MX[i]) { g.lineTo(X[i], y(MX[i])); i++; }
      for (let j = i - 1; j >= start; j--) g.lineTo(X[j], y(MN[j]));
      g.closePath();
    }
  }

  protected draw(g: CanvasRenderingContext2D, env: Env): void {
    const store = this.app.model.store;
    const cfg = this.cfg;
    const ns = cfg.series.length;
    const L = this.plotL();
    const R = this.plotR();
    const T = this.plotT();
    const B = this.plotB();
    const plotW = R - L;
    const plotH = B - T;
    const cols = cfg.series.map((s) => store.cols[s.ch]);
    const scales = cfg.series.map((s) => s.scale ?? 1);

    // ---- pass 1: gather samples (raw when sparse, min/avg/max per pixel column when dense)
    let n = 0;
    let banded = false;
    if (store.hi >= 0) {
      const s0 = Math.max(store.lo, store.seqForTime(env.t0) - 1);
      const s1 = Math.min(store.hi, store.seqForTime(env.t1));
      const count = s1 - s0 + 1;
      if (count > 0) {
        if (count <= plotW * 1.5) {
          n = this.fillDirect(store, cols, scales, s0, s1, env, L, plotW);
        } else {
          banded = true;
          n = this.fillBuckets(store, cols, scales, s0, s1, env, L, plotW);
        }
      }
    }

    // ---- axis ranges
    const axisCount = cfg.axes.length;
    const dMin: number[] = new Array<number>(axisCount).fill(Number.POSITIVE_INFINITY);
    const dMax: number[] = new Array<number>(axisCount).fill(Number.NEGATIVE_INFINITY);
    for (let k = 0; k < ns; k++) {
      const a = cfg.series[k].axis ?? 0;
      const hiArr = banded ? this.MX[k] : this.AV[k];
      const loArr = banded ? this.MN[k] : this.AV[k];
      for (let i = 0; i < n; i++) {
        const hv = hiArr[i];
        if (hv === hv && hv > dMax[a]) dMax[a] = hv;
        const lv = loArr[i];
        if (lv === lv && lv < dMin[a]) dMin[a] = lv;
      }
    }
    const scale: Scale[] = cfg.axes.map((ax, a) => {
      let lo = dMin[a];
      let hi = dMax[a];
      if (!Number.isFinite(hi)) { lo = 0; hi = 1; }
      const zero = ax.zero !== false;
      let sc = niceScale(lo, hi, zero, ax.min, ax.max);
      if (zero && ax.max === undefined) {
        const p = this.prev[a];
        if (p && sc.max <= p.max && sc.max >= p.max * 0.55) sc = { min: sc.min, max: p.max, step: p.step };
        this.prev[a] = { max: sc.max, step: sc.step };
      }
      return sc;
    });
    const yOfAxis = (a: number) => {
      const sc = scale[a];
      const range = sc.max - sc.min || 1;
      return (v: number): number => B - ((v - sc.min) / range) * plotH;
    };

    // ---- backdrop: run band, horizontal grid + axis labels, time grid
    this.drawRunBand(g, env);
    g.save();
    g.font = FONT_TINY;
    g.textBaseline = 'middle';
    g.lineWidth = 1;
    for (let a = 0; a < axisCount; a++) {
      const sc = scale[a];
      const y = yOfAxis(a);
      const nt = Math.max(1, Math.round((sc.max - sc.min) / sc.step));
      const firstSeries = cfg.series.find((s) => (s.axis ?? 0) === a);
      for (let i = 0; i <= nt; i++) {
        const v = sc.min + i * sc.step;
        const yy = Math.round(y(v)) + 0.5;
        if (a === 0) {
          g.strokeStyle = C.grid;
          g.beginPath();
          g.moveTo(L, yy);
          g.lineTo(R, yy);
          g.stroke();
          g.fillStyle = C.muted;
          g.textAlign = 'right';
          g.fillText(cfg.axes[a].fmt(v), L - 7, yy);
        } else {
          g.fillStyle = firstSeries ? withAlpha(firstSeries.color, 0.85) : C.muted;
          g.textAlign = 'left';
          g.fillText(cfg.axes[a].fmt(v), R + 7, yy);
        }
      }
    }
    g.restore();
    this.drawTimeGrid(g, env);

    // ---- series
    if (n > 0) {
      g.save();
      g.beginPath();
      g.rect(L, T - 2, plotW, plotH + 4);
      g.clip();
      g.lineJoin = 'round';
      g.lineCap = 'round';
      for (let k = 0; k < ns; k++) {
        const sd = cfg.series[k];
        const a = sd.axis ?? 0;
        const y = yOfAxis(a);
        const V = this.AV[k];
        const kind = sd.kind ?? 'line';
        if (kind === 'bars') {
          const MXk = banded ? this.MX[k] : V;
          g.strokeStyle = sd.color;
          g.lineWidth = Math.max(1, Math.min(3, plotW / Math.max(1, n)));
          g.beginPath();
          for (let i = 0; i < n; i++) {
            const v = MXk[i];
            if (v !== v || v <= 0) continue;
            g.moveTo(this.X[i], B);
            g.lineTo(this.X[i], y(v));
          }
          g.stroke();
        } else if (kind === 'limit') {
          g.setLineDash([5, 4]);
          g.strokeStyle = withAlpha(sd.color, 0.75);
          g.lineWidth = 1;
          g.beginPath();
          this.tracePath(g, V, n, y, null);
          g.stroke();
          g.setLineDash([]);
        } else {
          if (banded && sd.band !== false) {
            g.beginPath();
            this.traceBand(g, this.MN[k], this.MX[k], n, y);
            g.fillStyle = withAlpha(sd.color, 0.14);
            g.fill();
          }
          if (kind === 'area') {
            g.beginPath();
            this.tracePath(g, V, n, y, B);
            const grad = g.createLinearGradient(0, T, 0, B);
            grad.addColorStop(0, withAlpha(sd.color, 0.38));
            grad.addColorStop(1, withAlpha(sd.color, 0.03));
            g.fillStyle = grad;
            g.fill();
          }
          g.beginPath();
          this.tracePath(g, V, n, y, null);
          g.strokeStyle = sd.color;
          g.lineWidth = 1.5;
          g.stroke();
        }
      }
      g.restore();
    }

    this.drawOverlays(g, env);

    // ---- crosshair dots + legend with values at the cursor (or pinned / newest) time
    const cap = store.cap;
    const dotT = env.hover ?? env.pin;
    if (dotT !== null) {
      const sq = store.nearestSeq(dotT);
      if (sq >= 0) {
        const slot = sq % cap;
        const x = L + ((store.time[slot] - env.t0) / env.span) * plotW;
        for (let k = 0; k < ns; k++) {
          const sd = cfg.series[k];
          if (sd.kind === 'limit') continue;
          const v = cols[k][slot] * scales[k];
          if (v !== v) continue;
          const yy = yOfAxis(sd.axis ?? 0)(v);
          if (x < L || x > R || yy < T - 2 || yy > B + 2) continue;
          g.fillStyle = '#10151f';
          g.strokeStyle = sd.color;
          g.lineWidth = 1.5;
          g.beginPath();
          g.arc(x, yy, 3, 0, Math.PI * 2);
          g.fill();
          g.stroke();
        }
      }
    }
    const sq = store.nearestSeq(env.qt);
    const slotQ = sq >= 0 ? sq % cap : -1;
    const fresh = slotQ >= 0 && Math.abs(store.time[slotQ] - env.qt) <= Math.max(0.15, (env.span / plotW) * 4);
    let x = L;
    const ly = 15;
    g.textBaseline = 'alphabetic';
    g.textAlign = 'left';
    for (let k = 0; k < ns; k++) {
      const sd = cfg.series[k];
      let text = '\u2014';
      if (fresh) {
        const v = cols[k][slotQ] * scales[k];
        if (v === v) text = (sd.fmt ?? cfg.axes[sd.axis ?? 0].fmt)(v);
      }
      g.fillStyle = sd.color;
      g.beginPath();
      g.arc(x + 4, ly - 4, 3, 0, Math.PI * 2);
      g.fill();
      g.font = FONT_UI;
      g.fillStyle = C.muted;
      g.fillText(sd.name, x + 12, ly);
      x += 12 + g.measureText(sd.name).width + 6;
      g.font = FONT_MONO;
      g.fillStyle = C.text;
      g.fillText(text, x, ly);
      x += g.measureText(text).width + 16;
      if (x > R) break;
    }
  }
}
