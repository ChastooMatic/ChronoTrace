import type { App } from '../app';
import type { AnomalyEvent } from '../proto';
import { KIND_IDS, describeAnomaly, kindLabel } from '../anomaly';
import { byId, el, fmtClock, fmtWall } from '../util';

const MAX_SHOWN = 250;

export class IncidentFeed {
  private readonly list = byId('feed');
  private readonly detail = byId('inc-detail');
  private readonly filters = byId('inc-filters');
  private readonly countEl = byId('inc-count');
  private key = '';
  private shown = new Map<number, AnomalyEvent>();
  private chips = new Map<number, HTMLButtonElement>();

  constructor(private readonly app: App) {
    const f = app.model.filter;

    const chipRow = el('div', 'chips');
    for (const k of KIND_IDS) {
      const b = el('button', 'chip', kindLabel(k));
      b.type = 'button';
      b.setAttribute('aria-pressed', 'false');
      b.addEventListener('click', () => {
        if (f.kinds.has(k)) f.kinds.delete(k);
        else f.kinds.add(k);
        b.setAttribute('aria-pressed', String(f.kinds.has(k)));
        f.bump();
      });
      this.chips.set(k, b);
      chipRow.append(b);
    }

    const sev = el('select');
    sev.setAttribute('aria-label', 'Minimum severity');
    for (const [v, label] of [['0', 'All severities'], ['1', 'Warning and above'], ['2', 'Critical only']]) {
      const o = el('option', undefined, label);
      o.value = v;
      sev.append(o);
    }
    sev.addEventListener('change', () => { f.minSeverity = Number(sev.value); f.bump(); });

    const search = el('input');
    search.type = 'search';
    search.placeholder = 'Search incidents';
    search.setAttribute('aria-label', 'Search incidents');
    search.addEventListener('input', () => { f.text = search.value.trim().toLowerCase(); f.bump(); });

    const win = el('input');
    win.type = 'checkbox';
    win.addEventListener('change', () => { f.windowOnly = win.checked; f.bump(); });
    const winLabel = el('label', 'check');
    winLabel.append(win, document.createTextNode('Only what is on screen'));

    const row1 = el('div', 'filter-row');
    row1.append(search, sev);
    this.filters.append(chipRow, row1, winLabel);

    this.list.addEventListener('click', (e) => {
      const li = (e.target as HTMLElement).closest('li.inc') as HTMLElement | null;
      const ev = li ? this.shown.get(Number(li.dataset.id)) : undefined;
      if (ev) app.select(ev);
    });
    this.list.addEventListener('keydown', (e) => {
      if (e.key !== 'Enter' && e.key !== ' ') return;
      const li = (e.target as HTMLElement).closest('li.inc') as HTMLElement | null;
      const ev = li ? this.shown.get(Number(li.dataset.id)) : undefined;
      if (ev) { e.preventDefault(); app.select(ev); }
    });
  }

  private when(ev: AnomalyEvent): string {
    const m = this.app.model;
    return m.hello ? `${fmtWall(m.wallMs(ev.t), 1)} (+${fmtClock(ev.t, 2)})` : `+${fmtClock(ev.t, 2)}`;
  }

  refresh(): void {
    const { model, view } = this.app;
    const f = model.filter;
    const wk = f.windowOnly ? `${Math.floor(view.t1 * 2)}:${Math.round(view.span * 10)}` : '';
    const key = `${model.anomalies.version}|${f.version}|${wk}|${view.selectedEvent}|${model.sessionId}`;
    if (key === this.key) return;
    this.key = key;

    const all = model.anomalies.events;
    this.countEl.textContent = String(all.length);
    const out: AnomalyEvent[] = [];
    let total = 0;
    for (let i = all.length - 1; i >= 0; i--) {
      const e = all[i];
      if (!f.matches(e)) continue;
      if (f.windowOnly && (e.t < view.t0 || e.t > view.t1)) continue;
      total++;
      if (out.length < MAX_SHOWN) out.push(e);
    }

    this.shown = new Map(out.map((e) => [e.eventId, e]));
    const frag = document.createDocumentFragment();
    for (const e of out) {
      const d = describeAnomaly(e);
      const li = el('li', `inc sev-${e.severity}${e.eventId === view.selectedEvent ? ' selected' : ''}`);
      li.dataset.id = String(e.eventId);
      li.tabIndex = 0;
      const body = el('div');
      body.append(el('div', 'inc-title', d.title), el('div', 'inc-sum', d.summary));
      const meta = el('div', 'inc-meta');
      meta.append(el('div', undefined, `+${fmtClock(e.t, 1)}`), el('div', undefined, `${e.durationMs} ms`));
      li.append(el('span', 'bar'), body, meta);
      frag.append(li);
    }
    if (!out.length) {
      frag.append(el('li', 'feed-note', all.length ? 'No incidents match these filters.' : 'No incidents so far. They appear here the moment the detector fires.'));
    } else if (total > out.length) {
      frag.append(el('li', 'feed-note', `Showing the newest ${out.length} of ${total} matching incidents.`));
    }
    this.list.replaceChildren(frag);

    // selected incident detail
    this.detail.replaceChildren();
    const sel = view.selectedEvent !== null ? model.anomalies.byId(view.selectedEvent) : undefined;
    if (sel) {
      const d = describeAnomaly(sel);
      const box = el('div', 'detail');
      box.append(el('h4', undefined, d.title), el('div', 'when', `${this.when(sel)}, lasted ${sel.durationMs} ms`));
      const dl = el('dl', 'kv');
      dl.append(el('dt', undefined, 'Affects'), el('dd', undefined, d.target));
      for (const [k, v] of d.metrics) dl.append(el('dt', undefined, k), el('dd', undefined, v));
      dl.append(el('dt', undefined, 'Frame sequence'), el('dd', undefined, sel.sequence.toLocaleString('en-US')));
      const actions = el('div', 'actions');
      const go = el('button', undefined, 'Show on charts');
      go.type = 'button';
      go.addEventListener('click', () => this.app.select(sel));
      const clear = el('button', undefined, 'Clear selection');
      clear.type = 'button';
      clear.addEventListener('click', () => this.app.clearSelection());
      actions.append(go, clear);
      box.append(dl, actions);
      this.detail.append(box);
    }
  }

  reveal(ev: AnomalyEvent): void {
    this.key = '';
    this.refresh();
    const li = this.list.querySelector(`li[data-id="${ev.eventId}"]`);
    if (li) li.scrollIntoView({ block: 'nearest' });
  }
}
