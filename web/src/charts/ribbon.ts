import type { App } from '../app';
import { Chart, type Env } from './base';
import { C, FONT_TINY, SEV_COLOR } from '../theme';
import { KIND_IDS, describeAnomaly, kindLane } from '../anomaly';
import { clamp, fmtClock, fmtWall, withAlpha } from '../util';
import type { AnomalyEvent } from '../proto';

const LANE_H = 9;
const LANES = KIND_IDS.length;

/** Anomaly timeline: one lane per incident kind, clickable markers, duration bars. */
export class RibbonChart extends Chart {
  constructor(app: App) {
    super(app, {
      title: 'Incident timeline',
      sub: 'Click a marker to inspect it. Bars show how long each condition had lasted.',
      height: 4 + LANES * LANE_H + 18,
    });
    this.padT = 4;
    this.el.id = 'ribbon';
  }

  private lane(ev: AnomalyEvent): number {
    return clamp(ev.kind - 1, 0, LANES - 1);
  }

  private findEvent(x: number, y: number): AnomalyEvent | null {
    const view = this.app.view;
    const model = this.app.model;
    const evs = model.anomalies.events;
    const pxToSec = view.span / this.plotW();
    const t = this.xToT(x);
    const row = (y - this.plotT()) / LANE_H - 0.5;
    let best: AnomalyEvent | null = null;
    let bestScore = Number.POSITIVE_INFINITY;
    for (let i = model.anomalies.lowerBound(t - 8 * pxToSec); i < evs.length; i++) {
      const e = evs[i];
      if (e.t > t + 8 * pxToSec) break;
      if (!model.filter.matches(e)) continue;
      const dx = Math.abs(e.t - t) / pxToSec;
      const dl = Math.abs(this.lane(e) - row);
      if (dx > 8 || dl > 1.2) continue;
      const score = dx + dl * 4 - e.severity * 0.5;
      if (score < bestScore) { bestScore = score; best = e; }
    }
    return best;
  }

  protected onPlotClick(x: number, y: number): void {
    const ev = this.findEvent(x, y);
    if (ev) this.app.select(ev);
    else super.onPlotClick(x, y);
  }

  protected onHoverMove(x: number, y: number, e: PointerEvent): void {
    const ev = x >= this.plotL() && x <= this.plotR() ? this.findEvent(x, y) : null;
    this.canvas.style.cursor = ev ? 'pointer' : 'crosshair';
    if (!ev) { this.app.tip.hide(); return; }
    const d = describeAnomaly(ev);
    const model = this.app.model;
    const when = model.hello ? `${fmtWall(model.wallMs(ev.t), 1)}  (+${fmtClock(ev.t, 2)})` : `+${fmtClock(ev.t, 2)}`;
    this.app.tip.show(d.title, [d.summary, `${when}, lasted ${ev.durationMs} ms`], e.clientX, e.clientY);
  }

  protected onHoverLeave(): void {
    this.app.tip.hide();
  }

  protected draw(g: CanvasRenderingContext2D, env: Env): void {
    const model = this.app.model;
    const L = this.plotL();
    const R = this.plotR();
    const T = this.plotT();
    const B = this.plotB();

    for (let i = 0; i < LANES; i++) {
      g.fillStyle = i % 2 === 0 ? 'rgba(255,255,255,0.03)' : 'rgba(255,255,255,0.012)';
      g.fillRect(L, T + i * LANE_H, R - L, LANE_H);
    }
    this.drawRunBand(g, env);
    this.drawTimeGrid(g, env);

    g.font = FONT_TINY;
    g.fillStyle = C.dim;
    g.textAlign = 'left';
    g.textBaseline = 'middle';
    for (let i = 0; i < LANES; i++) g.fillText(kindLane(KIND_IDS[i]), L + 6, T + (i + 0.5) * LANE_H + 0.5);

    const evs = model.anomalies.events;
    const selected = this.app.view.selectedEvent;
    g.save();
    g.beginPath();
    g.rect(L, T, R - L, B - T);
    g.clip();
    for (let i = model.anomalies.lowerBound(env.t0 - 15); i < evs.length; i++) {
      const e = evs[i];
      if (e.t > env.t1 + env.span * 0.01) break;
      if (!model.filter.matches(e)) continue;
      const cy = T + (this.lane(e) + 0.5) * LANE_H;
      const color = SEV_COLOR[e.severity] ?? SEV_COLOR[0];
      const x = this.tx(e.t, env);
      const x0 = this.tx(e.t - e.durationMs / 1000, env);
      if (x - x0 > 1) {
        g.fillStyle = withAlpha(color, 0.35);
        g.fillRect(x0, cy - 2, x - x0, 4);
      }
      g.fillStyle = color;
      g.beginPath();
      g.moveTo(x, cy - 4);
      g.lineTo(x + 4, cy);
      g.lineTo(x, cy + 4);
      g.lineTo(x - 4, cy);
      g.closePath();
      g.fill();
      if (e.eventId === selected) {
        g.strokeStyle = '#ffffff';
        g.lineWidth = 1.5;
        g.beginPath();
        g.arc(x, cy, 6.5, 0, Math.PI * 2);
        g.stroke();
      }
    }
    g.restore();
    this.drawCrosshair(g, env);
  }
}
