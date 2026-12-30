import type { ComponentChildren } from 'preact';
import { Glyph, type GlyphName } from '../../../packages/ui-kit/glyph';

// Pieces the dialogs about games share. A dialog carries the glyph of the menu entry that opens it.

/** A dialog's glyph and title; `danger` for one that deletes. Children go to the far end. */
export function DialogHead({ glyph, title, danger, children }: { glyph: GlyphName; title: string; danger?: boolean; children?: ComponentChildren }) {
  return <header class="iw-head"><span class={`gd-ic ${danger ? 'danger' : ''}`}><Glyph name={glyph} /></span><h2>{title}</h2>{children}</header>;
}
/** A section's glyph, name, what kind it is and one-line summary. */
export function SectionTitle({ glyph, title, tag, note }: { glyph: GlyphName; title: string; tag?: string; note?: string }) {
  return <div class="iw-title iw-mark"><Glyph name={glyph} /><b>{title}{tag && <span class="gd-tag">{tag}</span>}</b>{note && <small>{note}</small>}</div>;
}
/** What cannot be taken back, or replaces everything. */
export function Warning({ title, text }: { title: string; text: string }) {
  return <div class="rg-warn" role="alert"><Glyph name="warning" /><p><b>{title}</b>{text}</p></div>;
}
/** One thing a dialog can do: its glyph beside its name, what it does and its buttons. */
export function Part({ glyph, name, actions, row, children }: {
  glyph: GlyphName; name: string; actions: ComponentChildren; row?: boolean; children: ComponentChildren;
}) {
  return <div class={`gd-part ${row ? 'gd-row' : ''}`}>
    <span class="gd-ic"><Glyph name={glyph} /></span>
    <div><b>{name}</b>{children}{!row && <div class="gd-links">{actions}</div>}</div>
    {row && <div class="gd-links">{actions}</div>}
  </div>;
}
