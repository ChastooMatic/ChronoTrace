import type { App } from '../app';
import { serializeTrace } from '../trace';
import { byId, downloadBlob, setHidden } from '../util';

export interface ToolbarHooks {
  openFile(file: File): void;
  backToLive(): void;
}

const STATE_TEXT: Record<string, string> = {
  connecting: 'Connecting',
  open: 'Connected',
  reconnecting: 'Reconnecting',
  failed: 'Incompatible server',
  replay: 'Offline replay',
};

export class Toolbar {
  private readonly conn = byId('conn');
  private readonly connText = byId('conn-text');
  private readonly mode = byId('mode');
  private readonly modeText = byId('mode-text');
  private readonly live = byId<HTMLButtonElement>('live');
  private readonly play = byId<HTMLButtonElement>('play');
  private readonly back = byId<HTMLButtonElement>('back');
  private readonly exportLink = byId<HTMLAnchorElement>('export');
  private readonly presets = byId('presets');

  constructor(private readonly app: App, hooks: ToolbarHooks) {
    const { view, model } = app;
    const q = new URLSearchParams(location.search);
    const host = q.get('host');
    if (host) this.exportLink.href = `${location.protocol}//${host}/export.ctrace`;

    this.presets.addEventListener('click', (e) => {
      const b = (e.target as HTMLElement).closest('button');
      if (!b) return;
      if (b.dataset.fit) view.fit();
      else view.setSpan(Number(b.dataset.span));
    });
    byId('zoom-in').addEventListener('click', () => view.zoomAt(view.t0 + view.span / 2, 0.6));
    byId('zoom-out').addEventListener('click', () => view.zoomAt(view.t0 + view.span / 2, 1.6));
    this.live.addEventListener('click', () => view.goLive());
    this.play.addEventListener('click', () => this.togglePlay());
    this.back.addEventListener('click', () => hooks.backToLive());

    const file = byId<HTMLInputElement>('file');
    byId('open').addEventListener('click', () => file.click());
    file.addEventListener('change', () => {
      const f = file.files?.[0];
      if (f) hooks.openFile(f);
      file.value = '';
    });

    byId('save').addEventListener('click', () => {
      const s = model.store;
      if (s.hi < 0) { model.toast('There is nothing to save yet.', 'warn'); return; }
      const blob = serializeTrace(model, s.seqForTime(view.t0), Math.min(s.hi, s.seqForTime(view.t1)), true);
      if (!blob) { model.toast('The visible window holds no frames.', 'warn'); return; }
      downloadBlob(blob, `chronotrace-${new Date().toISOString().replace(/[:.]/g, '-')}.ctrace`);
    });
  }

  togglePlay(): void {
    const { view, model } = this.app;
    if (model.mode !== 'replay') return;
    if (view.playing) view.playing = false;
    else {
      if (view.t1 >= model.store.latestTime() - 1e-6) view.panTo(model.store.firstTime() + view.span);
      view.playing = true;
    }
    view.bump();
  }

  refresh(): void {
    const { model, view } = this.app;
    const replay = model.mode === 'replay';
    const state = replay ? 'replay' : model.conn;
    this.conn.dataset.state = state;
    this.connText.textContent = STATE_TEXT[state] ?? state;
    this.conn.title = replay ? model.replayName : model.connDetail;
    const label = replay ? `Replay: ${model.replayName}` : model.wrapperMode ? 'Run mode' : '';
    setHidden(this.mode, label === '');
    this.modeText.textContent = label;
    this.live.classList.toggle('on', view.follow && !replay);
    setHidden(this.live, replay);
    setHidden(this.play, !replay);
    this.play.textContent = view.playing ? 'Pause' : 'Play';
    setHidden(this.back, !replay);
    setHidden(this.exportLink, replay);
    for (const b of Array.from(this.presets.querySelectorAll('button'))) {
      const n = Number(b.dataset.span);
      b.classList.toggle('active', !b.dataset.fit && Math.abs(view.span - n) < 0.5);
    }
  }
}
