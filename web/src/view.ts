import type { Model } from './model';
import { clamp } from './util';

export const MIN_SPAN = 0.2;

/** Shared time window, crosshair and selection state for every chart. */
export class View {
  t1 = 0; // right edge, seconds since session start
  span = 30;
  follow = true;
  version = 0;
  hoverT: number | null = null;
  pinT: number | null = null;
  selection: { a: number; b: number } | null = null;
  selectedEvent: number | null = null;
  playing = false;
  speed = 1;

  constructor(private readonly model: Model) {}

  get t0(): number {
    return this.t1 - this.span;
  }

  private get live(): boolean {
    return this.model.mode === 'live';
  }

  bump(): void {
    this.version++;
  }

  maxSpan(): number {
    const s = this.model.store;
    return Math.max(10, (s.latestTime() - s.firstTime()) * 1.02);
  }

  reset(): void {
    this.span = 30;
    this.follow = this.live;
    this.hoverT = null;
    this.pinT = null;
    this.selection = null;
    this.selectedEvent = null;
    this.playing = false;
    this.t1 = this.model.store.latestTime();
    this.bump();
  }

  private clampWindow(): void {
    const s = this.model.store;
    if (s.hi < 0) return;
    const hi = s.latestTime();
    const minT1 = Math.min(s.firstTime() + this.span * 0.1, hi);
    this.t1 = clamp(this.t1, minT1, hi);
  }

  panTo(t1: number): void {
    this.t1 = t1;
    this.clampWindow();
    const hi = this.model.store.latestTime();
    this.follow = this.live && this.t1 >= hi - this.span * 0.003;
    this.bump();
  }

  panBy(dt: number): void {
    this.panTo(this.t1 + dt);
  }

  setSpan(span: number): void {
    this.span = clamp(span, MIN_SPAN, this.maxSpan());
    this.clampWindow();
    this.bump();
  }

  setWindow(a: number, b: number): void {
    this.span = clamp(b - a, MIN_SPAN, this.maxSpan());
    this.panTo(b);
  }

  zoomAt(t: number, factor: number): void {
    const next = clamp(this.span * factor, MIN_SPAN, this.maxSpan());
    const frac = (t - this.t0) / this.span;
    if (!this.follow) this.t1 = t + (1 - frac) * next;
    this.span = next;
    this.clampWindow();
    this.bump();
  }

  centerOn(t: number): void {
    this.panTo(t + this.span / 2);
  }

  goLive(): void {
    this.t1 = this.model.store.latestTime();
    this.follow = this.live;
    this.bump();
  }

  fit(): void {
    const s = this.model.store;
    if (s.hi < 0) return;
    this.span = clamp(s.latestTime() - s.firstTime(), MIN_SPAN, this.maxSpan());
    this.t1 = s.latestTime();
    this.follow = this.live;
    this.bump();
  }

  /** Per-frame update: live following and replay playback. */
  tick(dt: number): void {
    const s = this.model.store;
    if (s.hi < 0) return;
    const before = this.t1;
    const hi = s.latestTime();
    if (this.playing && !this.live) {
      this.t1 += dt * this.speed;
      if (this.t1 >= hi) {
        this.t1 = hi;
        this.playing = false;
      }
    }
    if (this.follow && this.live) this.t1 = hi;
    if (this.t1 !== before) this.version++;
  }
}
