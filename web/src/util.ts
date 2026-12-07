export const clamp = (v: number, lo: number, hi: number): number => (v < lo ? lo : v > hi ? hi : v);

export function el<K extends keyof HTMLElementTagNameMap>(tag: K, cls?: string, text?: string): HTMLElementTagNameMap[K] {
  const e = document.createElement(tag);
  if (cls) e.className = cls;
  if (text !== undefined) e.textContent = text;
  return e;
}

export function byId<T extends HTMLElement = HTMLElement>(id: string): T {
  const e = document.getElementById(id);
  if (!e) throw new Error(`missing element #${id}`);
  return e as T;
}

export function setHidden(e: Element, hidden: boolean): void {
  e.classList.toggle('hidden', hidden);
}

export const pad2 = (n: number): string => (n < 10 ? `0${n}` : `${n}`);

// ---- number formatting ---------------------------------------------------------
export const fmtPct = (v: number): string => `${v.toFixed(v < 10 ? 1 : 0)}%`;
export const fmtMHz = (v: number): string => (v >= 1000 ? `${(v / 1000).toFixed(2)} GHz` : `${v.toFixed(0)} MHz`);
export const fmtTemp = (v: number): string => `${v.toFixed(0)}\u00b0C`;
export const fmtGB = (v: number): string => `${v.toFixed(v < 10 ? 1 : 0)} GB`;
export const fmtMB = (v: number): string => (v >= 1024 ? `${(v / 1024).toFixed(1)} GB` : `${v.toFixed(0)} MB`);
export const fmtRate = (v: number): string =>
  v >= 1024 ? `${(v / 1024).toFixed(1)} GB/s` : v >= 100 ? `${v.toFixed(0)} MB/s` : `${v.toFixed(1)} MB/s`;
export const fmtCount = (v: number): string =>
  v >= 1e6 ? `${(v / 1e6).toFixed(1)}M` : v >= 1e4 ? `${(v / 1e3).toFixed(0)}k` : v >= 1e3 ? `${(v / 1e3).toFixed(1)}k` : v.toFixed(0);
export const fmtPerSec = (v: number): string => `${fmtCount(v)}/s`;
export const fmtWatts = (v: number): string => `${v.toFixed(v < 100 ? 1 : 0)} W`;
export const fmtMicros = (v: number): string => (v >= 1000 ? `${(v / 1000).toFixed(1)} ms` : `${v.toFixed(0)} \u00b5s`);
export const fmtQueue = (v: number): string => v.toFixed(v < 10 ? 2 : 1);
export const fmtInt = (v: number): string => Math.round(v).toLocaleString('en-US');

export function fmtClock(t: number, decimals = 0): string {
  const f = Math.pow(10, decimals);
  const r = Math.round(Math.abs(t) * f) / f;
  const h = Math.floor(r / 3600);
  const m = Math.floor((r % 3600) / 60);
  const s = r % 60;
  const sec = decimals > 0 ? s.toFixed(decimals).padStart(decimals + 3, '0') : pad2(Math.floor(s));
  const body = h > 0 ? `${h}:${pad2(m)}:${sec}` : `${m}:${sec}`;
  return t < 0 ? `-${body}` : body;
}

export function fmtWall(ms: number, decimals = 0): string {
  const d = new Date(ms);
  const base = `${pad2(d.getHours())}:${pad2(d.getMinutes())}:${pad2(d.getSeconds())}`;
  return decimals > 0 ? `${base}.${String(d.getMilliseconds()).padStart(3, '0').slice(0, decimals)}` : base;
}

export function fmtDuration(sec: number): string {
  if (!Number.isFinite(sec) || sec < 0) return '\u2014';
  if (sec < 1) return `${Math.round(sec * 1000)} ms`;
  if (sec < 60) return `${sec.toFixed(1)} s`;
  const m = Math.floor(sec / 60);
  const s = Math.round(sec % 60);
  if (m < 60) return `${m}m ${s}s`;
  return `${Math.floor(m / 60)}h ${m % 60}m`;
}

// ---- axis helpers -----------------------------------------------------------------
export function niceCeil(v: number): number {
  if (!(v > 0) || !Number.isFinite(v)) return 1;
  const e = Math.pow(10, Math.floor(Math.log10(v)));
  const f = v / e;
  const n = f <= 1 ? 1 : f <= 2 ? 2 : f <= 2.5 ? 2.5 : f <= 5 ? 5 : 10;
  return n * e;
}

export interface Scale { min: number; max: number; step: number }

export function niceScale(dataMin: number, dataMax: number, zeroBased: boolean, fixedMin?: number, fixedMax?: number, ticks = 4): Scale {
  let lo = fixedMin ?? (zeroBased ? 0 : dataMin);
  let hi = fixedMax ?? dataMax;
  if (!Number.isFinite(lo)) lo = 0;
  if (!Number.isFinite(hi) || hi <= lo) hi = lo + 1;
  if (fixedMin !== undefined && fixedMax !== undefined) return { min: lo, max: hi, step: (hi - lo) / ticks };
  const step = niceCeil((hi - lo) / ticks);
  if (fixedMin === undefined && !zeroBased) lo = Math.floor(lo / step) * step;
  if (fixedMax === undefined) hi = Math.ceil(hi / step) * step;
  if (hi <= lo) hi = lo + step;
  return { min: lo, max: hi, step };
}

const TIME_STEPS = [0.05, 0.1, 0.2, 0.5, 1, 2, 5, 10, 15, 30, 60, 120, 300, 600, 900, 1800, 3600];
export function timeStep(spanSec: number, widthPx: number): number {
  const raw = spanSec / Math.max(1, widthPx / 96);
  for (const s of TIME_STEPS) if (s >= raw) return s;
  return TIME_STEPS[TIME_STEPS.length - 1];
}

export function withAlpha(hex: string, a: number): string {
  const n = parseInt(hex.slice(1), 16);
  return `rgba(${(n >> 16) & 255},${(n >> 8) & 255},${n & 255},${a})`;
}

export function downloadBlob(blob: Blob, name: string): void {
  const url = URL.createObjectURL(blob);
  const a = document.createElement('a');
  a.href = url;
  a.download = name;
  document.body.appendChild(a);
  a.click();
  a.remove();
  setTimeout(() => URL.revokeObjectURL(url), 4000);
}
