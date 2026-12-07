export const FONT_STACK_UI = '"JetBrainsMono Nerd Font", "JetBrainsMono NF", "JetBrainsMonoNL Nerd Font", "JetBrains Mono", ui-monospace, monospace';
export const FONT_STACK_MONO = '"JetBrainsMono Nerd Font", "JetBrainsMono NF", "JetBrainsMonoNL Nerd Font", "JetBrains Mono", ui-monospace, monospace';
export const FONT_UI = `11px ${FONT_STACK_UI}`;
export const FONT_TINY = `10px ${FONT_STACK_UI}`;
export const FONT_MONO = `10.5px ${FONT_STACK_MONO}`;

// Catppuccin Mocha Canvas Palette
export const C = {
  text: '#cdd6f4',       // Text
  muted: '#a6adc8',      // Subtext0
  dim: '#6c7086',        // Overlay0
  grid: 'rgba(69, 71, 90, 0.55)',       // Surface1
  gridFaint: 'rgba(49, 50, 68, 0.45)',  // Surface0
  cpu: '#89b4fa',        // Blue
  user: '#74c7ec',       // Sapphire
  kernel: '#fab387',     // Peach
  temp: '#f38ba8',       // Red
  ram: '#cba6f7',        // Mauve
  commit: '#f5c2e7',     // Pink
  swap: '#9399b2',       // Overlay2
  pageFaults: '#b4befe', // Lavender
  hardFaults: '#f38ba8', // Red
  diskRead: '#f9e2af',   // Yellow
  diskWrite: '#fab387',  // Peach
  diskQueue: '#f2cdcd',  // Flamingo
  diskBusy: '#eba0ac',   // Maroon
  gpuUtil: '#a6e3a1',    // Green
  gpuMemUtil: '#94e2d5', // Teal
  fan: '#7f849c',        // Overlay1
  smClk: '#a6e3a1',      // Green
  coreClk: '#89dceb',    // Sky
  memClk: '#94e2d5',     // Teal
  vram: '#cba6f7',       // Mauve
  power: '#f9e2af',      // Yellow
  pcieTx: '#89b4fa',     // Blue
  pcieRx: '#b4befe',     // Lavender
  jitter: '#f9e2af',     // Yellow
  cost: '#74c7ec',       // Sapphire
  ctx: '#a6e3a1',        // Green
  run: '#a6e3a1',        // Green
} as const;

export const SEV_COLOR: string[] = [
  '#89b4fa', // Blue (Info)
  '#fab387', // Peach (Warning)
  '#f38ba8', // Red (Critical)
];
export const SEV_LABEL: string[] = ['Info', 'Warning', 'Critical'];