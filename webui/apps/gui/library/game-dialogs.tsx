import { useEffect, useRef, useState } from 'preact/hooks';
import type { ComponentChildren } from 'preact';
import { rpc, type DiagnosticReport, type LibraryApkInfo, type LibraryItem, type LibraryStorage } from '../shared/rpc';
import { apkTargetTags } from '../import/import';
import { externalText, profileText, statuses, storageText, versionLabel } from './library';
import { t } from '../shared/i18n';
import { CopyPath, copyText } from '../shared/copy';
import { FolderRows, relativePath, type FolderPlace } from '../shared/folders';
import { Glyph } from '../../../packages/ui-kit/glyph';
import { DialogHead, Warning } from './dialog-parts';

// Dialogs about one library entry, in the import wizard's console look: the same head, game card and pill buttons.

function useModal() {
  const dialog = useRef<HTMLDialogElement>(null);
  useEffect(() => { const element = dialog.current!; element.showModal(); return () => element.close(); }, []);
  return dialog;
}
function GameCard({ item, children }: { item: LibraryItem; children?: ComponentChildren }) {
  return <div class="iw-game">
    {item.icon ? <img src={item.icon} alt="" /> : <div class="iw-icon" aria-hidden="true">{[...item.display_name][0] ?? '?'}</div>}
    <div><h3>{item.display_name}</h3>{children}</div>
  </div>;
}
// Imported time in the viewer's locale; the host's ISO value stays in the tooltip.
/** A game's data pack as a folder row: inside the game folder (copied) by its relative name, or its own folder (linked). */
export function dataPackPlace(item: LibraryItem, open?: () => void): FolderPlace | undefined {
  const { status, owned, value: path } = item.external;
  if (status === 'not_required' || status === 'unknown' || !path) return undefined;
  return owned ? { label: t('common.dataPack'), name: relativePath(item.game_directory, path), path, open }
    : { label: t('common.dataPack'), name: path, path, outside: true, open };
}
function importedAt(value: string | null) {
  const time = Date.parse(value ?? '');
  if (!value || !Number.isFinite(time)) return value || t('library.info.notRecorded');
  return new Date(time).toLocaleString(undefined, { year: 'numeric', month: '2-digit', day: '2-digit', hour: '2-digit', minute: '2-digit' });
}


/** "更多 › 安装信息": install record, disk usage and directories of one entry. */
export function InstallInfoDialog({ item, busy, openDir, onClose }: {
  item: LibraryItem; busy: boolean; openDir?: (kind: 'game' | 'data' | 'external') => void; onClose: () => void;
}) {
  const dialog = useModal();
  const status = statuses[item.status] ?? { label: 'library.status.unknown', tone: 'warning' };
  const profile = profileText(item), external = externalText(item);
  const hasExternal = item.external.status !== 'not_required';
  // A ready pack's fact names how it is kept; its folder is a directory row below, not repeated here. A copied pack
  // sits in the game folder at its mount path, so only a linked folder states where it mounts.
  const owned = item.external.owned;
  const packReady = item.external.status === 'ready';
  const packPlace = dataPackPlace(item, openDir && (() => openDir('external')));
  // Measured when the dialog opens, since data packs can be large; the list itself stays cheap.
  const [storage, setStorage] = useState<LibraryStorage | 'failed'>();
  // The APK's SDK range and ABIs, the import wizard's tags; read from the installed APK, left out if it cannot be read.
  const [targets, setTargets] = useState<string[]>([]);
  useEffect(() => {
    let live = true;
    rpc<LibraryStorage>('library.storage', { installation_id: item.installation_id })
      .then(value => { if (live) setStorage(value); }, () => { if (live) setStorage('failed'); });
    rpc<LibraryApkInfo>('library.apk_info', { installation_id: item.installation_id })
      .then(value => { if (live) setTargets(apkTargetTags(value)); }, () => {});
    return () => { live = false; };
  }, [item.installation_id]);
  const measured = typeof storage === 'object' ? storage : undefined;
  return <dialog ref={dialog} class="import-wizard install-info" aria-label={t('common.installInfo')} onCancel={event => { event.preventDefault(); onClose(); }}>
    <DialogHead glyph="info" title={t('common.installInfo')}>
      <span class="iw-stage"><i class={`led ${item.running ? 'running' : status.tone}`} />{t(item.running ? 'library.status.running' : status.label)}</span></DialogHead>
    <GameCard item={item}><div class="mono">{versionLabel(item)}</div>
      {(targets.length > 0 || profile) && <ul class="iw-tags">{targets.map(text => <li key={text}>{text}</li>)}
        {profile && <li title={profile.detail}>Profile · {profile.value}</li>}</ul>}</GameCard>
    <dl class="ii-facts">
      {item.installation_id !== item.package && <><dt>{t('library.info.installId')}</dt><dd class="mono">{item.installation_id}</dd></>}
      <dt>{t('library.info.package')}</dt>{item.package ? <dd class="mono"><CopyPath text={item.package} /></dd> : <dd class="mono">{t('library.packageUnavailable')}</dd>}
      <dt>{t('common.dataPack')}</dt>{packReady
        ? <dd>{external.value} · {t(owned ? 'import.mode.copy' : 'import.mode.link')}</dd>
        : <dd>{external.value}<small>{external.detail}</small></dd>}
      {hasExternal && !owned && measured?.external_guest_dir && <><dt>{t('common.mountAt')}</dt><dd class="mono">{measured.external_guest_dir}</dd></>}
      <dt>{t('library.info.importedAt')}</dt><dd title={item.imported_at ?? undefined}>{importedAt(item.imported_at)}</dd>
    </dl>
    <div class={`ii-usage ${hasExternal ? '' : 'two'}`} aria-busy={storage === undefined}>
      <div><small><Glyph name="file" />APK</small><b>{storageText(storage, measured?.apk_bytes, 'library.info.fileMissing')}</b></div>
      {hasExternal && <div><small><Glyph name="box" />{t('common.dataPack')}</small><b>{storageText(storage, measured?.external_bytes, 'library.info.directoryUnavailable')}</b></div>}
      <div><small><Glyph name="save" />{t('library.info.gameData')}</small><b>{storageText(storage, measured?.data_bytes, 'library.info.notCreated')}</b></div>
    </div>
    <FolderRows label={t('library.info.gameDirectory')} path={item.game_directory} busy={busy}
      open={openDir && (() => openDir('game'))}
      places={[{ label: t('settings.game.gameData'), name: `${relativePath(item.game_directory, item.data_directory)}/`, path: item.data_directory,
        open: openDir && (() => openDir('data')) }, ...(packPlace ? [packPlace] : [])]} />
    <div class="modal-actions"><button autoFocus onClick={onClose}>{t('common.close')}</button></div>
  </dialog>;
}

/** What a user attaches to an issue about one entry: shown in full before it is copied, and sent only by pasting it.
 *  The report is too long for a link, so GitHub's form opens with its title and the clipboard carries the rest. */
export function DiagnosticsDialog({ item, canOpenLog, onClose }: { item: LibraryItem; canOpenLog?: boolean; onClose: () => void }) {
  const dialog = useModal();
  const text = useRef<HTMLPreElement>(null);
  const [report, setReport] = useState<DiagnosticReport>();
  const [failure, setFailure] = useState('');
  const [copied, setCopied] = useState<'' | 'done' | 'failed'>('');
  const fail = (reason: unknown) => setFailure(reason instanceof Error ? reason.message : String(reason));
  useEffect(() => {
    let live = true;
    rpc<DiagnosticReport>('library.diagnostic_report', { installation_id: item.installation_id })
      .then(value => { if (live) setReport(value); }, reason => { if (live) fail(reason); });
    return () => { live = false; };
  }, [item.installation_id]);
  // The report is what to look at first, so the dialog itself takes the initial focus instead of a button.
  useEffect(() => dialog.current!.focus(), []);
  const copy = async () => { if (report && text.current) setCopied(await copyText(report.markdown, text.current) ? 'done' : 'failed'); };
  const openIssue = async () => {
    await copy();
    await rpc('library.open_issue', { installation_id: item.installation_id }).catch(fail);
  };
  return <dialog ref={dialog} tabIndex={-1} class="import-wizard diagnostics" aria-label={t('library.diagnostics.title')} onCancel={event => { event.preventDefault(); onClose(); }}>
    <DialogHead glyph="diagnostics" title={t('library.diagnostics.title')} />
    <p class="dg-lead">{t('library.diagnostics.lead', { name: item.display_name })}</p>
    <div class="dg-box">
      <pre ref={text} class="dg-text" tabIndex={0} aria-busy={!report && !failure}>{report?.markdown ?? (failure ? '' : t('library.diagnostics.loading'))}</pre>
      {report && <button class="dg-copy" aria-label={t('library.diagnostics.copy')} title={t('library.diagnostics.copy')} onClick={() => void copy()}>
        <svg class="glyph" viewBox="0 0 24 24" aria-hidden="true">{copied === 'done' ? <path d="M5 12.5l4.5 4.5L19 7" />
          : <><rect x="9" y="9" width="11" height="11" rx="2.5" /><path d="M5.5 15A1.5 1.5 0 0 1 4 13.5v-7A2.5 2.5 0 0 1 6.5 4h7A1.5 1.5 0 0 1 15 5.5" /></>}</svg></button>}
    </div>
    <p class="dg-note" role="status">{failure || (copied === 'done' ? t('library.diagnostics.copied') : copied === 'failed' ? t('library.diagnostics.copyFailed') : '')}</p>
    <div class="modal-actions">
      {canOpenLog && <button onClick={() => void rpc('library.open_dir', { installation_id: item.installation_id, kind: 'log' }).catch(fail)}>{t('library.diagnostics.openLog')}</button>}
      <span class="iw-spacer" />
      <button onClick={onClose}>{t('common.close')}</button>
      <button class="primary" disabled={!report} onClick={() => void openIssue()}>{t('library.diagnostics.openIssue')}</button>
    </div>
  </dialog>;
}

/** "更多 › 删除游戏": identity, what goes and what stays, and the option to delete saves (on by default). */
export function RemoveGameDialog({ item, busy, onConfirm, onClose }: {
  item: LibraryItem; busy: boolean; onConfirm: (deleteSaves: boolean) => void; onClose: () => void;
}) {
  const dialog = useModal();
  const [saves, setSaves] = useState(true);
  return <dialog ref={dialog} class="import-wizard remove-game" aria-label={t('common.deleteGame')} onCancel={event => { event.preventDefault(); if (!busy) onClose(); }}>
    <DialogHead glyph="trash" danger title={t('common.deleteGame')} />
    <GameCard item={item}><div class="mono">{item.installation_id}</div><ul class="iw-tags"><li>{versionLabel(item)}</li></ul></GameCard>
    <div class="rg-scope">
      <div class="rg-col gone"><small><Glyph name="cross" />{t('library.delete.willDelete')}</small><ul>
        <li>{t('library.delete.libraryApk')}</li><li>{t('library.delete.copiedDataPack')}</li><li>{t('library.delete.settingsAndLogs')}</li>{saves && <li>{t('library.delete.saves')}</li>}</ul></div>
      <div class="rg-col kept"><small><Glyph name="check" />{t('library.delete.kept')}</small><ul>
        <li>{t('library.delete.linkedData')}</li><li>{t('library.delete.originalApk')}</li>{!saves && <li>{t('library.delete.savesRestored')}</li>}</ul></div>
    </div>
    {item.builtin_demo && <p class="rg-note">{t('library.demoGameNote')}</p>}
    <label class={`rg-saves ${saves ? 'on' : ''}`}>
      <input type="checkbox" checked={saves} disabled={busy} onChange={event => setSaves(event.currentTarget.checked)} />
      <span><b>{t('library.delete.alsoSaves')}</b>
        <small>{saves ? t('library.delete.savesGone') : t('library.delete.savesStay')}</small></span>
    </label>
    <div class="modal-actions">
      <button autoFocus disabled={busy} onClick={onClose}>{t('common.cancel')}</button>
      <span class="iw-spacer" />
      <button class="danger" disabled={busy} onClick={() => onConfirm(saves)}>{saves ? t('library.delete.withSaves') : t('library.delete.confirm')}</button>
    </div>
  </dialog>;
}

/** 'common.clearGameData': resets the entry's sandbox to how it was at import; always asks, since nothing can bring it back. */
export function ClearDataDialog({ item, busy, onConfirm, onExport, onClose }: {
  item: LibraryItem; busy: boolean; onConfirm: () => void; onExport: () => void; onClose: () => void;
}) {
  const dialog = useModal();
  return <dialog ref={dialog} class="import-wizard remove-game" aria-label={t('common.clearGameData')} onCancel={event => { event.preventDefault(); if (!busy) onClose(); }}>
    <DialogHead glyph="erase" danger title={t('common.clearGameData')} />
    <GameCard item={item}><div class="mono">{item.installation_id}</div><ul class="iw-tags"><li>{versionLabel(item)}</li></ul></GameCard>
    <div class="rg-scope">
      <div class="rg-col gone"><small><Glyph name="cross" />{t('library.clear.willClear')}</small><ul>
        <li>{t('library.clear.saves')}</li><li>{t('library.clear.inGameSettings')}</li><li>{t('library.clear.files')}</li></ul></div>
      <div class="rg-col kept"><small><Glyph name="check" />{t('library.delete.kept')}</small><ul>
        <li>{t('library.clear.gameAndData')}</li><li>{t('library.clear.settingsAndKeys')}</li><li>{t('library.clear.logs')}</li><li>{t('library.clear.deviceId')}</li></ul></div>
    </div>
    <Warning title={t('library.clear.irreversible')} text={t('library.clear.backupHint')} />
    <div class="modal-actions">
      <button autoFocus disabled={busy} onClick={onClose}>{t('common.cancel')}</button>
      <button disabled={busy || item.running} onClick={onExport}>{t('gameData.exportMenu')}</button>
      <span class="iw-spacer" />
      <button class="danger" disabled={busy || item.running} title={item.running ? t('library.clear.running') : undefined} onClick={onConfirm}>{t('library.clear.confirm')}</button>
    </div>
  </dialog>;
}
