import { useEffect, useRef, useState } from 'preact/hooks';
import { t } from './i18n';

// Async clipboard first; a WebView without it copies a selection of the shown text instead.
export async function copyText(text: string, source: Element) {
  try { await navigator.clipboard.writeText(text); return true; } catch { /* fall back to a selection copy */ }
  const selection = getSelection();
  if (!selection) return false;
  const range = document.createRange();
  range.selectNodeContents(source);
  selection.removeAllRanges(); selection.addRange(range);
  try { return document.execCommand('copy'); } finally { selection.removeAllRanges(); }
}
/** A path's text with a line break allowed after each separator and dot, so it wraps between names, not inside one. */
export function breakablePath(text: string) {
  return text.split(/([\/\\.])/).flatMap((part, index, parts) => index % 2 && index < parts.length - 2 ? [part, <wbr />] : [part]);
}
// A path or other value that copies itself when clicked: the shown text may be shortened, the copy is always the full text.
export function CopyPath({ text, shown = text }: { text: string; shown?: string }) {
  const value = useRef<HTMLSpanElement>(null);
  const timer = useRef(0);
  const [state, setState] = useState<'' | 'done' | 'failed'>('');
  useEffect(() => () => clearTimeout(timer.current), []);
  const copy = async () => {
    setState(await copyText(text, value.current!) ? 'done' : 'failed');
    clearTimeout(timer.current);
    timer.current = window.setTimeout(() => setState(''), 1500);
  };
  return <button type="button" class={`copy-path ${state}`} title={`${text}\n${t('common.clickToCopy')}`} onClick={copy}>
    <span ref={value}>{breakablePath(shown)}</span>
    {state && <em aria-live="polite">{t(state === 'done' ? 'common.copied' : 'common.copyFailed')}</em>}</button>;
}
