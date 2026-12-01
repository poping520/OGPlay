import { CopyPath } from './copy';
import { t } from './i18n';
import './folders.css';

// One instance folder in full, then the places inside it by their relative names, each beside its own open button.

/** A path under the user's home reads as ~/…; the full path stays in the tooltip and the copy. */
export function shortPath(path: string) {
  return path.replace(/^(\/Users|\/home)\/[^/]+(?=\/)/, '~').replace(/^[A-Za-z]:\\Users\\[^\\]+(?=\\)/, '~');
}
/** path below root as root writes it ("storage/"), or path itself when it lies elsewhere. */
export function relativePath(root: string, path: string) {
  for (const separator of ['/', '\\']) {
    const prefix = root.endsWith(separator) ? root : root + separator;
    if (path.startsWith(prefix)) return path.slice(prefix.length);
  }
  return path;
}

export interface FolderPlace { label: string; name: string; path: string; note?: string; open?: () => void }

export function FolderRows({ label, path, open, places, busy }: {
  label: string; path: string; open?: () => void; places: FolderPlace[]; busy: boolean;
}) {
  return <div class="folders">
    <div class="fr root"><span class="fr-label">{label}</span>
      <span class="fr-path"><CopyPath text={path} shown={shortPath(path)} /></span>
      {open && <button class="fr-btn" disabled={busy} onClick={open}>{t('common.open')}</button>}</div>
    {places.map(place => <div class="fr place" key={place.name}><span class="fr-label">{place.label}</span>
      <span class="fr-path"><CopyPath text={place.path} shown={place.name} />{place.note && <small>{place.note}</small>}</span>
      {place.open && <button class="fr-btn" disabled={busy} onClick={place.open}>{t('common.open')}</button>}</div>)}
  </div>;
}
