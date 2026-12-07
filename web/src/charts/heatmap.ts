import type { App } from '../app';
import { Chart, type Env } from './base';
import { C, FONT_TINY, FONT_UI, FONT_MONO } from '../theme';

// Flame-style per-core heat strip: one row per logical core, one column per
// pixel, colour = load. Rendered into an ImageData of (device px x cores) and
// scaled up without smoothing so rows stay crisp.
const STOPS: Array<[number, number, number, number]> = [
  [0, 16, 24, 38],
  [0.22, 24, 70, 110],
  [0.5, 31, 163, 160],
  [0.75, 242, 201, 76],
  [1, 255, 77, 77],
];

function buildLut(): Uint32Array {
  const lut = new Uint32Array(256);
  for (let i = 0; i < 256; i++) {
    const f = i / 255;
    let j = 0;
    while (j < STOPS.length - 2 && f > STOPS[j + 1][0]) j++;
    const a = STOPS[j];
    const b = STOPS[j + 1];
    const u = Math.min(1, Math.max(0, (f - a[0]) / (b[0] - a[0])));
    const r = Math.round(a[1] + (b[1] - a[1]) * u);
    const g = Math.round(a[2] + (b[2] - a[2]) * u);
    const bl = Math.round(a[3] + (b[3] - a[3]) * u);
    lut[i] = ((255 << 24) | (bl << 16) | (g << 8) | r) >>> 0; // little-endian RGBA
  }
  return lut;
}
const LUT = buildLut();

export class HeatmapChart extends Chart {
  private readonly off = document.createElement('canvas');
  private readonly offG = this.off.getContext('2d') as CanvasRenderingContext2D;
  private img: ImageData | null = null;
  private edges = new Float64Array(0);

  constructor(app: App) {
    super(app, { title: 'Per-core load', sub: 'One row per logical core. Brighter means busier.', height: 220 });
    this.padT = 24;
  }

  protected draw(g: CanvasRenderingContext2D, env: Env): void {
    const store = this.app.model.store;
    const L = this.plotL();
    const R = this.plotR();
    const T = this.plotT();
    const B = this.plotB();
    const plotW = R - L;
    const plotH = B - T;
    const stride = store.coreStride;
    const cap = store.cap;
    const wd = Math.max(1, Math.floor(plotW * this.dpr));

    if (this.off.width !== wd || this.off.height !== stride) {
      this.off.width = wd;
      this.off.height = stride;
      this.img = null;
    }
    if (!this.img) this.img = this.offG.createImageData(wd, stride);
    const u32 = new Uint32Array(this.img.data.buffer);
    u32.fill(0);

    if (store.hi >= 0) {
      if (this.edges.length < wd + 1) this.edges = new Float64Array(wd + 1);
      for (let c = 0; c <= wd; c++) this.edges[c] = store.seqForTime(env.t0 + (c / wd) * env.span);
      const slots = [0, 0, 0, 0];
      for (let c = 0; c < wd; c++) {
        let sa = this.edges[c];
        let sb = this.edges[c + 1];
        if (sb <= sa) { sa -= 1; sb = sa + 1; } // zoomed in: hold the most recent sample
        const step = Math.max(1, Math.floor((sb - sa) / 3));
        let ns = 0;
        for (let s = sa; s < sb && ns < 4; s += step) if (store.has(s)) slots[ns++] = (s % cap) * stride;
        if (!ns) continue;
        for (let k = 0; k < stride; k++) {
          let m = 0;
          for (let j = 0; j < ns; j++) {
            const q = store.cores[slots[j] + k];
            if (q > m) m = q;
          }
          u32[k * wd + c] = LUT[m];
        }
      }
    }
    this.offG.putImageData(this.img, 0, 0);

    g.fillStyle = 'rgba(0,0,0,0.18)';
    g.fillRect(L, T, plotW, plotH);
    g.save();
    g.imageSmoothingEnabled = false;
    g.drawImage(this.off, 0, 0, wd, stride, L, T, plotW, plotH);
    g.restore();

    this.drawRunBand(g, env);
    this.drawTimeGrid(g, env);

    // row labels
    const rowH = plotH / stride;
    const every = Math.max(1, Math.ceil(10 / rowH));
    g.font = FONT_TINY;
    g.fillStyle = C.muted;
    g.textAlign = 'right';
    g.textBaseline = 'middle';
    for (let k = 0; k < stride; k += every) g.fillText(`C${k}`, L - 7, T + (k + 0.5) * rowH);

    // hovered row + legend
    const hoverRow = this.hoverY !== null && env.hover !== null && this.hoverY >= T && this.hoverY < B ? Math.min(stride - 1, Math.floor((this.hoverY - T) / rowH)) : -1;
    if (hoverRow >= 0) {
      g.strokeStyle = 'rgba(255,255,255,0.75)';
      g.lineWidth = 1;
      g.strokeRect(L + 0.5, T + hoverRow * rowH + 0.5, plotW - 1, Math.max(1, rowH - 1));
    }
    const sq = store.nearestSeq(env.qt);
    let text = '\u2014';
    if (sq >= 0) {
      const base = (sq % cap) * stride;
      if (hoverRow >= 0) {
        text = `Core ${hoverRow}  ${((store.cores[base + hoverRow] * 100) / 255).toFixed(0)}%`;
      } else {
        let hot = 0;
        let hotK = 0;
        for (let k = 0; k < stride; k++) {
          const q = store.cores[base + k];
          if (q > hot) { hot = q; hotK = k; }
        }
        text = `Hottest: core ${hotK}  ${((hot * 100) / 255).toFixed(0)}%`;
      }
    }
    g.textBaseline = 'alphabetic';
    g.textAlign = 'left';
    g.font = FONT_UI;
    g.fillStyle = C.muted;
    g.fillText(hoverRow >= 0 ? 'Under cursor' : 'Now', L, 15);
    g.font = FONT_MONO;
    g.fillStyle = C.text;
    g.fillText(text, L + (hoverRow >= 0 ? 88 : 36), 15);

    // colour scale
    const gw = 90;
    const gx = R - gw;
    const grad = g.createLinearGradient(gx, 0, gx + gw, 0);
    for (let i = 0; i <= 4; i++) {
      const c = LUT[Math.round((i / 4) * 255)];
      grad.addColorStop(i / 4, `rgb(${c & 255},${(c >> 8) & 255},${(c >> 16) & 255})`);
    }
    g.fillStyle = grad;
    g.fillRect(gx, 8, gw, 5);
    g.font = FONT_TINY;
    g.fillStyle = C.dim;
    g.textAlign = 'right';
    g.fillText('0', gx - 5, 14);
    g.textAlign = 'left';
    g.fillText('100%', gx + gw + 5, 14);

    this.drawOverlays(g, env);
  }
}
