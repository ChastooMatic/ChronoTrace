import type { Model } from './model';
import type { View } from './view';
import type { LiveClient } from './net';
import type { AnomalyEvent } from './proto';
import type { Tooltip } from './ui/tooltip';

/** What charts and panels need from the application shell. */
export interface App {
  model: Model;
  view: View;
  client: LiveClient;
  tip: Tooltip;
  select(ev: AnomalyEvent): void;
  clearSelection(): void;
}
