import type { App } from '../app';
import { C, FONT_TINY, SEV_COLOR } from '../theme';
import { MIN_SPAN } from '../view';
import { Ch } from '../store';
import { describeAnomaly } from '../anomaly';
import { clamp, fmtClock, timeStep, withAlpha } from '../util';
import type { AnomalyEvent } from '../proto';

const PAD = 10;
const SPARK_H = 40;
const LANE_Y = 46;
const EDGE = 7;

type Drag =
  | { mode: 'move'; startX: number; t1: number; moved: boolean }
  | { mode: 'left' | 'right'; t0: number; t1: number; moved: boolean }
  | { mode: 'marker'; ev: AnomalyEvent; startX: number; moved: boolean };

/** 5-minute time-travel scrubber: history sparkline, incident markers and the draggable view window. */
export class Scrubber {
  private readonly g: CanvasRenderingContext2D;
  private w = 0;
  private h = 0;
  private dpr = 1;
  private key = '';
  private cpu = new Float32Array(0);
  private gpu = new Float32Array(0);
  private drag: Drag | null = null;

  constructor(private readonly app: App, private readonly canvas: HTMLCanvasElement) {
    this.g = canvas.getContext('2d') as CanvasRenderingContext2D;
    new ResizeObserver(() => this.measure()).observe(canvas);
    this.bind();
  }

  private measure(): void {
    const r = this.canvas.getBoundingClientRect();
    this.w = Math.floor(r.width);
    this.h = Math.floor(r.height);
    this.applyDpr();
  }

  private applyDpr(): void {
    this.dpr = window.devicePixelRatio || 1;
    this.canvas.width = Math.max(1, Math.round(this.w * this.dpr));
    this.canvas.height = Math.max(1, Math.round(this.h * this.dpr));
    this.key = '';
  }

  private range(): { lo: number; hi: number } {
    const s = this.app.model.store;
    const hi = s.latestTime();
    let lo = s.firstTime();
    if (hi - lo < this.app.view.span) lo = hi - this.app.view.span;
    return { lo, hi: Math.max(hi, lo + 1e-3) };
  }

  private plotW(): number { return Math.max(1, this.w - PAD * 2); }
  private tToX(t: number, lo: number, hi: number): number { return PAD + ((t - lo) / (hi - lo)) * this.plotW(); }
  private xToT(x: number, lo: number, hi: number): number { return lo + ((x - PAD) / this.plotW()) * (hi - lo); }

  // ---- interaction -------------------------------------------------------------------------
  private hitMarker(x: number, y: number): AnomalyEvent | null {
    if (y < LANE_Y - 6 || y > LANE_Y + 20) return null;
    const { lo, hi } = this.range();
    const model = this.app.model;
    const evs = model.anomalies.events;
    const tol = (7 / this.plotW()) * (hi - lo);
    const t = this.xToT(x, lo, hi);
    let best: AnomalyEvent | null = null;
    let bestScore = Number.POSITIVE_INFINITY;
    for (let i = model.anomalies.lowerBound(t - tol); i < evs.length; i++) {
      const e = evs[i];
      if (e.t > t + tol) break;
      if (!model.filter.matches(e)) continue;
      const score = Math.abs(e.t - t) - e.severity * 1e-6 * (hi - lo);
      if (score < bestScore) { bestScore = score; best = e; }
    }
    return best;
  }

  private bind(): void {
    const c = this.canvas;
    const view = this.app.view;
    const lx = (e: MouseEvent): number => e.clientX - c.getBoundingClientRect().left;
    const ly = (e: MouseEvent): number => e.clientY - c.getBoundingClientRect().top;

    c.addEventListener('pointerdown', (e) => {
      if (e.button !== 0) return;
      const x = lx(e);
      const y = ly(e);
      const { lo, hi } = this.range();
      c.setPointerCapture(e.pointerId);
      const ev = this.hitMarker(x, y);
      if (ev) { this.drag = { mode: 'marker', ev, startX: x, moved: false }; return; }
      const xl = this.tToX(Math.max(view.t0, lo), lo, hi);
      const xr = this.tToX(Math.min(view.t1, hi), lo, hi);
      if (Math.abs(x - xl) <= EDGE) this.drag = { mode: 'left', t0: view.t0, t1: view.t1, moved: false };
      else if (Math.abs(x - xr) <= EDGE) this.drag = { mode: 'right', t0: view.t0, t1: view.t1, moved: false };
      else {
        if (x < xl || x > xr) view.centerOn(this.xToT(x, lo, hi));
        this.drag = { mode: 'move', startX: x, t1: view.t1, moved: false };
      }
    });

    c.addEventListener('pointermove', (e) => {
      const x = lx(e);
      const y = ly(e);
      const { lo, hi } = this.range();
      const d = this.drag;
      if (!d) {
        const ev = this.hitMarker(x, y);
        if (ev) {
          const info = describeAnomaly(ev);
          this.app.tip.show(info.title, [info.summary, `+${fmtClock(ev.t, 2)}`], e.clientX, e.clientY);
          c.style.cursor = 'pointer';
        } else {
          this.app.tip.hide();
          const xl = this.tToX(Math.max(view.t0, lo), lo, hi);
          const xr = this.tToX(Math.min(view.t1, hi), lo, hi);
          c.style.cursor = Math.abs(x - xl) <= EDGE || Math.abs(x - xr) <= EDGE ? 'ew-resize' : 'grab';
        }
        return;
      }
      this.app.tip.hide();
      if (d.mode === 'marker') {
        if (Math.abs(x - d.startX) > 3) d.moved = true;
        return;
      }
      if (d.mode === 'move') {
        if (Math.abs(x - d.startX) > 1) d.moved = true;
        view.panTo(d.t1 + ((x - d.startX) / this.plotW()) * (hi - lo));
        c.style.cursor = 'grabbing';
      } else if (d.mode === 'left') {
        d.moved = true;
        view.setWindow(Math.min(this.xToT(x, lo, hi), d.t1 - MIN_SPAN), d.t1);
      } else {
        d.moved = true;
        view.setWindow(d.t0, Math.max(this.xToT(x, lo, hi), d.t0 + MIN_SPAN));
      }
    });

    const end = (e: PointerEvent, cancelled: boolean): void => {
      const d = this.drag;
      this.drag = null;
      if (d && d.mode === 'marker' && !d.moved && !cancelled) this.app.select(d.ev);
      if (c.hasPointerCapture(e.pointerId)) c.releasePointerCapture(e.pointerId);
      c.style.cursor = 'grab';
    };
    c.addEventListener('pointerup', (e) => end(e, false));
    c.addEventListener('pointercancel', (e) => end(e, true));
    c.addEventListener('pointerleave', () => this.app.tip.hide());
    c.addEventListener('dblclick', () => {
      if (this.app.model.mode === 'live') view.goLive();
      else view.fit();
    });
    c.addEventListener(
      'wheel',
      (e) => {
        e.preventDefault();
        if (e.shiftKey || Math.abs(e.deltaX) > Math.abs(e.deltaY)) {
          const { lo, hi } = this.range();
          view.panBy(((e.deltaX || e.deltaY) / this.plotW()) * (hi - lo));
        } else {
          view.zoomAt(view.t0 + view.span / 2, Math.exp(e.deltaY * 0.0022));
        }
      },
      { passive: false },
    );
    c.style.cursor = 'grab';
  }

  // ---- drawing ---------------------------------------------------------------------------------
  render(key: string): void {
    if (this.w < 60 || this.h < 30) return;
    if ((window.devicePixelRatio || 1) !== this.dpr) this.applyDpr();
    const full = `${key}|${this.w}x${this.h}@${this.dpr}`;
    if (full === this.key) return;
    this.key = full;
    const g = this.g;
    g.setTransform(this.dpr, 0, 0, this.dpr, 0, 0);
    g.clearRect(0, 0, this.w, this.h);
    const model = this.app.model;
    const store = model.store;
    const view = this.app.view;
    if (store.hi < 0) return;
    const { lo, hi } = this.range();
    const pw = this.plotW();
    const nb = Math.max(1, Math.floor(pw));

    g.fillStyle = 'rgba(255,255,255,0.03)';
    g.fillRect(PAD, 0, pw, SPARK_H);

    // history sparkline: max per pixel column
    if (this.cpu.length < nb) { this.cpu = new Float32Array(nb); this.gpu = new Float32Array(nb); }
    this.cpu.fill(Number.NaN, 0, nb);
    this.gpu.fill(Number.NaN, 0, nb);
    const cpuCol = store.cols[Ch.CpuTotal];
    const gpuCol = store.cols[Ch.GpuUtil];
    const cap = store.cap;
    const k = nb / (hi - lo);
    for (const r of store.ranges) {
      for (let s = r.a; s <= r.b; s++) {
        const slot = s % cap;
        const px = Math.floor((store.time[slot] - lo) * k);
        if (px < 0 || px >= nb) continue;
        const cv = cpuCol[slot];
        if (cv === cv && !(this.cpu[px] >= cv)) this.cpu[px] = cv;
        const gv = gpuCol[slot];
        if (gv === gv && !(this.gpu[px] >= gv)) this.gpu[px] = gv;
      }
    }
    const bw = pw / nb;
    const yOf = (v: number): number => SPARK_H - 2 - (clamp(v, 0, 100) / 100) * (SPARK_H - 6);
    g.beginPath();
    let open = false;
    let firstX = 0;
    let lastX = 0;
    for (let i = 0; i < nb; i++) {
      const v = this.cpu[i];
      if (v !== v) {
        if (open) { g.lineTo(lastX, SPARK_H - 2); g.lineTo(firstX, SPARK_H - 2); g.closePath(); open = false; }
        continue;
      }
      const x = PAD + (i + 0.5) * bw;
      if (!open) { g.moveTo(x, yOf(v)); firstX = x; open = true; } else g.lineTo(x, yOf(v));
      lastX = x;
    }
    if (open) { g.lineTo(lastX, SPARK_H - 2); g.lineTo(firstX, SPARK_H - 2); g.closePath(); }
    g.fillStyle = withAlpha(C.cpu, 0.28);
    g.fill();
    if (model.hasGpu) {
      g.beginPath();
      let pen = false;
      for (let i = 0; i < nb; i++) {
        const v = this.gpu[i];
        if (v !== v) { pen = false; continue; }
        const x = PAD + (i + 0.5) * bw;
        if (!pen) { g.moveTo(x, yOf(v)); pen = true; } else g.lineTo(x, yOf(v));
      }
      g.strokeStyle = withAlpha(C.gpuUtil, 0.85);
      g.lineWidth = 1;
      g.stroke();
    }

    // run range
    const run = model.runRange();
    if (run) {
      const xa = this.tToX(clamp(run.t0, lo, hi), lo, hi);
      const xb = this.tToX(clamp(run.t1 ?? hi, lo, hi), lo, hi);
      g.fillStyle = 'rgba(118,226,154,0.10)';
      g.fillRect(xa, 0, Math.max(1, xb - xa), LANE_Y + 22);
    }

    // incident markers (critical drawn last so it stays on top)
    const evs = model.anomalies.events;
    const first = model.anomalies.lowerBound(lo);
    for (let sev = 0; sev <= 2; sev++) {
      g.fillStyle = SEV_COLOR[sev];
      for (let i = first; i < evs.length; i++) {
        const e = evs[i];
        if (e.t > hi) break;
        if (e.severity !== sev || !model.filter.matches(e)) continue;
        const x = this.tToX(e.t, lo, hi);
        const y = LANE_Y + 8;
        g.beginPath();
        g.moveTo(x, y - 7);
        g.lineTo(x + 4, y);
        g.lineTo(x, y + 7);
        g.lineTo(x - 4, y);
        g.closePath();
        g.fill();
        if (e.eventId === view.selectedEvent) {
          g.strokeStyle = '#fff';
          g.lineWidth = 1.5;
          g.beginPath();
          g.arc(x, y, 9, 0, Math.PI * 2);
          g.stroke();
        }
      }
    }

    // time labels
    const step = timeStep(hi - lo, pw);
    g.font = FONT_TINY;
    g.fillStyle = C.dim;
    g.textAlign = 'center';
    g.textBaseline = 'alphabetic';
    for (let i = Math.ceil(lo / step); i <= Math.floor(hi / step); i++) {
      const x = this.tToX(i * step, lo, hi);
      if (x < PAD + 14 || x > this.w - PAD - 14) continue;
      g.fillText(fmtClock(i * step, step >= 1 ? 0 : 1), x, this.h - 4);
      g.fillStyle = C.gridFaint;
      g.fillRect(Math.round(x), 0, 1, SPARK_H);
      g.fillStyle = C.dim;
    }

    // view window
    const xl = this.tToX(Math.max(view.t0, lo), lo, hi);
    const xr = this.tToX(Math.min(view.t1, hi), lo, hi);
    g.fillStyle = 'rgba(8,12,20,0.5)';
    g.fillRect(PAD, 0, Math.max(0, xl - PAD), LANE_Y + 22);
    g.fillRect(xr, 0, Math.max(0, this.w - PAD - xr), LANE_Y + 22);
    g.strokeStyle = 'rgba(228,234,245,0.85)';
    g.lineWidth = 1.5;
    g.strokeRect(xl + 0.5, 0.5, Math.max(2, xr - xl - 1), LANE_Y + 21);
    g.fillStyle = 'rgba(228,234,245,0.9)';
    g.fillRect(xl - 1, 12, 3, 22);
    g.fillRect(xr - 2, 12, 3, 22);

    if (view.pinT !== null && view.pinT >= lo && view.pinT <= hi) {
      const x = Math.round(this.tToX(view.pinT, lo, hi)) + 0.5;
      g.strokeStyle = 'rgba(255,255,255,0.6)';
      g.lineWidth = 1;
      g.beginPath();
      g.moveTo(x, 0);
      g.lineTo(x, LANE_Y + 22);
      g.stroke();
    }
  }
}
