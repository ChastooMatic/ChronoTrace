import './style.css';
import type { App } from './app';
import { Model } from './model';
import { View } from './view';
import { LiveClient } from './net';
import { Tooltip } from './ui/tooltip';
import { Toasts } from './ui/toasts';
import { Toolbar } from './ui/toolbar';
import { IncidentFeed } from './ui/feed';
import { RunPanel } from './ui/runpanel';
import { SessionPanel } from './ui/session';
import { RibbonChart } from './charts/ribbon';
import { Scrubber } from './charts/scrubber';
import { buildDashboard } from './charts/dashboard';
import type { Chart, Env } from './charts/base';
import { loadTraceFile } from './trace';
import type { AnomalyEvent } from './proto';
import { byId, fmtClock, fmtDuration, fmtWall, setHidden } from './util';

const model = new Model();
const view = new View(model);
const tip = new Tooltip();
const client = new LiveClient(model);
new Toasts(model);

let feed: IncidentFeed | null = null;

// ---- side panel tabs ------------------------------------------------------------------
const TABS = ['incidents', 'run', 'session'];
function showTab(name: string): void {
  for (const b of Array.from(document.querySelectorAll<HTMLButtonElement>('.tabs button'))) {
    b.setAttribute('aria-selected', String(b.dataset.tab === name));
  }
  for (const t of TABS) setHidden(byId(`tab-${t}`), t !== name);
}
for (const b of Array.from(document.querySelectorAll<HTMLButtonElement>('.tabs button'))) {
  b.addEventListener('click', () => showTab(b.dataset.tab ?? 'incidents'));
}

const app: App = {
  model,
  view,
  client,
  tip,
  select(ev: AnomalyEvent): void {
    view.selectedEvent = ev.eventId;
    view.pinT = ev.t;
    if (view.span > 120) view.setSpan(20);
    view.centerOn(ev.t);
    showTab('incidents');
    feed?.reveal(ev);
  },
  clearSelection(): void {
    view.selectedEvent = null;
    view.pinT = null;
    view.bump();
  },
};

// ---- charts ---------------------------------------------------------------------------------
const scroll = byId('scroll');
const chartsRoot = byId('charts');
const ribbonSlot = byId('ribbon-slot');
const emptyEl = byId('empty');
const charts: Chart[] = [];
const byEl = new Map<Element, Chart>();
const io = new IntersectionObserver(
  (entries) => {
    for (const e of entries) {
      const c = byEl.get(e.target);
      if (c) c.visible = e.isIntersecting;
    }
  },
  { root: scroll, rootMargin: '160px 0px' },
);
const register = (c: Chart): void => {
  charts.push(c);
  byEl.set(c.el, c);
  io.observe(c.el);
};

const ribbon = new RibbonChart(app);
ribbonSlot.append(ribbon.el);
register(ribbon);
const dash = buildDashboard(app, chartsRoot, register);
const scrubber = new Scrubber(app, byId<HTMLCanvasElement>('scrubber'));

feed = new IncidentFeed(app);
const runPanel = new RunPanel(app);
const session = new SessionPanel(app);

function returnToLive(): void {
  runPanel.closeModal();
  model.enterLive();
  client.start();
}

async function openTrace(file: File): Promise<void> {
  await loadTraceFile(model, file, () => client.stop());
}

const toolbar = new Toolbar(app, { openFile: (f) => void openTrace(f), backToLive: returnToLive });

model.onSession.add(() => {
  dash.onSession();
  view.reset();
  if (model.mode === 'replay') view.fit();
  showTab(model.wrapperMode ? 'run' : 'incidents');
});

// ---- drag and drop of .ctrace files ------------------------------------------------------------
const dropzone = byId('dropzone');
let dragDepth = 0;
const hasFiles = (e: DragEvent): boolean => !!e.dataTransfer && Array.from(e.dataTransfer.types).includes('Files');
window.addEventListener('dragenter', (e) => {
  if (!hasFiles(e)) return;
  e.preventDefault();
  dragDepth++;
  setHidden(dropzone, false);
});
window.addEventListener('dragover', (e) => {
  if (hasFiles(e)) e.preventDefault();
});
window.addEventListener('dragleave', (e) => {
  if (!hasFiles(e)) return;
  dragDepth = Math.max(0, dragDepth - 1);
  if (dragDepth === 0) setHidden(dropzone, true);
});
window.addEventListener('drop', (e) => {
  if (!hasFiles(e)) return;
  e.preventDefault();
  dragDepth = 0;
  setHidden(dropzone, true);
  const f = e.dataTransfer?.files[0];
  if (f) void openTrace(f);
});

// ---- keyboard ----------------------------------------------------------------------------------
document.addEventListener('keydown', (e) => {
  const tag = (e.target as HTMLElement | null)?.tagName;
  if (tag === 'INPUT' || tag === 'TEXTAREA' || tag === 'SELECT') return;
  if (e.ctrlKey || e.metaKey || e.altKey) return;
  const step = view.span * (e.shiftKey ? 0.5 : 0.1);
  switch (e.key) {
    case '+':
    case '=': view.zoomAt(view.t0 + view.span / 2, 0.7); break;
    case '-':
    case '_': view.zoomAt(view.t0 + view.span / 2, 1.4); break;
    case 'ArrowLeft': view.panBy(-step); break;
    case 'ArrowRight': view.panBy(step); break;
    case 'Home': view.panTo(model.store.firstTime() + view.span); break;
    case 'End':
    case 'l':
    case 'L': view.goLive(); break;
    case 'f':
    case 'F': view.fit(); break;
    case ' ':
      if (model.mode === 'replay') toolbar.togglePlay();
      else if (view.follow) { view.follow = false; view.bump(); }
      else view.goLive();
      break;
    case 'Escape': app.clearSelection(); break;
    default: return;
  }
  e.preventDefault();
});

// ---- frame loop -----------------------------------------------------------------------------------
const env: Env = { t0: 0, t1: 0, span: 30, qt: 0, hover: null, pin: null, rate: 100 };
const readout = byId('cursor-readout');
const backfill = byId('backfill');
const statA = byId('stat-a');
const statB = byId('stat-b');
const dockInfo = byId('dock-info');
const emptyTitle = byId('empty-title');
const emptyText = byId('empty-text');

let last = performance.now();
let lastUi = 0;
let lastEnsure = 0;
let wasEmpty: boolean | null = null;
let fpsT = performance.now();
let fpsN = 0;
let fps = 0;

function setText(e: HTMLElement, text: string): void {
  if (e.textContent !== text) e.textContent = text;
}

function updateEmptyState(): void {
  if (model.mode === 'replay') {
    setText(emptyTitle, 'Loading trace');
    setText(emptyText, 'The file has no frames yet.');
    return;
  }
  if (model.conn === 'open') {
    setText(emptyTitle, 'Connected');
    setText(emptyText, 'Waiting for the first frames from the sampler.');
  } else if (model.conn === 'failed') {
    setText(emptyTitle, 'This server cannot be read');
    setText(emptyText, 'Its frame layout differs from this dashboard. Rebuild the server and the dashboard from the same commit.');
  } else {
    setText(emptyTitle, 'Waiting for a ChronoTrace server');
    setText(
      emptyText,
      `Trying ${client.url || 'the page address'}. If the server listens on another address, add ?host=<address:port> to this page's URL, or ?ws=<full ws:// URL> to set the endpoint directly.`,
    );
  }
}

function cursorText(): { text: string; idle: boolean } {
  const t = view.hoverT ?? view.pinT;
  if (t === null) return { text: 'Hover a chart to read values. Ctrl+wheel zooms, drag pans, Shift+drag zooms to a region, double-click jumps to now.', idle: true };
  const store = model.store;
  const sq = store.nearestSeq(t);
  const wall = model.hello ? `${fmtWall(model.wallMs(t), 3)}   ` : '';
  const pinned = view.hoverT === null ? '   (pinned)' : '';
  return { text: `+${fmtClock(t, 2)}   ${wall}${sq >= 0 ? `frame ${sq.toLocaleString('en-US')}` : 'no data here'}${pinned}`, idle: false };
}

function frame(now: number): void {
  const dt = Math.min(0.1, (now - last) / 1000);
  last = now;
  view.tick(dt);

  const store = model.store;
  const empty = store.hi < 0;
  if (empty !== wasEmpty) {
    wasEmpty = empty;
    setHidden(chartsRoot, empty);
    setHidden(ribbonSlot, empty);
    setHidden(emptyEl, !empty);
  }
  if (empty) updateEmptyState();

  if (!empty) {
    env.t0 = view.t0;
    env.t1 = view.t1;
    env.span = view.span;
    env.hover = view.hoverT;
    env.pin = view.pinT;
    env.qt = view.hoverT ?? view.pinT ?? view.t1;
    env.rate = model.hello?.sampleRateHz || 100;
    // Charts only repaint when something they show changed; when the user is looking at
    // history, new live frames do not invalidate them (only backfill / gap fills do).
    const key = `${view.version}|${model.sessionId}|${view.follow ? store.version : store.fillVersion}|${model.anomalies.version}|${model.filter.version}|${model.runVersion}`;
    for (const c of charts) c.render(env, key);
    scrubber.render(`${key}|${store.version}`);
  }

  const c = cursorText();
  setText(readout, c.text);
  readout.classList.toggle('idle', c.idle);

  if (now - lastUi > 100) {
    lastUi = now;
    toolbar.refresh();
    feed?.refresh();
    runPanel.refresh();
    session.refresh(now);

    if (now - fpsT >= 1000) {
      fps = ((model.framesReceived - fpsN) * 1000) / (now - fpsT);
      fpsN = model.framesReceived;
      fpsT = now;
    }
    const prog = model.mode === 'live' ? client.backfillProgress() : null;
    setHidden(backfill, !prog);
    if (prog) setText(backfill, `Loading history: ${prog.received.toLocaleString('en-US')} of ${prog.expected.toLocaleString('en-US')} frames`);

    if (model.mode === 'replay') {
      setText(statA, `${store.count.toLocaleString('en-US')} frames`);
      setText(statB, `${model.anomalies.events.length} incidents`);
    } else {
      setText(statA, model.conn === 'open' ? `${fps.toFixed(0)} frames/s` : '');
      setText(statB, client.rttMs !== null && model.conn === 'open' ? `${client.rttMs.toFixed(0)} ms round trip` : '');
    }
    setText(dockInfo, store.hi >= 0 ? `${fmtDuration(store.latestTime() - store.firstTime())} held, showing ${fmtDuration(view.span)}` : '');

    if (model.mode === 'live' && now - lastEnsure > 250) {
      lastEnsure = now;
      client.ensureViewport(view.t0, view.t1);
    }
  }
  requestAnimationFrame(frame);
}

// ---- go ----------------------------------------------------------------------------------------------
model.enterLive();
client.start();
requestAnimationFrame(frame);
