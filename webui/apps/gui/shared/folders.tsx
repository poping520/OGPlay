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

/** The last name in path: an instance folder's name is its installation id. */
function baseName(path: string) {
  return path.replace(/[\/\\]+$/, '').split(/[\/\\]/).pop() ?? path;
}

/** A place inside the instance folder, by its relative name; `outside` is a folder elsewhere (a linked data pack). */
export interface FolderPlace { label: string; name: string; path: string; note?: string; open?: () => void; outside?: boolean }

// The instance folder reads as the library tag and its own name, since every game shares the library part; the
// tooltip and the copy keep the full path. Folders outside it follow the tree as rows of their own.
// `inLibrary: false` names a folder that is not a game's (the library itself) by its ~/… path instead.
export function FolderRows({ label, path, open, places, busy, inLibrary = true }: {
  label: string; path: string; open?: () => void; places: FolderPlace[]; busy: boolean; inLibrary?: boolean;
}) {
  const row = (place: FolderPlace, kind: string) => <div class={`fr ${kind}`} key={place.label}><span class="fr-label">{place.label}</span>
    <span class="fr-path">{kind === 'root' && !place.outside
      ? <span class="fr-in-lib"><span class="fr-lib">{t('common.library')}</span><span class="fr-sep">/</span><CopyPath text={place.path} shown={place.name} /></span>
      : <CopyPath text={place.path} shown={place.name} />}{place.note && <small>{place.note}</small>}</span>
    {place.open && <button class="fr-btn" disabled={busy} onClick={place.open}>{t('common.open')}</button>}</div>;
  return <div class="folders">
    {row(inLibrary ? { label, path, name: `${baseName(path)}/`, open } : { label, path, name: `${shortPath(path)}/`, open, outside: true }, 'root')}
    {places.filter(place => !place.outside).map(place => row(place, 'place'))}
    {places.filter(place => place.outside).map(place => row({ ...place, name: shortPath(place.name) }, 'root'))}
  </div>;
}
