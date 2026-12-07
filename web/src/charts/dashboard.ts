import type { App } from '../app';
import type { Chart } from './base';
import { LineChart } from './line';
import { HeatmapChart } from './heatmap';
import { StripChart } from './strip';
import { Ch } from '../store';
import { C } from '../theme';
import { FrameFlag, Throttle } from '../proto';
import { clamp, el, fmtGB, fmtMHz, fmtMicros, fmtPct, fmtPerSec, fmtCount, fmtQueue, fmtRate, fmtTemp, fmtWatts, setHidden } from '../util';

export interface Dashboard {
  charts: Chart[];
  gpuGroup: HTMLElement;
  onSession(): void;
}

const GB = 1 / 1024; // MB -> GB for memory charts

export function buildDashboard(app: App, root: HTMLElement, register: (c: Chart) => void): Dashboard {
  const charts: Chart[] = [];
  const add = <T extends Chart>(parent: HTMLElement, c: T): T => {
    charts.push(c);
    register(c);
    parent.append(c.el);
    return c;
  };
  const group = (title: string): { section: HTMLElement; body: HTMLElement } => {
    const section = el('section', 'group');
    const head = el('h2', 'group-head', title);
    head.tabIndex = 0;
    const toggle = (): void => { section.classList.toggle('collapsed'); };
    head.addEventListener('click', toggle);
    head.addEventListener('keydown', (e) => { if (e.key === 'Enter' || e.key === ' ') { e.preventDefault(); toggle(); } });
    const body = el('div', 'group-body');
    section.append(head, body);
    root.append(section);
    return { section, body };
  };

  // ---- CPU --------------------------------------------------------------------------------
  const cpu = group('CPU');
  add(cpu.body, new LineChart(app, {
    title: 'CPU load',
    sub: 'Share of all cores in use, split into user and kernel time',
    height: 160,
    axes: [{ fmt: fmtPct, min: 0, max: 100 }],
    series: [
      { name: 'Total', ch: Ch.CpuTotal, color: C.cpu, kind: 'area' },
      { name: 'User', ch: Ch.CpuUser, color: C.user, band: false },
      { name: 'Kernel', ch: Ch.CpuKernel, color: C.kernel, band: false },
    ],
  }));
  const heat = add(cpu.body, new HeatmapChart(app));
  add(cpu.body, new LineChart(app, {
    title: 'Clock and temperature',
    sub: 'Frequency on the left, package temperature on the right',
    height: 140,
    axes: [{ fmt: fmtMHz, zero: false }, { fmt: fmtTemp, zero: false }],
    series: [
      { name: 'Clock', ch: Ch.CpuFreq, color: C.cpu },
      { name: 'Temperature', ch: Ch.CpuTemp, color: C.temp, axis: 1 },
    ],
  }));

  // ---- memory ------------------------------------------------------------------------------
  const mem = group('Memory');
  add(mem.body, new LineChart(app, {
    title: 'Memory',
    sub: 'Physical RAM against its total, commit charge and swap',
    height: 160,
    axes: [{ fmt: fmtGB }],
    series: [
      { name: 'RAM total', ch: Ch.RamTotal, color: C.ram, kind: 'limit', scale: GB },
      { name: 'RAM used', ch: Ch.RamUsed, color: C.ram, kind: 'area', scale: GB },
      { name: 'Commit', ch: Ch.CommitUsed, color: C.commit, scale: GB, band: false },
      { name: 'Swap', ch: Ch.SwapUsed, color: C.swap, scale: GB, band: false },
    ],
  }));
  add(mem.body, new LineChart(app, {
    title: 'Page faults',
    sub: 'All faults on the left, the ones that had to wait for the disk on the right',
    height: 140,
    axes: [{ fmt: fmtCount }, { fmt: fmtCount }],
    series: [
      { name: 'All faults', ch: Ch.PageFaults, color: C.pageFaults, kind: 'area', fmt: fmtPerSec },
      { name: 'Hard faults', ch: Ch.HardFaults, color: C.hardFaults, kind: 'bars', axis: 1, fmt: fmtPerSec },
    ],
  }));

  // ---- disk -----------------------------------------------------------------------------------
  const disk = group('Disk');
  add(disk.body, new LineChart(app, {
    title: 'Disk throughput',
    sub: 'Read and write rate across all devices',
    height: 140,
    axes: [{ fmt: fmtRate }],
    series: [
      { name: 'Read', ch: Ch.DiskRead, color: C.diskRead, kind: 'area' },
      { name: 'Write', ch: Ch.DiskWrite, color: C.diskWrite, kind: 'area' },
    ],
  }));
  add(disk.body, new LineChart(app, {
    title: 'Queue depth and busy time',
    sub: 'Average queue on the left, busiest device on the right',
    height: 130,
    axes: [{ fmt: fmtQueue }, { fmt: fmtPct, min: 0, max: 100 }],
    series: [
      { name: 'Queue', ch: Ch.DiskQueue, color: C.diskQueue },
      { name: 'Busy', ch: Ch.DiskBusy, color: C.diskBusy, kind: 'area', axis: 1 },
    ],
  }));

  // ---- GPU ----------------------------------------------------------------------------------------
  const gpu = group('GPU');
  add(gpu.body, new LineChart(app, {
    title: 'GPU utilisation',
    sub: 'Streaming multiprocessor busy time, memory controller and fan',
    height: 150,
    axes: [{ fmt: fmtPct, min: 0, max: 100 }],
    series: [
      { name: 'SM', ch: Ch.GpuUtil, color: C.gpuUtil, kind: 'area' },
      { name: 'Memory', ch: Ch.GpuMemUtil, color: C.gpuMemUtil, band: false },
      { name: 'Fan', ch: Ch.GpuFan, color: C.fan, band: false },
    ],
  }));
  add(gpu.body, new LineChart(app, {
    title: 'GPU clocks',
    height: 140,
    axes: [{ fmt: fmtMHz }],
    series: [
      { name: 'SM', ch: Ch.GpuSmClk, color: C.smClk },
      { name: 'Core', ch: Ch.GpuCoreClk, color: C.coreClk },
      { name: 'Memory', ch: Ch.GpuMemClk, color: C.memClk },
    ],
  }));
  add(gpu.body, new LineChart(app, {
    title: 'VRAM',
    sub: 'Allocated against the card total',
    height: 130,
    axes: [{ fmt: fmtGB }],
    series: [
      { name: 'Total', ch: Ch.VramTotal, color: C.vram, kind: 'limit', scale: GB },
      { name: 'Used', ch: Ch.VramUsed, color: C.vram, kind: 'area', scale: GB },
    ],
  }));
  add(gpu.body, new LineChart(app, {
    title: 'Power and temperature',
    sub: 'Board power on the left, GPU temperature on the right',
    height: 140,
    axes: [{ fmt: fmtWatts }, { fmt: fmtTemp, zero: false }],
    series: [
      { name: 'Power', ch: Ch.GpuPower, color: C.power, kind: 'area' },
      { name: 'Temperature', ch: Ch.GpuTemp, color: C.temp, axis: 1 },
    ],
  }));
  add(gpu.body, new LineChart(app, {
    title: 'PCIe traffic',
    height: 120,
    axes: [{ fmt: fmtRate }],
    series: [
      { name: 'To GPU', ch: Ch.PcieTx, color: C.pcieTx },
      { name: 'From GPU', ch: Ch.PcieRx, color: C.pcieRx },
    ],
  }));
  add(gpu.body, new StripChart(app, {
    title: 'Throttle reasons',
    sub: 'Why the GPU is holding its clocks back',
    source: 'channel',
    ch: Ch.GpuThrottle,
    rows: [
      { label: 'Thermal (software)', mask: Throttle.SwThermal, color: '#ff7a6b' },
      { label: 'Thermal (hardware)', mask: Throttle.HwThermal, color: '#ff4d6d' },
      { label: 'Hardware slowdown', mask: Throttle.HwSlowdown, color: '#ff9f6b' },
      { label: 'Power cap (software)', mask: Throttle.SwPowerCap, color: '#fde047' },
      { label: 'Power brake', mask: Throttle.HwPowerBrake, color: '#fbbf24' },
      { label: 'Application clocks', mask: Throttle.AppClocks, color: '#60a5fa' },
      { label: 'Sync boost', mask: Throttle.SyncBoost, color: '#a78bfa' },
      { label: 'Display clock', mask: Throttle.DisplayClock, color: '#5eead4' },
    ],
  }));

  // ---- sampler -----------------------------------------------------------------------------------------
  const sys = group('Sampler and scheduler');
  add(sys.body, new LineChart(app, {
    title: 'Sampler jitter and cost',
    sub: 'How late each 100 Hz tick woke up and what collecting it cost; context switches on the right',
    height: 150,
    axes: [{ fmt: fmtMicros }, { fmt: fmtCount }],
    series: [
      { name: 'Jitter', ch: Ch.Jitter, color: C.jitter },
      { name: 'Cost', ch: Ch.Cost, color: C.cost },
      { name: 'Context switches', ch: Ch.CtxSwitches, color: C.ctx, axis: 1, fmt: fmtPerSec, band: false },
    ],
  }));
  add(sys.body, new StripChart(app, {
    title: 'Sampler health',
    sub: 'Frames flagged late or that skipped ticks to resynchronise',
    source: 'flags',
    rows: [
      { label: 'Woke late', mask: FrameFlag.Late, color: '#fbbf24' },
      { label: 'Missed ticks', mask: FrameFlag.MissedTicks, color: '#ff5d73' },
    ],
  }));

  return {
    charts,
    gpuGroup: gpu.section,
    onSession(): void {
      const cores = app.model.hello?.coreCount ?? 0;
      heat.setHeight(clamp(cores * 8 + 36, 120, 560));
      setHidden(gpu.section, !app.model.hasGpu);
    },
  };
}
