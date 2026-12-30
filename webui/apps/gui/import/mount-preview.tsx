import { useEffect, useLayoutEffect, useRef, useState } from 'preact/hooks';
import { rpc } from '../shared/rpc';
import { describeData, type DataDirectory } from './import';
import { t } from '../shared/i18n';
import { breakablePath } from '../shared/copy';

/** Host listing of a data directory; null while loading, error text on failure. */
export function useDataDirectory(path: string, pkg = ''): { data: DataDirectory | null; error: string } {
  const [data, setData] = useState<DataDirectory | null>(null);
  const [error, setError] = useState('');
  useEffect(() => {
    setData(null); setError('');
    if (!path) return;
    let current = true;
    rpc<DataDirectory>('library.external.inspect', { path, ...(pkg ? { package: pkg } : {}) })
      .then(value => { if (current) setData(value); })
      .catch(reason => { if (current) setError(reason instanceof Error ? reason.message : String(reason)); });
    return () => { current = false; };
  }, [path, pkg]);
  return { data, error };
}

/** The real top-level entries under a mount. */
function MountTree({ data }: { data: DataDirectory }) {
  const shown = data.entries, hidden = data.entry_count - shown.length;
  return <ul class="iw-tree">
    {shown.map((entry, index) => <li><i>{index === shown.length - 1 && hidden <= 0 ? '└─' : '├─'}</i><code>{breakablePath(entry.name)}{entry.directory ? '/' : ''}</code></li>)}
    {hidden > 0 && <li class="more"><i>└─</i>{t('import.moreItems', { n: hidden })}</li>}
    {!data.entry_count && <li class="more"><i>└─</i>{t('import.emptyFolder')}</li>}
  </ul>;
}

/** The import wizard's mount position: a field that grows to show all of it, heading the tree of what appears there,
 *  so the path is written once. `onReset` is given once the user typed another position. */
export function MountField({ value, error, disabled, data, onInput, onReset }: {
  value: string; error: string | null; disabled: boolean; data: DataDirectory; onInput: (value: string) => void; onReset?: () => void;
}) {
  const area = useRef<HTMLTextAreaElement>(null);
  const fit = () => { const el = area.current; if (el) { el.style.height = 'auto'; el.style.height = `${el.scrollHeight}px`; } };
  useLayoutEffect(fit, [value]);
  useEffect(() => { const observer = new ResizeObserver(fit); if (area.current) observer.observe(area.current); return () => observer.disconnect(); }, []);
  return <div class="iw-place">
    <div class="iw-place-head"><span>{t('common.mountAt')}</span>
      {onReset && <button disabled={disabled} onClick={onReset}>{t('settings.inherit.restoreDefault')}</button>}</div>
    {/* A text field breaks a path inside its names; until it is being edited the same text is drawn over it, broken between them. */}
    <div class={error ? 'iw-path bad' : 'iw-path'}>
      <textarea ref={area} rows={1} value={value} disabled={disabled} aria-label={t('import.dataMountLocation')} aria-invalid={!!error}
        spellcheck={false} autocapitalize="off" autocomplete="off" enterkeyhint="done"
        onInput={event => onInput(event.currentTarget.value.replace(/[\r\n]+/g, ''))}
        onKeyDown={event => { if (event.key === 'Enter') { event.preventDefault(); event.currentTarget.blur(); } }} />
      <span aria-hidden="true">{breakablePath(value)}</span>
    </div>
    {error && <p class="iw-note bad">{error}</p>}
    <MountTree data={data} />
  </div>;
}

/** The data directory's real top-level entries drawn under the guest path they appear at. */
export function MountPreview({ caption, guest, data, error }: {
  caption: string; guest: string; data: DataDirectory | null; error: string;
}) {
  return <figure class="iw-mount" aria-label={t('import.mountPreviewShort')}>
    <figcaption><span>{caption}</span>{data && <small>{describeData(data)}</small>}</figcaption>
    <code class="iw-root">{guest}/</code>
    {error ? <p class="iw-note bad">{error}</p> : !data ? <p class="iw-note">{t('import.readingFolder')}</p> :
      <MountTree data={data} />}
  </figure>;
}
