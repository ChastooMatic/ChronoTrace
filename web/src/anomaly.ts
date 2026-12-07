import { AnomalyKind, NO_CORE, Throttle, type AnomalyEvent } from './proto';
import { fmtInt } from './util';

export const KIND_IDS: number[] = [1, 2, 3, 4, 5, 6, 7];

export const KIND_META: Record<number, { label: string; lane: string }> = {
  1: { label: 'Core saturation', lane: 'Core load' },
  2: { label: 'CPU thermal throttle', lane: 'CPU throttle' },
  3: { label: 'GPU thermal throttle', lane: 'GPU thermal' },
  4: { label: 'GPU power throttle', lane: 'GPU power' },
  5: { label: 'Hard fault burst', lane: 'Hard faults' },
  6: { label: 'VRAM spike', lane: 'VRAM' },
  7: { label: 'Micro-stutter', lane: 'Stutter' },
};

export const kindLabel = (k: number): string => KIND_META[k]?.label ?? `Event ${k}`;
export const kindLane = (k: number): string => KIND_META[k]?.lane ?? `Event ${k}`;

const REASONS: Array<[number, string]> = [
  [Throttle.Idle, 'idle clocks'],
  [Throttle.AppClocks, 'application clocks'],
  [Throttle.SwPowerCap, 'software power cap'],
  [Throttle.HwSlowdown, 'hardware slowdown'],
  [Throttle.SyncBoost, 'sync boost'],
  [Throttle.SwThermal, 'software thermal limit'],
  [Throttle.HwThermal, 'hardware thermal limit'],
  [Throttle.HwPowerBrake, 'power brake'],
  [Throttle.DisplayClock, 'display clocks'],
];

export function throttleReasons(mask: number): string[] {
  const out: string[] = [];
  for (const [bit, label] of REASONS) if (mask & bit) out.push(label);
  return out;
}

export interface Described {
  title: string;
  summary: string;
  target: string;
  metrics: Array<[string, string]>;
}

const n0 = (v: number): string => fmtInt(v);
const n1 = (v: number): string => v.toFixed(1);

export function describeAnomaly(ev: AnomalyEvent): Described {
  const v = ev.value;
  const th = ev.threshold;
  const b = ev.baseline;
  switch (ev.kind) {
    case AnomalyKind.CpuCoreSaturation: {
      const all = ev.coreIndex === NO_CORE;
      return {
        title: all ? 'All cores saturated' : `Core ${ev.coreIndex} saturated`,
        target: all ? 'All cores' : `Core ${ev.coreIndex}`,
        summary: `${n0(v)}% load against a ${n0(th)}% trigger; whole CPU at ${n0(b)}%.`,
        metrics: [['Load', `${n1(v)}%`], ['Trigger', `${n1(th)}%`], ['Whole CPU', `${n1(b)}%`]],
      };
    }
    case AnomalyKind.CpuThermalThrottle: {
      const byTemp = v <= 130 && th <= 130;
      return byTemp
        ? {
            title: 'CPU hit its temperature limit',
            target: 'CPU',
            summary: `${n0(v)}\u00b0C against a ${n0(th)}\u00b0C limit; peak clock was ${n0(b)} MHz.`,
            metrics: [['Temperature', `${n1(v)}\u00b0C`], ['Limit', `${n1(th)}\u00b0C`], ['Peak clock', `${n0(b)} MHz`]],
          }
        : {
            title: 'CPU clock collapsed under load',
            target: 'CPU',
            summary: `Clock fell to ${n0(v)} MHz (trigger ${n0(th)} MHz) from a ${n0(b)} MHz peak.`,
            metrics: [['Clock', `${n0(v)} MHz`], ['Trigger', `${n0(th)} MHz`], ['Peak clock', `${n0(b)} MHz`]],
          };
    }
    case AnomalyKind.GpuThermalThrottle: {
      const r = throttleReasons(Math.round(th)).join(', ') || 'thermal slowdown';
      return {
        title: 'GPU thermal throttle',
        target: 'GPU',
        summary: `${n0(v)}\u00b0C with ${r}; SM clock ${n0(b)} MHz.`,
        metrics: [['Temperature', `${n1(v)}\u00b0C`], ['Active reasons', r], ['SM clock', `${n0(b)} MHz`]],
      };
    }
    case AnomalyKind.GpuPowerThrottle: {
      const r = throttleReasons(Math.round(th)).join(', ') || 'power limit';
      return {
        title: 'GPU power throttle',
        target: 'GPU',
        summary: `${n0(v)} W with ${r}; SM clock ${n0(b)} MHz.`,
        metrics: [['Power draw', `${n1(v)} W`], ['Active reasons', r], ['SM clock', `${n0(b)} MHz`]],
      };
    }
    case AnomalyKind.HardFaultBurst:
      return {
        title: 'Hard page fault burst',
        target: 'Memory',
        summary: `${n0(v)} faults/s against a ${n0(th)}/s trigger (baseline ${n0(b)}/s).`,
        metrics: [['Faults per second', n0(v)], ['Trigger', n0(th)], ['Baseline', n0(b)]],
      };
    case AnomalyKind.VramSpike:
      return {
        title: 'VRAM allocation spike',
        target: 'GPU memory',
        summary: `VRAM grew ${n0(v)} MB inside the window (trigger ${n0(th)} MB), from ${n0(b)} MB.`,
        metrics: [['Gained', `${n0(v)} MB`], ['Trigger', `${n0(th)} MB`], ['At window start', `${n0(b)} MB`]],
      };
    case AnomalyKind.MicroStutter:
      return {
        title: 'Micro-stutter',
        target: 'System',
        summary: `Sampler stalled for ${n1(v)} ms (trigger ${n1(th)} ms, nominal ${n1(b)} ms).`,
        metrics: [['Stall', `${n1(v)} ms`], ['Trigger', `${n1(th)} ms`], ['Nominal period', `${n1(b)} ms`]],
      };
    default:
      return {
        title: `Event ${ev.kind}`,
        target: 'Unknown',
        summary: `value ${v}, threshold ${th}, baseline ${b}`,
        metrics: [['Value', String(v)], ['Threshold', String(th)], ['Baseline', String(b)]],
      };
  }
}

export class IncidentFilter {
  kinds = new Set<number>(); // empty = every kind
  minSeverity = 0;
  text = '';
  windowOnly = false;
  version = 0;

  matches(ev: AnomalyEvent): boolean {
    if (this.kinds.size && !this.kinds.has(ev.kind)) return false;
    if (ev.severity < this.minSeverity) return false;
    if (this.text) {
      const d = describeAnomaly(ev);
      const hay = `${d.title} ${d.summary} ${d.target} ${kindLabel(ev.kind)}`.toLowerCase();
      if (!hay.includes(this.text)) return false;
    }
    return true;
  }

  bump(): void {
    this.version++;
  }
}
