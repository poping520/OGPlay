import { useEffect, useRef, useState } from 'preact/hooks';
import { rpc } from '../shared/rpc';
import { apkTargetTags, archivePreview, describeData, formatBytes, guestPathError, importingStage, importPercent, importPreset, normalizeGuestPath, pause, pickSource, upload, versionChange, versionText, type ArchiveData, type DataPack, type ExternalMode, type ImportJob } from './import';
import { MountField } from './mount-preview';
import { gameName, t, uiText } from '../shared/i18n';
import { has } from '../shared/features';
import { describeGameData, fromTitanium, gameDataNames, gameDataSource, takesGameData } from '../library/game-data';
import { DialogHead, Part, SectionTitle } from '../library/dialog-parts';
import { Switch } from '../../../packages/ui-kit/switch';
import { Glyph } from '../../../packages/ui-kit/glyph';

// The target choice for another copy; installation ids never start with a space.
const NEW_INSTANCE = ' new';

const MODES: { value: ExternalMode; label: string }[] = [
  { value: 'copy', label: 'import.mode.copy' },
  { value: 'link', label: 'import.mode.link' },
];

export function ImportWizard({ file, defaultExternal = '', onClose, onImported }: {
  file: File | null; defaultExternal?: string; onClose: () => void; onImported: (id: string) => Promise<void>;
}) {
  const dialog = useRef<HTMLDialogElement>(null);
  const activeJob = useRef('');
  const locked = useRef(false);
  const disposed = useRef(false);
  const [job, setJob] = useState<ImportJob | null>(null);
  const [stage, setStage] = useState('');
  const [busy, setBusy] = useState(false);
  const [error, setError] = useState('');
  const [externalGuest, setExternalGuest] = useState('/sdcard');
  // Typed mount positions win over the one inferred from the picked directory.
  const [guestEdited, setGuestEdited] = useState(false);
  const [externalMode, setExternalMode] = useState<ExternalMode>('copy');
  const [committing, setCommitting] = useState(false);
  const [cancelling, setCancelling] = useState(false);
  // Null uses the first matching instance by default; the user may choose another target or a new copy.
  const [targetOverride, setTarget] = useState<string | null>(null);
  const [source, setSource] = useState(file?.name ?? '');
  const [label, setLabel] = useState(file?.name ?? '');
  // Archive parts of no known use the user chose to bring along (mounted under /sdcard).
  const [extras, setExtras] = useState<string[]>([]);
  // A data pack picked apart from the APK (directory or archive), as the host planned it; its data and extras stand
  // in for the APK archive's.
  const [dataPack, setDataPack] = useState<(DataPack & { label: string }) | null>(null);
  const [usePreset, setUsePreset] = useState(true);
  // Null follows the target: game data is taken unless the target has data of its own.
  const [gameDataChoice, setGameDataChoice] = useState<boolean | null>(null);
  // What the user picked as game data, as they know it; what is in it is the job's.
  const [gameDataLabel, setGameDataLabel] = useState('');
  // Touch layout: data copied so far, and the data pack's details as last folded or unfolded by the user.
  const [percent, setPercent] = useState<number | null>(null);
  const [dataOpen, setDataOpen] = useState<boolean | null>(null);
  const summary = job?.summary;
  const archive = summary?.archive ?? null;
  // The data pack comes out of the APK's archive (recognized, or extras chosen); otherwise one may be picked.
  const archiveData = !!archive && !dataPack && (!!archive.data || extras.length > 0);
  const linking = dataPack?.kind === 'directory' && externalMode === 'link';
  const withData = archiveData || !!dataPack;
  const guest = normalizeGuestPath(externalGuest);
  const guestError = withData ? guestPathError(guest) : null;
  const message = (reason: unknown) => reason instanceof Error ? reason.message : String(reason);
  async function poll(result: ImportJob, onPoll?: (job: ImportJob) => void): Promise<ImportJob> {
    while (result.state === 'analyzing' || result.state === 'importing') {
      onPoll?.(result);
      await pause();
      if (disposed.current) throw new Error(t('import.wizardClosed'));
      result = await rpc<ImportJob>('library.job.poll', { job: result.job });
    }
    if (result.state === 'failed') {
      setJob(result);
      setStage(importingStage(result));
      throw new Error(result.failure ? uiText(result.failure) : t('import.failed'));
    }
    return result;
  }
  async function run(action: () => Promise<void>) {
    if (locked.current) return;
    locked.current = true; setBusy(true); setError('');
    try { await action(); } catch (reason) { if (!disposed.current) setError(message(reason)); }
    finally { locked.current = false; if (!disposed.current) setBusy(false); }
  }
  // The wizard shows once there is an APK to read: cancelling the first pick closes it unseen, cancelling a
  // later one keeps what was analyzed.
  async function analyze(dropped: File | null) {
    await run(async () => {
      const picked = dropped ? null : await pickSource('file');
      if (!dropped && !picked) {
        if (!dialog.current?.open) onClose();
        return;
      }
      if (!dialog.current?.open) dialog.current?.showModal();
      if (activeJob.current) await rpc('library.job.cancel', { job: activeJob.current });
      activeJob.current = ''; setJob(null); setTarget(null); setExternalGuest('/sdcard'); setGuestEdited(false); setExternalMode('copy');
      setExtras([]); setDataPack(null); setDataOpen(null); setUsePreset(true); setGameDataChoice(null);
      let initial: ImportJob;
      if (dropped) {
        setStage(t('import.readingDropped'));
        initial = await upload(dropped, id => { activeJob.current = id; }, value => setStage(t('import.readingApk', { percent: value })));
      } else {
        setSource(picked!.path); setLabel(picked!.label); setStage(t('import.analyzingPackage'));
        initial = await rpc<ImportJob>('library.analyze', { path: picked!.path });
        activeJob.current = initial.job;
      }
      setStage(t('import.analyzingApk'));
      const ready = await poll(initial);
      setJob(ready); setStage('');
      // The default data directory is offered once the package is known; failing to read it does not stop the import.
      if (defaultExternal && !ready.summary?.archive?.data) {
        try { await attach(defaultExternal, defaultExternal); }
        catch (reason) { if (!disposed.current) setError(message(reason)); }
      }
    });
  }
  // Another APK from the same archive: analyzed afresh, the archive's data plan follows its package.
  async function chooseApk(apk: string) {
    await run(async () => {
      if (activeJob.current) await rpc('library.job.cancel', { job: activeJob.current });
      activeJob.current = ''; setJob(null); setTarget(null); setExtras([]); setDataPack(null); setDataOpen(null); setGuestEdited(false); setUsePreset(true); setGameDataChoice(null);
      setStage(t('import.analyzingPackage'));
      const initial = await rpc<ImportJob>('library.analyze', { path: source, apk });
      activeJob.current = initial.job;
      setJob(await poll(initial)); setStage('');
    });
  }
  async function close() {
    if (locked.current) return;
    await run(async () => {
      if (activeJob.current && job?.state !== 'imported') await rpc('library.job.cancel', { job: activeJob.current });
      onClose();
    });
  }
  // Copying a data pack can take a while; the host stops it before publication.
  async function cancelImport() {
    if (!activeJob.current || cancelling) return;
    setCancelling(true);
    try { await rpc('library.job.cancel', { job: activeJob.current }); }
    catch (reason) { if (!disposed.current) setError(message(reason)); }
  }
  useEffect(() => {
    void analyze(file);
    return () => { disposed.current = true; dialog.current?.close(); };
  }, []);
  // The mount is the host's plan, or /sdcard once extras come along, until the user types another.
  const planned = dataPack ?? archive;
  useEffect(() => {
    if (planned && !guestEdited) setExternalGuest(extras.length ? '/sdcard' : planned.data?.guest_dir ?? '/sdcard');
  }, [planned, extras, guestEdited]);
  // The host plans the pick for the analyzed package; with nothing recognized in an archive, all of it comes along.
  async function attach(path: string, shown: string) {
    const found = await rpc<DataPack>('library.data_pack', { job: activeJob.current, path });
    setGuestEdited(false); setExternalMode('copy'); setDataOpen(null);
    setExtras(found.data ? [] : found.extras.map(extra => extra.name));
    setDataPack({ ...found, label: shown });
  }
  async function pickData(kind: 'directory' | 'file') {
    await run(async () => {
      setStage(kind === 'directory' ? t('import.readingDataFolder') : t('import.readingDataArchive'));
      try {
        const picked = await pickSource(kind);
        if (picked) await attach(picked.path, picked.label);
      } finally { if (!disposed.current) setStage(''); }
    });
  }
  async function clearData() {
    await run(async () => {
      await rpc('library.data_pack', { job: activeJob.current });
      setDataPack(null); setExtras([]); setGuestEdited(false); setExternalMode('copy'); setDataOpen(null);
    });
  }
  // The host reads the pick for the analyzed package; one it cannot take leaves the job as it was.
  async function pickGameData(kind: 'game_data' | 'game_data_directory') {
    await run(async () => {
      const picked = await pickSource(kind);
      if (!picked) return;
      setStage(t('gameData.reading'));
      try {
        setJob(await poll(await rpc<ImportJob>('library.game_data_pick', { job: activeJob.current, path: picked.path })));
        setGameDataLabel(picked.label);
      } finally { if (!disposed.current) setStage(''); }
    });
  }
  const clearGameData = () => run(async () => { setJob(await rpc<ImportJob>('library.game_data_pick', { job: activeJob.current })); });
  const existing = summary?.existing ?? [];
  const target = targetOverride ?? existing[0]?.installation_id ?? NEW_INSTANCE;
  const replacing = existing.length > 0 && target !== NEW_INSTANCE;
  const preset = summary ? importPreset(summary, replacing ? target : null) : null;
  // Picked on its own it is taken; else the host gives the picked data pack's, else the APK archive's, and there is a choice.
  const pickedGameData = summary?.picked_game_data;
  const gameData = pickedGameData ?? (dataPack ? dataPack.game_data : summary?.game_data);
  const useGameData = !!pickedGameData || !!gameData && (gameDataChoice ?? takesGameData(summary!, replacing));
  // Whether an overwrite, chosen or not yet, would also replace the game's data.
  const replacesSaves = !!pickedGameData || !!gameData && gameDataChoice === true;
  const canImport = summary && job?.state === 'ready' && !guestError &&
    (!dataPack || !!dataPack.data || extras.length > 0);
  // What the host made of the picked data pack, shown above its mount.
  const packNote = (pack: DataPack): [string, string] => {
    if (pack.kind === 'archive')
      return pack.data ? ['', t('import.dataFoundInArchive')] : ['', t('import.noDataAllToSdcard')];
    if (!pack.package) return ['warn', t('import.noPackageFolder', { package: summary?.package ?? '' })];
    if (pack.package.toLowerCase() !== summary?.package.toLowerCase())
      return ['warn', t('import.packageFolderDiffers', { found: pack.package })];
    return ['', t('import.packageFolderFound', { package: pack.package })];
  };
  const extrasList = (from: ArchiveData, caption: string) => from.extras.length > 0 && <div class="iw-extras">
    <SectionTitle glyph="folder" title={t('import.otherContents')} note={t(caption)} />
    {from.extras.map(extra => <label key={extra.name} class="iw-check">
      <input type="checkbox" checked={extras.includes(extra.name)} disabled={busy}
        onChange={event => { const on = event.currentTarget.checked; setExtras(list => on ? [...list, extra.name] : list.filter(name => name !== extra.name)); }} />
      <span><code>{extra.name}</code>{t('import.dataFileCount', { n: extra.files, size: formatBytes(extra.bytes) })}</span></label>)}
  </div>;
  const chosenLabel = dataPack?.label ?? '';
  const led = error || job?.state === 'failed' ? 'danger' : committing || busy ? 'running' : summary ? 'ready' : '';
  const sourceName = label.split(/[\\/]/).pop();
  const apkChoices = archive && archive.apks.length > 1 && <>
    <SectionTitle glyph="file" title={t('import.package')} note={t('import.archiveApkCount', { n: archive.apks.length })} />
    <div class="iw-choices" role="radiogroup" aria-label={t('import.chooseImportApk')}>{archive.apks.map(item =>
      <button key={item.path} role="radio" aria-checked={item.path === archive.apk} class={item.path === archive.apk ? 'on' : ''} disabled={busy}
        onClick={() => { if (item.path !== archive.apk) void chooseApk(item.path); }}>
        <code>{item.path}</code><small>{formatBytes(item.size)}</small></button>)}</div>
  </>;
  const presetSection = preset && <section class="iw-data iw-preset">
    <SectionTitle glyph="device" title={t('setting.device_preset.label')} note={t('devicePreset.madeForTegra')} />
    <label class="iw-switch"><span><b>{preset.label}</b><small>{t('import.useDevicePreset')}</small></span>
      <Switch on={usePreset} disabled={busy} onChange={setUsePreset} /></label>
  </section>;
  const gameDataContents = gameData ? gameDataNames(gameData) : { names: [], more: 0 };
  const overwritesGameData = replacing || !!summary?.saves_kept;
  const gameDataTag = gameData && fromTitanium(gameData, pickedGameData ? gameDataLabel : '') ? t('gameData.titanium') : '';
  const gameDataFacts = gameData && <dl class="gd-facts">
    {(gameData.archive || !pickedGameData) && <><dt>{t('gameData.source')}</dt><dd title={gameData.archive || gameData.root}>{gameDataSource(gameData)}</dd></>}
    <dt>{t('gameData.contents')}</dt><dd>{gameDataContents.names.map(name => <span key={name}>{name}</span>)}
      {gameDataContents.more > 0 && <small>{t('gameData.moreEntries', { n: gameDataContents.more })}</small>}</dd>
  </dl>;
  const gameDataSection = <section class="iw-data iw-preset">
    {!gameData ? <Part row glyph="save" name={t('settings.game.gameData')} actions={<>
      <button disabled={busy} onClick={() => void pickGameData('game_data_directory')}>{t('import.chooseFolder')}</button>
      <button disabled={busy} onClick={() => void pickGameData('game_data')}>{t('import.chooseArchive')}</button>
    </>}><p class="gd-text">{t('gameData.pickHint')}</p></Part>
      : <SectionTitle glyph="save" title={t(pickedGameData ? 'settings.game.gameData' : 'gameData.found')} tag={gameDataTag} note={describeGameData(gameData)} />}
    {pickedGameData && <div class="iw-pick">
      <span class="iw-host" title={gameDataLabel}><span><bdi>{gameDataLabel}</bdi></span></span>
      <button disabled={busy} onClick={() => void clearGameData()}>{t('import.clear')}</button>
    </div>}
    {gameData && <div class="gd-card">
      {!pickedGameData && <label class="iw-switch"><span><b>{t('gameData.importWithGame')}</b><small>{t(overwritesGameData ? 'gameData.importOverExisting' : 'gameData.importWithGameHint')}</small></span>
        <Switch on={useGameData} disabled={busy} onChange={setGameDataChoice} /></label>}
      {gameDataFacts}
    </div>}
    {pickedGameData && overwritesGameData && <p class="gd-text warn">{t('gameData.importOverExisting')}</p>}
  </section>;
  // Arrow keys move between the options and choose as they go, as in any radio group.
  const chooseByArrow = (event: KeyboardEvent) => {
    const step = { ArrowDown: 1, ArrowRight: 1, ArrowUp: -1, ArrowLeft: -1 }[event.key];
    if (!step) return;
    event.preventDefault();
    const options = Array.from((event.currentTarget as Element).querySelectorAll<HTMLElement>('[role=radio]'));
    const next = options[(options.indexOf(document.activeElement as HTMLElement) + step + options.length) % options.length];
    next.focus(); next.click();
  };
  // Once an APK is analyzed the keyboard starts at what is left to decide, else at the button that imports.
  const focusedJob = useRef('');
  useEffect(() => {
    if (__OGPLAY_PHONE__ || busy || job?.state !== 'ready' || focusedJob.current === job.job) return;
    focusedJob.current = job.job;
    dialog.current?.querySelector<HTMLElement>('.iw-target [aria-checked=true], .iw-foot .primary')?.focus({ preventScroll: true });
  }, [busy, job]);
  const commit = () => run(async () => {
    setStage(importingStage({ job: activeJob.current, state: 'importing' })); setPercent(null); setCommitting(true); setCancelling(false);
    try {
      // Planned data: the host's mount unless the user typed one; a linked directory takes no extras.
      // Overwriting without a data pack keeps the instance's own pack and mount.
      const params = withData ? { extras: linking ? [] : extras, ...(guestEdited ? { external_guest_dir: guest } : {}), ...(linking ? { external_mode: 'link' } : {}) }
        : replacing ? {} : { external_guest_dir: '/sdcard' };
      const unpacking = archiveData || dataPack?.kind === 'archive';
      const initial = await rpc<ImportJob>('library.import', { job: activeJob.current, ...(replacing ? { replace: target } : { new_instance: true }),
        ...(preset && usePreset ? { device_preset: preset.id } : {}), ...(useGameData ? { game_data: true } : {}), ...params });
      const result = await poll(initial, value => { setStage(importingStage(value, unpacking)); setPercent(importPercent(value)); }); setJob(result);
      if (result.state === 'cancelled') { activeJob.current = ''; setStage(t('import.cancelled')); return; }
      if (result.state !== 'imported' || !result.installation_id) throw new Error(t('import.noResult'));
      setStage(t(replacing ? 'import.replaced' : 'import.added')); activeJob.current = '';
      await onImported(result.installation_id);
    } catch (reason) {
      if (!disposed.current) setStage(t('import.failed'));
      throw reason;
    } finally { if (!disposed.current) { setCommitting(false); setCancelling(false); } }
  });
  // One markup for both layouts; library.css sets it out for a desktop window, phone.css for touch. The choice about an
  // existing game comes before the data pack; progress and errors sit with the buttons, always in view. Only the touch
  // layout folds the data pack's details: at first if the host recognized everything and there is that choice to make.
  const plan = archiveData ? archive : dataPack;
  const mounted = plan && (plan.data || extras.length > 0) ? archivePreview(plan, extras) : null;
  const outcome = (tone: string, note: string) => <span><b class={tone}>{note}</b>{mounted && <small>{describeData(mounted)}</small>}</span>;
  const [tone, note] = dataPack ? packNote(dataPack) : ['', t(archive?.data ? 'import.foundInArchive' : 'import.noDataInArchive')];
  const open = !__OGPLAY_PHONE__ || !!guestError || (dataOpen ?? (!existing.length || !!tone || !plan?.data || plan.extras.length > 0));
  return <dialog ref={dialog} tabIndex={-1} class="import-wizard" aria-label={t('common.importGame')} onCancel={event => { event.preventDefault(); void close(); }}>
    <DialogHead glyph="import" title={t('common.importGame')} />
    <div class="iw-body">
      <div class="iw-card">
        {summary && <section class="iw-game">
          {summary.icon ? <img src={summary.icon} alt="" /> : <span class="iw-icon">?</span>}
          <div>
            <h3>{gameName(summary)}</h3>
            <p class="mono">{summary.package}</p>
            <p class="iw-meta">{[versionText(summary), ...apkTargetTags(summary), ...(summary.profile ? [`Profile ${summary.profile}`] : [])].join(' · ')}</p>
          </div>
        </section>}
        <div class="iw-source">
          <p class="iw-file" title={label}><bdi>{sourceName}</bdi></p>
          <button disabled={busy} aria-label={t('import.chooseAnotherApk')} onClick={() => void analyze(null)}>{source ? t('import.change') : t('common.chooseApk')}</button>
        </div>
      </div>
      {summary && <>
        {apkChoices && <section class="iw-data">{apkChoices}</section>}
        {existing.length > 0 && <section class="iw-data iw-target">
          <SectionTitle glyph="copies" title={t('import.target')} note={t('import.targetHint', { n: existing.length })} />
          <div class="iw-choices" role="radiogroup" aria-label={t('import.target')} onKeyDown={chooseByArrow}>
            {existing.map(item => {
              const change = versionChange(item, summary);
              return <button key={item.installation_id} role="radio" aria-checked={target === item.installation_id}
                class={target === item.installation_id ? 'on' : ''} disabled={busy} onClick={() => setTarget(item.installation_id)}>
                <span><b>{t('import.replaceInstance', { name: gameName(item) })}</b>
                  <small class={change.older ? 'iw-version warn' : 'iw-version'}>{change.text}</small>
                  <small>{t(replacesSaves ? 'import.keepSettingsReplaceSaves' : withData ? 'import.keepSavesReplaceData' : 'import.keepAllReplaceApk')}</small>
                </span></button>;
            })}
            <button role="radio" aria-checked={target === NEW_INSTANCE} class={target === NEW_INSTANCE ? 'on' : ''} disabled={busy}
              onClick={() => setTarget(NEW_INSTANCE)}><span><b>{t('import.addAnother')}</b><small>{t('import.addAnotherHint')}</small></span></button>
          </div>
        </section>}
        <section class="iw-data">
          {plan ? <SectionTitle glyph="box" title={t('common.dataPack')} />
            : <Part row glyph="box" name={t('common.dataPack')} actions={<>
              <button disabled={busy} onClick={() => void pickData('directory')}>{t('import.chooseFolder')}</button>
              <button disabled={busy} onClick={() => void pickData('file')}>{t('import.chooseArchive')}</button>
            </>}><p class="gd-text">{t(archive ? 'import.noDataInArchive' : 'import.noneChosen')}</p></Part>}
          {dataPack && <div class="iw-pick">
            <span class="iw-host" title={chosenLabel}><span><bdi>{chosenLabel}</bdi></span></span>
            <button disabled={busy} onClick={() => void clearData()}>{t('import.clear')}</button>
          </div>}
          {plan ? <>
            <div class="iw-pack">
              {__OGPLAY_PHONE__
                ? <button class="iw-fold" aria-expanded={open} onClick={() => setDataOpen(!open)}>{outcome(tone, note)}<Glyph name="down" /></button>
                : <div class="iw-fold">{outcome(tone, note)}</div>}
              {/* Without path settings (the phone) copying is the only way, so there is nothing to choose. */}
              {dataPack?.kind === 'directory' && has('path_settings') && <div class="iw-row"><span>{t('import.importAs')}</span>
                <div class="seg" role="radiogroup" aria-label={t('import.dataImportMode')}>{MODES.map(item =>
                  <button role="radio" aria-checked={item.value === externalMode} class={item.value === externalMode ? 'on' : ''} disabled={busy}
                    onClick={() => { setExternalMode(item.value); if (item.value === 'link') setExtras([]); }}>{t(item.label)}</button>)}</div>
                {linking && <p class="iw-note warn">{t('import.mode.linkWarning')}</p>}
              </div>}
              {open && mounted && <MountField value={externalGuest} error={guestError} disabled={busy} data={mounted}
                onInput={value => { setExternalGuest(value); setGuestEdited(true); }} onReset={guestEdited ? () => setGuestEdited(false) : undefined} />}
            </div>
            {open && !linking && extrasList(plan, plan.data || archiveData ? 'import.extrasDefault' : 'import.extrasTicked')}
          </> : archive && extrasList(archive, 'import.extrasDefault')}
        </section>
        {gameDataSection}
        {presetSection}
      </>}
    </div>
    <footer class="iw-foot">
      {stage && <p class="iw-stage" role="status"><i class={`led ${led}`} /><span>{stage}</span></p>}
      {error && <pre role="alert">{error}</pre>}
      {committing && <div class={percent === null ? 'iw-bar busy' : 'iw-bar'} role="progressbar" aria-label={t('common.importGame')}
        aria-valuemin={0} aria-valuemax={100} aria-valuenow={percent ?? undefined}><i style={percent === null ? undefined : { width: `${percent}%` }} /></div>}
      <div class="modal-actions">
        {committing
          ? <button disabled={cancelling} onClick={() => void cancelImport()}>{cancelling ? t('import.cancelling') : t('import.cancel')}</button>
          : <>
            <button disabled={busy} onClick={() => void close()}>{t('common.cancel')}</button>
            <button class="primary" disabled={busy || !canImport} onClick={() => void commit()}>{t(replacing ? 'import.replace' : 'import.addToLibrary')}</button>
          </>}
      </div>
    </footer>
  </dialog>;
}
