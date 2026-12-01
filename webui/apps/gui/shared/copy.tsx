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
// A fact value with a copy pill; the pill reports success or failure for a moment, then resets.
export function Copyable({ text }: { text: string }) {
  const value = useRef<HTMLSpanElement>(null);
  const timer = useRef(0);
  const [state, setState] = useState<'' | 'done' | 'failed'>('');
  useEffect(() => () => clearTimeout(timer.current), []);
  const copy = async () => {
    setState(await copyText(text, value.current!) ? 'done' : 'failed');
    clearTimeout(timer.current);
    timer.current = window.setTimeout(() => setState(''), 1500);
  };
  return <><span ref={value}>{text}</span>
    <button class={`ii-copy ${state}`} aria-live="polite" onClick={copy}>{t(state === 'done' ? 'common.copied' : state === 'failed' ? 'common.copyFailed' : 'common.copy')}</button></>;
}
// A path that copies itself when clicked: the shown text may be shortened, the copy is always the full path.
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
    <span ref={value}>{shown}</span>
    {state && <em aria-live="polite">{t(state === 'done' ? 'common.copied' : 'common.copyFailed')}</em>}</button>;
}
