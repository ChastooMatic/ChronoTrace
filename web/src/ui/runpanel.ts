import type { App } from '../app';
import { AnomalyKind, BOTTLENECK_LABEL, RUN_STATE_LABEL, RunState, type RunStatus, type RunSummary } from '../proto';
import { KIND_IDS, kindLabel } from '../anomaly';
import { byId, el, fmtDuration, fmtInt, fmtMB, fmtPct, fmtRate, fmtTemp, fmtWatts } from '../util';

void AnomalyKind;

function kv(dl: HTMLElement, k: string, v: string): void {
  dl.append(el('dt', undefined, k), el('dd', undefined, v));
}

function summaryBody(app: App, s: RunSummary): HTMLElement {
  const root = el('div');
  const verdict = el('div', 'card');
  verdict.append(el('div', 'verdict', BOTTLENECK_LABEL[s.bottleneck] ?? `Bottleneck ${s.bottleneck}`));
  const meter = el('div', 'meter');
  const fill = el('i');
  fill.style.width = `${Math.min(100, s.confidencePct)}%`;
  meter.append(fill);
  verdict.append(meter, el('div', 'muted', `${s.confidencePct}% confidence`));
  if (s.explanation) verdict.append(el('p', undefined, s.explanation));
  root.append(verdict);

  root.append(el('div', 'section-title', 'Command'));
  root.append(el('div', 'cmd', s.command || '(unknown)'));

  const dl = el('dl', 'kv');
  kv(dl, 'Duration', fmtDuration((s.endNs - s.startNs) / 1e9));
  kv(dl, 'Frames sampled', fmtInt(s.frameCount));
  kv(dl, 'Exit code', String(s.exitCode));
  kv(dl, 'CPU average / peak', `${fmtPct(s.cpuAvgPct)} / ${fmtPct(s.cpuPeakPct)}`);
  kv(dl, 'Hottest core', `Core ${s.hottestCore}, ${fmtPct(s.hottestCoreAvgPct)} average`);
  kv(dl, 'RAM average / peak', `${fmtMB(s.ramAvgMb)} / ${fmtMB(s.ramPeakMb)}`);
  kv(dl, 'Disk peak read / write', `${fmtRate(s.diskReadPeakMbps)} / ${fmtRate(s.diskWritePeakMbps)}`);
  kv(dl, 'Hard page faults', fmtInt(s.hardFaultsTotal));
  if (app.model.hasGpu || s.gpuUtilPeakPct > 0) {
    kv(dl, 'GPU average / peak', `${fmtPct(s.gpuUtilAvgPct)} / ${fmtPct(s.gpuUtilPeakPct)}`);
    kv(dl, 'VRAM peak', fmtMB(s.vramPeakMb));
    kv(dl, 'GPU power average / peak', `${fmtWatts(s.gpuPowerAvgW)} / ${fmtWatts(s.gpuPowerPeakW)}`);
    kv(dl, 'GPU temperature peak', fmtTemp(s.gpuTempPeakC));
    kv(dl, 'GPU energy', `${s.gpuEnergyJoules.toFixed(0)} J (${(s.gpuEnergyJoules / 3600).toFixed(2)} Wh)`);
  }
  root.append(el('div', 'section-title', 'Measurements'), dl);

  root.append(el('div', 'section-title', `Incidents during the run (${s.anomalyTotal})`));
  const bars = el('div', 'bars');
  const max = Math.max(1, ...KIND_IDS.map((k) => s.anomalyByKind[k] ?? 0));
  for (const k of KIND_IDS) {
    const n = s.anomalyByKind[k] ?? 0;
    const row = el('div', 'bar-row');
    const track = el('div', 'track');
    const i = el('i');
    i.style.width = `${(n / max) * 100}%`;
    track.append(i);
    row.append(el('span', 'muted', kindLabel(k)), track, el('b', undefined, String(n)));
    bars.append(row);
  }
  root.append(bars);
  return root;
}

export class RunPanel {
  private readonly root = byId('tab-run');
  private key = '';
  private elapsed: HTMLElement | null = null;
  private modal: HTMLElement | null = null;
  private autoOpened = '';

  constructor(private readonly app: App) {
    app.model.onRun.add(() => { this.key = ''; });
    document.addEventListener('keydown', (e) => { if (e.key === 'Escape') this.closeModal(); });
  }

  closeModal(): void {
    this.modal?.remove();
    this.modal = null;
  }

  openModal(): void {
    const { model, view } = this.app;
    const s = model.runSummary;
    if (!s) return;
    this.closeModal();
    const back = el('div', 'modal-backdrop');
    const box = el('div', 'modal');
    box.setAttribute('role', 'dialog');
    box.setAttribute('aria-modal', 'true');
    box.setAttribute('aria-label', 'Run summary');
    const head = el('div', 'modal-head');
    head.append(el('h2', undefined, 'Run summary'));
    const close = el('button', undefined, 'Close');
    close.type = 'button';
    close.addEventListener('click', () => this.closeModal());
    head.append(close);
    const body = summaryBody(this.app, s);
    const actions = el('div', 'actions modal-actions');
    const show = el('button', undefined, 'Show run on charts');
    show.type = 'button';
    show.addEventListener('click', () => {
      view.setWindow(s.startNs / 1e9 - 0.5, s.endNs / 1e9 + 0.5);
      this.closeModal();
    });
    actions.append(show);
    box.append(head, body, actions);
    back.append(box);
    back.addEventListener('pointerdown', (e) => { if (e.target === back) this.closeModal(); });
    document.getElementById('app')?.append(back);
    this.modal = back;
    close.focus();
  }

  private rebuild(): void {
    const { model } = this.app;
    const st: RunStatus | null = model.runStatus;
    const su = model.runSummary;
    this.elapsed = null;
    this.root.replaceChildren();
    if (!st && !su) {
      const c = el('div', 'card');
      c.append(el('div', 'verdict', 'Not a wrapped run'));
      const p = el('p', 'muted');
      p.append(document.createTextNode('Start a command with '), el('code', undefined, 'chronotrace run -- <command>'), document.createTextNode(' to see its status and a post-mortem summary here.'));
      c.append(p);
      this.root.append(c);
      return;
    }
    if (st) {
      const card = el('div', 'card');
      const label = RUN_STATE_LABEL[st.state] ?? `State ${st.state}`;
      const badge = el('span', `badge ${st.state === RunState.Running ? 'run' : st.state === RunState.LaunchFailed || st.state === RunState.Killed ? 'bad' : ''}`.trim(), label);
      card.append(badge, el('div', 'cmd', st.command || '(unknown)'));
      const dl = el('dl', 'kv');
      kv(dl, 'Process ID', st.pid ? String(st.pid) : '\u2014');
      const dur = el('dd');
      dl.append(el('dt', undefined, st.state === RunState.Running ? 'Running for' : 'Duration'), dur);
      if (st.state === RunState.Running) this.elapsed = dur;
      else dur.textContent = st.endNs ? fmtDuration((st.endNs - st.startNs) / 1e9) : '\u2014';
      if (st.state === RunState.Exited || st.state === RunState.Killed) kv(dl, 'Exit code', String(st.exitCode));
      card.append(dl);
      this.root.append(card);
    }
    if (su) {
      const open = el('button', undefined, 'Open summary window');
      open.type = 'button';
      open.addEventListener('click', () => this.openModal());
      const row = el('div', 'actions');
      row.append(open);
      this.root.append(row, el('div', 'section-title', 'Summary'), summaryBody(this.app, su));
    } else {
      this.root.append(el('p', 'muted', 'The summary appears when the command finishes.'));
    }
  }

  refresh(): void {
    const { model } = this.app;
    const key = `${model.runVersion}|${model.sessionId}`;
    if (key !== this.key) {
      this.key = key;
      this.rebuild();
    }
    const s = model.runSummary;
    if (s) {
      const ak = `${model.sessionId}:${s.startNs}:${s.endNs}`;
      if (ak !== this.autoOpened) {
        this.autoOpened = ak;
        this.openModal();
      }
    }
    const st = model.runStatus;
    if (this.elapsed && st && st.state === RunState.Running) {
      this.elapsed.textContent = fmtDuration(model.store.latestTime() - st.startNs / 1e9);
    }
  }
}
