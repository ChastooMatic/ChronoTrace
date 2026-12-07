import type { App } from '../app';
import { clamp, el, fmtClock, timeStep } from '../util';
import { C, FONT_TINY, SEV_COLOR } from '../theme';

export interface Env {
  t0: number;
  t1: number;
  span: number;
  qt: number; // time the legends read: hover, else pinned, else the right edge
  hover: number | null;
  pin: number | null;
  rate: number;
}

export interface ChartOpts { title: string; sub?: string; height: number }

// Every time chart shares the same horizontal padding so x positions line up
// perfectly and a crosshair is the same pixel column in all of them.
export const PAD_L = 56;
export const PAD_R = 54;

export abstract class Chart {
  readonly el: HTMLElement;
  protected readonly canvas: HTMLCanvasElement;
  protected readonly g: CanvasRenderingContext2D;
  private readonly wrap: HTMLElement;
  w = 0;
  h = 0;
  dpr = 1;
  visible = false;
  hoverY: number | null = null;
  protected padT = 24;
  protected padB = 18;
  private key = '';

  constructor(protected readonly app: App, opts: ChartOpts) {
    this.el = el('article', 'panel chart');
    const head = el('header');
    head.append(el('h3', undefined, opts.title));
    if (opts.sub) head.append(el('span', 'sub', opts.sub));
    this.wrap = el('div', 'canvas-wrap');
    this.wrap.style.height = `${opts.height}px`;
    this.canvas = el('canvas');
    this.wrap.append(this.canvas);
    this.el.append(head, this.wrap);
    this.g = this.canvas.getContext('2d') as CanvasRenderingContext2D;
    new ResizeObserver(() => this.measure()).observe(this.wrap);
    this.bindPointer();
  }

  setHeight(px: number): void {
    this.wrap.style.height = `${px}px`;
  }

  // ---- geometry ----------------------------------------------------------------------
  protected plotL(): number { return PAD_L; }
  protected plotR(): number { return this.w - PAD_R; }
  protected plotT(): number { return this.padT; }
  protected plotB(): number { return this.h - this.padB; }
  protected plotW(): number { return Math.max(1, this.plotR() - this.plotL()); }
  protected tx(t: number, env: Env): number { return this.plotL() + ((t - env.t0) / env.span) * this.plotW(); }
  protected xToT(x: number): number {
    const v = this.app.view;
    return v.t0 + ((x - this.plotL()) / this.plotW()) * v.span;
  }
  private inPlot(x: number): boolean { return x >= this.plotL() && x <= this.plotR(); }

  private measure(): void {
    const r = this.wrap.getBoundingClientRect();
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

  render(env: Env, key: string): void {
    if (!this.visible || this.w < 120 || this.h < 20) return;
    if ((window.devicePixelRatio || 1) !== this.dpr) this.applyDpr();
    const full = `${key}|${this.w}x${this.h}@${this.dpr}`;
    if (full === this.key) return;
    this.key = full;
    const g = this.g;
    g.setTransform(this.dpr, 0, 0, this.dpr, 0, 0);
    g.clearRect(0, 0, this.w, this.h);
    this.draw(g, env);
  }

  protected abstract draw(g: CanvasRenderingContext2D, env: Env): void;

  // ---- interaction ----------------------------------------------------------------------
  protected onPlotClick(x: number, _y: number): void {
    const v = this.app.view;
    const t = this.xToT(x);
    if (v.pinT !== null && Math.abs(v.pinT - t) < (6 / this.plotW()) * v.span) v.pinT = null;
    else v.pinT = t;
    v.bump();
  }
  protected onHoverMove(_x: number, _y: number, _e: PointerEvent): void { /* optional */ }
  protected onHoverLeave(): void { /* optional */ }

  private localX(e: MouseEvent): number { return e.clientX - this.canvas.getBoundingClientRect().left; }
  private localY(e: MouseEvent): number { return e.clientY - this.canvas.getBoundingClientRect().top; }

  private bindPointer(): void {
    const c = this.canvas;
    const view = this.app.view;
    let mode: 'none' | 'pan' | 'select' = 'none';
    let startX = 0;
    let startT1 = 0;
    let moved = false;
    let selA = 0;
    c.style.cursor = 'crosshair';

    c.addEventListener('pointerdown', (e) => {
      if (e.button !== 0) return;
      const x = this.localX(e);
      c.setPointerCapture(e.pointerId);
      startX = x;
      startT1 = view.t1;
      moved = false;
      if (e.shiftKey) {
        mode = 'select';
        selA = this.xToT(x);
        view.selection = { a: selA, b: selA };
      } else {
        mode = 'pan';
      }
      view.bump();
    });

    c.addEventListener('pointermove', (e) => {
      const x = this.localX(e);
      const y = this.localY(e);
      this.hoverY = y;
      if (mode === 'pan') {
        const dx = x - startX;
        if (Math.abs(dx) > 3) moved = true;
        if (moved) {
          view.panTo(startT1 - (dx / this.plotW()) * view.span);
          c.style.cursor = 'grabbing';
        }
      } else if (mode === 'select') {
        view.selection = { a: selA, b: this.xToT(x) };
        moved = true;
      }
      view.hoverT = this.inPlot(x) ? this.xToT(x) : null;
      this.onHoverMove(x, y, e);
      view.bump();
    });

    const finish = (e: PointerEvent, cancelled: boolean): void => {
      const x = this.localX(e);
      const y = this.localY(e);
      if (mode === 'select') {
        const sel = view.selection;
        view.selection = null;
        if (sel && !cancelled && Math.abs(sel.b - sel.a) > (8 / this.plotW()) * view.span) {
          view.setWindow(Math.min(sel.a, sel.b), Math.max(sel.a, sel.b));
        }
      } else if (mode === 'pan' && !moved && !cancelled && this.inPlot(x)) {
        this.onPlotClick(x, y);
      }
      mode = 'none';
      c.style.cursor = 'crosshair';
      if (c.hasPointerCapture(e.pointerId)) c.releasePointerCapture(e.pointerId);
      view.bump();
    };
    c.addEventListener('pointerup', (e) => finish(e, false));
    c.addEventListener('pointercancel', (e) => finish(e, true));

    c.addEventListener('pointerleave', () => {
      if (mode !== 'none') return;
      view.hoverT = null;
      this.hoverY = null;
      this.onHoverLeave();
      view.bump();
    });

    c.addEventListener('dblclick', () => {
      if (this.app.model.mode === 'live') view.goLive();
      else view.fit();
    });

    c.addEventListener(
      'wheel',
      (e) => {
        const x = this.localX(e);
        if (e.ctrlKey || e.metaKey) {
          e.preventDefault();
          view.zoomAt(clamp(this.xToT(x), view.t0, view.t1), Math.exp(e.deltaY * 0.0025));
        } else if (e.shiftKey || Math.abs(e.deltaX) > Math.abs(e.deltaY)) {
          e.preventDefault();
          const d = e.deltaX !== 0 ? e.deltaX : e.deltaY;
          view.panBy((d / this.plotW()) * view.span);
        }
        // plain wheel keeps scrolling the page
      },
      { passive: false },
    );
  }

  // ---- shared decoration ------------------------------------------------------------------
  protected drawRunBand(g: CanvasRenderingContext2D, env: Env): void {
    const r = this.app.model.runRange();
    if (!r) return;
    const L = this.plotL();
    const R = this.plotR();
    const a = Math.max(r.t0, env.t0);
    const b = Math.min(r.t1 ?? env.t1, env.t1);
    if (b <= a) return;
    const x0 = this.tx(a, env);
    const x1 = this.tx(b, env);
    g.save();
    g.fillStyle = 'rgba(118,226,154,0.05)';
    g.fillRect(x0, this.plotT(), x1 - x0, this.plotB() - this.plotT());
    g.strokeStyle = 'rgba(118,226,154,0.38)';
    g.setLineDash([4, 4]);
    g.beginPath();
    if (r.t0 >= env.t0 && x0 > L) { g.moveTo(Math.round(x0) + 0.5, this.plotT()); g.lineTo(Math.round(x0) + 0.5, this.plotB()); }
    if (r.t1 !== null && r.t1 <= env.t1 && x1 < R) { g.moveTo(Math.round(x1) + 0.5, this.plotT()); g.lineTo(Math.round(x1) + 0.5, this.plotB()); }
    g.stroke();
    g.restore();
  }

  protected drawTimeGrid(g: CanvasRenderingContext2D, env: Env, labels = true): void {
    const L = this.plotL();
    const R = this.plotR();
    const T = this.plotT();
    const B = this.plotB();
    const step = timeStep(env.span, R - L);
    const k0 = Math.ceil(env.t0 / step);
    const k1 = Math.floor(env.t1 / step);
    const dec = step >= 1 ? 0 : step >= 0.1 ? 1 : 2;
    g.save();
    g.lineWidth = 1;
    g.strokeStyle = C.gridFaint;
    g.beginPath();
    for (let k = k0; k <= k1; k++) {
      const x = Math.round(this.tx(k * step, env)) + 0.5;
      g.moveTo(x, T);
      g.lineTo(x, B);
    }
    g.stroke();
    if (labels) {
      g.fillStyle = C.dim;
      g.font = FONT_TINY;
      g.textAlign = 'center';
      g.textBaseline = 'alphabetic';
      for (let k = k0; k <= k1; k++) {
        const x = this.tx(k * step, env);
        if (x < L + 14 || x > R - 14) continue;
        g.fillText(fmtClock(k * step, dec), x, this.h - 5);
      }
    }
    g.restore();
  }

  protected drawAnomalyTicks(g: CanvasRenderingContext2D, env: Env): void {
    const model = this.app.model;
    const evs = model.anomalies.events;
    if (!evs.length) return;
    const B = this.plotB();
    const pad = env.span * 0.01;
    g.save();
    for (let i = model.anomalies.lowerBound(env.t0 - pad); i < evs.length; i++) {
      const e = evs[i];
      if (e.t > env.t1 + pad) break;
      if (!model.filter.matches(e)) continue;
      const x = this.tx(e.t, env);
      g.fillStyle = SEV_COLOR[e.severity] ?? SEV_COLOR[0];
      g.globalAlpha = 0.9;
      g.beginPath();
      g.moveTo(x, B - 7);
      g.lineTo(x - 3.5, B - 1);
      g.lineTo(x + 3.5, B - 1);
      g.closePath();
      g.fill();
      if (e.eventId === this.app.view.selectedEvent) {
        g.globalAlpha = 0.8;
        g.strokeStyle = '#ffffff';
        g.beginPath();
        g.moveTo(Math.round(x) + 0.5, this.plotT());
        g.lineTo(Math.round(x) + 0.5, B);
        g.stroke();
      }
    }
    g.restore();
  }

  protected drawCrosshair(g: CanvasRenderingContext2D, env: Env): void {
    const T = this.plotT();
    const B = this.plotB();
    const line = (t: number | null, solid: boolean): void => {
      if (t === null || t < env.t0 || t > env.t1) return;
      const x = Math.round(this.tx(t, env)) + 0.5;
      g.strokeStyle = solid ? 'rgba(255,255,255,0.6)' : 'rgba(255,255,255,0.32)';
      g.setLineDash(solid ? [] : [3, 3]);
      g.beginPath();
      g.moveTo(x, T);
      g.lineTo(x, B);
      g.stroke();
    };
    g.save();
    g.lineWidth = 1;
    line(env.pin, true);
    line(env.hover, false);
    const sel = this.app.view.selection;
    if (sel) {
      const xa = this.tx(Math.min(sel.a, sel.b), env);
      const xb = this.tx(Math.max(sel.a, sel.b), env);
      g.setLineDash([]);
      g.fillStyle = 'rgba(76,201,240,0.16)';
      g.strokeStyle = 'rgba(76,201,240,0.7)';
      g.fillRect(xa, T, xb - xa, B - T);
      g.strokeRect(xa + 0.5, T + 0.5, xb - xa, B - T - 1);
    }
    g.restore();
  }

  protected drawOverlays(g: CanvasRenderingContext2D, env: Env): void {
    this.drawAnomalyTicks(g, env);
    this.drawCrosshair(g, env);
  }
}
