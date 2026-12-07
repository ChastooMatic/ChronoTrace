import type { App } from '../app';
import { Chart, type Env } from './base';
import { C, FONT_TINY } from '../theme';
import { withAlpha } from '../util';

export interface StripRow { label: string; mask: number; color: string }
export interface StripOpts {
  title: string;
  sub?: string;
  rows: StripRow[];
  source: 'flags' | 'channel';
  ch?: number;
}

const ROW_H = 15;

/** Logic-analyser style strip: one lane per bit, filled where the bit is set. */
export class StripChart extends Chart {
  private cells = new Uint8Array(0);

  constructor(app: App, private readonly cfg: StripOpts) {
    super(app, { title: cfg.title, sub: cfg.sub, height: cfg.rows.length * ROW_H + 8 + 20 });
    this.padT = 6;
  }

  private valueAt(slot: number): number {
    const store = this.app.model.store;
    return this.cfg.source === 'flags' ? store.flags[slot] : (store.cols[this.cfg.ch ?? 0][slot] | 0);
  }

  protected draw(g: CanvasRenderingContext2D, env: Env): void {
    const store = this.app.model.store;
    const rows = this.cfg.rows;
    const L = this.plotL();
    const R = this.plotR();
    const T = this.plotT();
    const B = this.plotB();
    const plotW = R - L;
    const cols = Math.max(1, Math.floor(plotW));
    const need = rows.length * cols;
    if (this.cells.length < need) this.cells = new Uint8Array(need);
    this.cells.fill(0, 0, need);

    if (store.hi >= 0) {
      const cap = store.cap;
      const s0 = Math.max(store.lo, store.seqForTime(env.t0) - 1);
      const s1 = Math.min(store.hi, store.seqForTime(env.t1));
      const pxPerSec = cols / env.span;
      const period = 1 / env.rate;
      for (let s = s0; s <= s1; s++) {
        const slot = s % cap;
        if (store.seqAt[slot] !== s) continue;
        const val = this.valueAt(slot);
        if (val === 0) continue;
        const t = store.time[slot];
        let pa = Math.floor((t - env.t0) * pxPerSec);
        let pb = Math.floor((t + period - env.t0) * pxPerSec);
        if (pb < 0 || pa >= cols) continue;
        if (pa < 0) pa = 0;
        if (pb >= cols) pb = cols - 1;
        if (pb < pa) pb = pa;
        for (let r = 0; r < rows.length; r++) {
          if (val & rows[r].mask) this.cells.fill(1, r * cols + pa, r * cols + pb + 1);
        }
      }
    }

    const rowH = (B - T) / rows.length;
    this.drawRunBand(g, env);
    this.drawTimeGrid(g, env);

    const sq = store.nearestSeq(env.qt);
    const activeNow = sq >= 0 && Math.abs(store.time[sq % store.cap] - env.qt) <= 0.15 ? this.valueAt(sq % store.cap) : 0;

    g.font = FONT_TINY;
    g.textBaseline = 'middle';
    g.textAlign = 'left';
    for (let r = 0; r < rows.length; r++) {
      const y = T + r * rowH;
      g.fillStyle = r % 2 === 0 ? 'rgba(255,255,255,0.03)' : 'rgba(255,255,255,0.015)';
      g.fillRect(L, y, plotW, rowH);
      g.fillStyle = withAlpha(rows[r].color, 0.9);
      let x = 0;
      while (x < cols) {
        while (x < cols && !this.cells[r * cols + x]) x++;
        if (x >= cols) break;
        const start = x;
        while (x < cols && this.cells[r * cols + x]) x++;
        g.fillRect(L + start, y + 2, Math.max(1.5, x - start), rowH - 4);
      }
      g.fillStyle = activeNow & rows[r].mask ? C.text : C.dim;
      g.fillText(rows[r].label, L + 6, y + rowH / 2 + 0.5);
    }
    this.drawOverlays(g, env);
  }
}
