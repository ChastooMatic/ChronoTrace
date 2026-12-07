import { el } from '../util';

export class Tooltip {
  private readonly root = el('div', 'tip');

  constructor() {
    this.root.classList.add('hidden');
    document.body.append(this.root);
  }

  show(title: string, lines: string[], x: number, y: number): void {
    this.root.replaceChildren(el('b', undefined, title));
    for (const l of lines) this.root.append(el('span', undefined, l));
    this.root.classList.remove('hidden');
    const r = this.root.getBoundingClientRect();
    let px = x + 14;
    let py = y + 16;
    if (px + r.width > window.innerWidth - 8) px = x - r.width - 14;
    if (py + r.height > window.innerHeight - 8) py = y - r.height - 12;
    this.root.style.left = `${Math.max(4, px)}px`;
    this.root.style.top = `${Math.max(4, py)}px`;
  }

  hide(): void {
    this.root.classList.add('hidden');
  }
}
