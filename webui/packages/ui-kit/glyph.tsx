// Line glyphs for toolbar and key icons, drawn like the settings icons: 24-unit grid, round strokes (theme.css `.glyph`).
// A font symbol would take each system font's size and weight instead.
const GLYPHS = {
  check: '<path d="M5 12.5l4.5 4.5L19 7"/>',
  alert: '<path d="M12 5.5v8M12 18v.01"/>',
  down: '<path d="M6 9l6 6 6-6"/>',
  search: '<circle cx="10.5" cy="10.5" r="6.5"/><path d="M15.5 15.5 20 20"/>',
  // library views: game icons in a grid, game cartridges
  icons: '<rect x="4" y="4" width="6.5" height="6.5" rx="1.8"/><rect x="13.5" y="4" width="6.5" height="6.5" rx="1.8"/><rect x="4" y="13.5" width="6.5" height="6.5" rx="1.8"/><rect x="13.5" y="13.5" width="6.5" height="6.5" rx="1.8"/>',
  cartridge: '<path d="M7 3h10a1 1 0 0 1 1 1v13H6V4a1 1 0 0 1 1-1z"/><path d="M8 17v3.5h8V17"/><rect x="9" y="6" width="6" height="6.5" rx="1"/>',
  // game data: out of the tray, into the tray, back to what was there
  export: '<path d="M12 15V4M7.5 8.5 12 4l4.5 4.5"/><path d="M4 14.5V18a2 2 0 0 0 2 2h12a2 2 0 0 0 2-2v-3.5"/>',
  import: '<path d="M12 4v11M7.5 10.5 12 15l4.5-4.5"/><path d="M4 14.5V18a2 2 0 0 0 2 2h12a2 2 0 0 0 2-2v-3.5"/>',
  undo: '<path d="M8.5 5 4 9.5 8.5 14"/><path d="M4 9.5h10a5.5 5.5 0 0 1 0 11h-3"/>',
  transfer: '<path d="M8 19.5V5M4 9l4-4 4 4M16 4.5V19M12 15l4 4 4-4"/>',
  // game menu entries and the dialogs they open
  play: '<path d="M7.5 5v14l11-7z"/>',
  stop: '<rect x="6" y="6" width="12" height="12" rx="2.5"/>',
  dashboard: '<rect x="3.5" y="3.5" width="7" height="9" rx="1.5"/><rect x="13.5" y="3.5" width="7" height="5" rx="1.5"/><rect x="13.5" y="11.5" width="7" height="9" rx="1.5"/><rect x="3.5" y="15.5" width="7" height="5" rx="1.5"/>',
  keys: '<rect x="2.5" y="6" width="19" height="12" rx="2.5"/><path d="M6.5 10h.01M10.2 10h.01M13.8 10h.01M17.5 10h.01M8 14h8"/>',
  folder: '<path d="M3.5 7A1.5 1.5 0 0 1 5 5.5h4.2L11.4 8H19a1.5 1.5 0 0 1 1.5 1.5v8A1.5 1.5 0 0 1 19 19H5a1.5 1.5 0 0 1-1.5-1.5z"/>',
  info: '<circle cx="12" cy="12" r="8.5"/><path d="M12 11.2v5M12 7.8v.01"/>',
  diagnostics: '<path d="M3 12.5h4l3-7.5 4 14 3-6.5h4"/>',
  erase: '<path d="M8.6 19.5 4 14.9a1.6 1.6 0 0 1 0-2.2l8.3-8.3a1.6 1.6 0 0 1 2.2 0l5.1 5.1a1.6 1.6 0 0 1 0 2.2l-7.8 7.8zM8.2 8.5l7.3 7.3M8.6 19.5H20"/>',
  trash: '<path d="M4.5 7h15M9 7V4.5h6V7M6.3 7l1 12.5h9.4l1-12.5M10.2 11v4.8M13.8 11v4.8"/>',
  // what a game is made of
  file: '<path d="M13.5 3.5H7A1.5 1.5 0 0 0 5.5 5v14A1.5 1.5 0 0 0 7 20.5h10a1.5 1.5 0 0 0 1.5-1.5V8.5z"/><path d="M13.5 3.5v5h5"/>',
  box: '<path d="M12 3.5l8 4.2v8.6l-8 4.2-8-4.2V7.7z"/><path d="M4 7.7l8 4.3 8-4.3M12 12v8.5"/>',
  save: '<path d="M5.5 4h10.3L20 8.2v10.3a1.5 1.5 0 0 1-1.5 1.5h-13A1.5 1.5 0 0 1 4 18.5v-13A1.5 1.5 0 0 1 5.5 4z"/><path d="M8 4v4.5h6V4M7.5 20v-6h9v6"/>',
  copies: '<path d="M12 4l8.5 4.5L12 13 3.5 8.5z"/><path d="M3.5 13.2 12 17.7l8.5-4.5"/>',
  device: '<rect x="7" y="3" width="10" height="18" rx="2.2"/><path d="M11 17.8h2"/>',
  cross: '<path d="M6.5 6.5l11 11M17.5 6.5l-11 11"/>',
  warning: '<path d="M12 4.5 20.5 19h-17z"/><path d="M12 10.5v4M12 16.8v.01"/>',
  reload: '<path d="M20 12a8 8 0 1 1-2.34-5.66L20 8.5"/><path d="M20 3.5v5h-5"/>',
  settings: '<path d="M10.2 5.4 10.4 3.1 13.6 3.1 13.8 5.4 15.4 6.1 17.2 4.6 19.4 6.8 17.9 8.6 18.6 10.2 20.9 10.4 20.9 13.6 18.6 13.8 17.9 15.4 19.4 17.2 17.2 19.4 15.4 17.9 13.8 18.6 13.6 20.9 10.4 20.9 10.2 18.6 8.6 17.9 6.8 19.4 4.6 17.2 6.1 15.4 5.4 13.8 3.1 13.6 3.1 10.4 5.4 10.2 6.1 8.6 4.6 6.8 6.8 4.6 8.6 6.1z"/><circle cx="12" cy="12" r="3"/>',
};
export type GlyphName = keyof typeof GLYPHS;
export function Glyph({ name }: { name: GlyphName }) {
  return <svg class="glyph" viewBox="0 0 24 24" aria-hidden="true" dangerouslySetInnerHTML={{ __html: GLYPHS[name] }} />;
}
