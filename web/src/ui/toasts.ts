import type { Model } from '../model';
import { byId, el } from '../util';

export class Toasts {
  constructor(model: Model) {
    const host = byId('toasts');
    model.onToast.add((t) => {
      const node = el('div', `toast ${t.kind === 'info' ? '' : t.kind}`.trim(), t.text);
      host.append(node);
      while (host.children.length > 4) host.firstElementChild?.remove();
      window.setTimeout(() => node.remove(), t.kind === 'error' ? 11000 : 6000);
    });
  }
}
