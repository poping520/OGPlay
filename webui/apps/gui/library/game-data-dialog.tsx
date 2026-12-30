import type { ComponentChildren } from 'preact';
import { useEffect, useRef, useState } from 'preact/hooks';
import { Glyph, type GlyphName } from '../../../packages/ui-kit/glyph';
import { rpc, type LibraryItem } from '../shared/rpc';
import { t, uiText } from '../shared/i18n';
import { formatBytes, pause, pickSource } from '../import/import';
import { describeGameData, gameDataPlace, gameDataWarnings, gameDataWorking, type GameDataCandidate, type GameDataItem, type GameDataJob, type GameDataListing } from './game-data';

const SHOWN = 12;

/** The top of a directory as a short list; directories lead on when `open` is given. */
function Entries({ items, count, open, disabled }: { items: GameDataItem[]; count: number; open?: (name: string) => void; disabled?: boolean }) {
  const [all, setAll] = useState(false);
  const shown = all || open ? items : items.slice(0, SHOWN);
  return <ul class="gd-entries">{shown.map(item => <li key={item.name}>
    {open && item.directory
      ? <button disabled={disabled} onClick={() => open(item.name)}><code>{item.name}/</code><small>{describeGameData(item)}</small></button>
      : <span><code>{item.name}{item.directory ? '/' : ''}</code><small>{item.directory ? describeGameData(item) : formatBytes(item.bytes)}</small></span>}</li>)}
    {!all && !open && items.length > SHOWN && <li><button onClick={() => setAll(true)}>{t('gameData.showAll', { n: count })}</button></li>}
    {(all || open) && count > items.length && <li><span>{t('gameData.moreEntries', { n: count - items.length })}</span></li>}
  </ul>;
}

/** One thing the dialog can do: its glyph beside its name, what it does and its buttons. */
function Part({ glyph, name, actions, children }: { glyph: GlyphName; name: string; actions: ComponentChildren; children: ComponentChildren }) {
  return <section class="gd-part">
    <span class="gd-ic"><Glyph name={glyph} /></span>
    <div><b>{name}</b>{children}<div class="gd-links">{actions}</div></div>
  </section>;
}

/** Exports one game's data, imports other data over it and undoes that. `onDone` refreshes the library after its data changed. */
export function GameDataDialog({ item, onDone, onClose }: {
  item: LibraryItem; onDone: () => Promise<unknown>; onClose: () => void;
}) {
  const dialog = useRef<HTMLDialogElement>(null);
  const disposed = useRef(false), locked = useRef(false);
  const [job, setJob] = useState<GameDataJob | null>(null);
  const [error, setError] = useState('');
  const [busy, setBusy] = useState(false);
  const [cancelling, setCancelling] = useState(false);
  const [label, setLabel] = useState('');
  const [chosen, setChosen] = useState(0);
  // The directory being looked at when the user picks the root; null while a recognized one is taken.
  const [listing, setListing] = useState<GameDataListing | null>(null);
  const [accepted, setAccepted] = useState(false);
  const [identity, setIdentity] = useState(true);
  const [undoing, setUndoing] = useState(false);
  const [undone, setUndone] = useState(false);
  useEffect(() => { dialog.current?.showModal(); return () => { disposed.current = true; dialog.current?.close(); }; }, []);

  async function run(action: () => Promise<void>) {
    if (locked.current) return;
    locked.current = true; setBusy(true); setError('');
    try { await action(); }
    catch (reason) { if (!disposed.current) setError(reason instanceof Error ? reason.message : String(reason)); }
    finally { locked.current = false; if (!disposed.current) { setBusy(false); setCancelling(false); } }
  }
  async function follow(result: GameDataJob) {
    for (;;) {
      if (disposed.current) return result;
      setJob(result);
      if (!gameDataWorking(result.state)) break;
      await pause();
      result = await rpc<GameDataJob>('library.game_data.poll', { job: result.job });
    }
    if (result.state === 'failed') { setJob(null); throw new Error(result.failure ? uiText(result.failure) : t('rpc.requestFailed')); }
    if (result.state === 'cancelled') setJob(null);
    return result;
  }
  const exportData = () => run(async () => {
    setUndoing(false); setUndone(false);
    await follow(await rpc<GameDataJob>('library.game_data.export', { installation_id: item.installation_id }));
  });
  const pick = (kind: 'game_data' | 'game_data_directory') => run(async () => {
    const picked = await pickSource(kind);
    if (!picked) return;
    setUndoing(false); setUndone(false); setListing(null); setChosen(0); setAccepted(false); setIdentity(true); setJob(null);
    setLabel(picked.label.split(/[\\/]/).filter(Boolean).pop() ?? picked.label);
    const opened = await follow(await rpc<GameDataJob>('library.game_data.open', { installation_id: item.installation_id, path: picked.path }));
    if (opened.state === 'ready' && !opened.candidates?.length) await browse(opened.job, '');
  });
  async function browse(id: string, directory: string) {
    const next = await rpc<GameDataListing>('library.game_data.list', { job: id, directory });
    setAccepted(false); setListing(next);
  }
  const candidates = job?.state === 'ready' ? job.candidates ?? [] : [];
  const candidate: GameDataCandidate | null = job?.state !== 'ready' ? null : listing ? listing.candidate : candidates[chosen] ?? null;
  const warnings = candidate ? gameDataWarnings(candidate, item) : [];
  const importData = () => run(async () => {
    const other = warnings.some(warning => warning.confirm);
    const result = await follow(await rpc<GameDataJob>('library.game_data.import', {
      job: job!.job, confirmed: true, ...(listing ? { directory: listing.directory } : { candidate: chosen }),
      ...(other ? { allow_other_package: true } : {}), ...(candidate!.identity && !identity ? { keep_identity: true } : {}),
    }));
    if (result.state === 'imported') await onDone();
  });
  const undo = () => run(async () => {
    await rpc('library.game_data.undo', { installation_id: item.installation_id, confirmed: true });
    setJob(null); setUndoing(false); setUndone(true);
    await onDone();
  });
  async function cancel() {
    if (!job) return;
    setCancelling(true);
    try { await rpc('library.game_data.cancel', { job: job.job }); } catch (reason) { if (!disposed.current) setError(String(reason)); }
  }
  async function close() {
    if (locked.current) return;
    // Forgets the opened file; a job that is over has nothing left to cancel.
    if (job?.state === 'ready') await rpc('library.game_data.cancel', { job: job.job }).catch(() => {});
    onClose();
  }

  const working = !!job && gameDataWorking(job.state);
  // A chosen file or folder is looked over on its own; otherwise everything that can be done is listed.
  const review = job?.state === 'ready';
  const progress = job?.progress, percent = progress?.total_bytes ? Math.min(100, Math.floor(progress.copied_bytes / progress.total_bytes * 100)) : null;
  const stage = !working ? '' : job!.state === 'opening' ? t('gameData.reading') : job!.state === 'saving' ? t('gameData.choosePlace')
    : `${t(job!.state === 'exporting' ? 'gameData.exporting' : 'gameData.importing')}${percent === null ? '' : ` ${percent}%`}`;
  const title = t('gameData.title', { name: item.display_name });
  const ready = !!candidate && (!warnings.some(warning => warning.confirm) || accepted);
  const parts = listing?.directory ? listing.directory.split('/') : [];
  const undoable = item.game_data_undo && !undone;

  return <dialog ref={dialog} tabIndex={-1} class="import-wizard" aria-label={title} onCancel={event => { event.preventDefault(); void close(); }}>
    <header class="iw-head gd-head">
      {item.icon ? <img src={item.icon} alt="" /> : <div class="gd-letter" aria-hidden="true">{[...item.display_name][0] ?? '?'}</div>}
      <div><h2>{t('settings.game.gameData')}</h2><p>{item.display_name}</p></div>
    </header>
    <div class="iw-body">
      {job?.state === 'saved' && <p class="gd-text" role="status"><b>{t('gameData.exported')}</b><code>{job.path}</code>{describeGameData({ files: job.files ?? 0, bytes: job.bytes ?? 0 })}</p>}
      {job?.state === 'imported' && <p class="gd-text" role="status"><b>{t('gameData.imported')}</b></p>}
      {undone && <p class="gd-text" role="status"><b>{t('gameData.undone')}</b></p>}
      {!review && <Part glyph="export" name={t('gameData.export')}
        actions={<button disabled={busy || item.running} onClick={() => void exportData()}>{t('gameData.exportZip')}</button>}>
        <p class="gd-text">{t('gameData.exportWhat')}</p>
        <p class="gd-text warn">{t('gameData.exportPrivate')}</p>
      </Part>}
      <Part glyph="import" name={t('gameData.import')} actions={<>
        <button disabled={busy} onClick={() => void pick('game_data')}>{t('gameData.chooseFile')}</button>
        <button disabled={busy} onClick={() => void pick('game_data_directory')}>{t('import.chooseFolder')}</button>
      </>}>
        {review ? <p class="iw-file" title={label}><bdi>{label}</bdi></p> : <p class="gd-text">{t('gameData.importWhat')}</p>}
      </Part>
      {review && <>
        <section class="iw-data">
          <div class="iw-title"><b>{t('gameData.found')}</b><small>{listing ? t('gameData.chooseRoot') : candidate ? describeGameData(candidate) : ''}</small></div>
          {!listing && candidates.length > 1 && <div class="iw-choices" role="radiogroup" aria-label={t('gameData.found')}>{candidates.map((value, index) =>
            <button key={index} role="radio" aria-checked={index === chosen} class={index === chosen ? 'on' : ''} disabled={busy}
              onClick={() => { setChosen(index); setAccepted(false); }}><code>{gameDataPlace(value) || label}</code><small>{formatBytes(value.bytes)}</small></button>)}</div>}
          {!listing && candidates.length === 1 && gameDataPlace(candidates[0]) && <p class="gd-place"><code>{gameDataPlace(candidates[0])}</code></p>}
          {listing && <>
            <nav class="gd-path" aria-label={t('gameData.chooseRoot')}>
              <button disabled={busy || !parts.length} onClick={() => void run(() => browse(job.job, ''))}>{label}</button>
              {parts.map((part, index) => <button key={index} disabled={busy || index === parts.length - 1}
                onClick={() => void run(() => browse(job.job, parts.slice(0, index + 1).join('/')))}>{part}</button>)}
            </nav>
            <p class="gd-text">{t('gameData.chooseRootHint')}</p>
          </>}
          {listing
            ? <Entries key={listing.directory} items={listing.entries} count={listing.entry_count} disabled={busy}
              open={name => void run(() => browse(job.job, [...parts, name].join('/')))} />
            : candidate && <Entries key={chosen} items={candidate.entries} count={candidate.entry_count} />}
          <div class="gd-links">{listing
            ? candidates.length > 0 && <button disabled={busy} onClick={() => { setListing(null); setAccepted(false); }}>{t('gameData.useFound')}</button>
            : <button disabled={busy} onClick={() => void run(() => browse(job.job, ''))}>{t('gameData.chooseOther')}</button>}</div>
        </section>
        {!!job.skipped && <p class="gd-text">{t('gameData.skipped', { n: job.skipped })}</p>}
        {warnings.map(warning => warning.confirm
          ? <label key={warning.text} class="iw-check"><input type="checkbox" checked={accepted} disabled={busy} onChange={event => setAccepted(event.currentTarget.checked)} />
            <span>{warning.text}</span></label>
          : <p key={warning.text} class="gd-text warn">{warning.text}</p>)}
        {candidate?.identity && <label class="iw-check gd-plain"><input type="checkbox" checked={identity} disabled={busy} onChange={event => setIdentity(event.currentTarget.checked)} />
          <span>{t('gameData.identity')}<small>{t('gameData.identityHint')}</small></span></label>}
        <p class="rg-warn"><b>{t('gameData.replacesAll')}</b>{t('gameData.replacesAllHint')}</p>
      </>}
      {undoable && !review && <Part glyph="undo" name={t('gameData.undoTitle')} actions={undoing
        ? <><button disabled={busy} onClick={() => setUndoing(false)}>{t('common.cancel')}</button>
          <button class="danger" disabled={busy} onClick={() => void undo()}>{t('gameData.undoConfirm')}</button></>
        : <button disabled={busy} onClick={() => setUndoing(true)}>{t('gameData.undo')}</button>}>
        <p class="gd-text">{t('gameData.undoHint')}</p>
      </Part>}
    </div>
    <footer class="iw-foot">
      {stage && <p class="iw-stage" role="status"><i class="led running" /><span>{stage}</span></p>}
      {error && <pre role="alert">{error}</pre>}
      {working && job!.state !== 'saving' && <div class={percent === null ? 'iw-bar busy' : 'iw-bar'} role="progressbar" aria-label={title}
        aria-valuemin={0} aria-valuemax={100} aria-valuenow={percent ?? undefined}><i style={percent === null ? undefined : { width: `${percent}%` }} /></div>}
      <div class="modal-actions">
        {working && job!.state !== 'saving'
          ? <button disabled={cancelling} onClick={() => void cancel()}>{t(cancelling ? 'import.cancelling' : 'common.cancel')}</button>
          : <button disabled={busy} onClick={() => void close()}>{t(review ? 'common.cancel' : 'common.close')}</button>}
        {review && <button class="primary" disabled={busy || !ready || item.running} onClick={() => void importData()}>{t('gameData.replace')}</button>}
      </div>
    </footer>
  </dialog>;
}
