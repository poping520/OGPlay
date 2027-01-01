import { Fragment, type ComponentChildren } from 'preact';
import { useEffect, useRef, useState } from 'preact/hooks';
import { rpc, type LibraryApkInfo, type LibraryItem } from '../shared/rpc';
import { pickPath } from '../import/import';
import { choiceLabel, displayValue, overlayFields, playFieldDisabled, shownFields, suggestedPreset, type SettingValue } from './settings';
import { changeSetting, gameGroups, gameSettingsError, inheritAllSettings, inheritSetting, isInstanceOnlySetting, type GameSettings } from './game-settings';
import { statuses, versionLabel } from '../library/library';
import { useIconColor } from '../cartridge/cartridge';
import { TileCart } from '../cartridge/cartridge3d';
import { GameIcon } from '../library/game-icon';
import type { Cart3D } from '../cartridge/cart3d/api';
import { Note, Paths, SettingsFrame, useAutoSave, useToast } from './settings-ui';
import { deviceDisplay, ScreenSizeNote, screenFields } from './screen-size';
import type { Skin } from '../kit';
import { t, uiText } from '../shared/i18n';
import { groupAvailable, has } from '../shared/features';
import { FolderRows, relativePath, shortPath } from '../shared/folders';

const modes = [['normal', 'settings.game.launchNormal'], ['preflight', 'settings.game.launchPreflight'], ['diagnostic', 'settings.game.launchDiagnostics']] as const;
// argv from the host, one flag per line; the page never assembles arguments itself.
function Argv({ argv }: { argv: string[] }) {
  return <pre class="term" aria-label={t('settings.game.argv')}>{argv.map((token, index) => <Fragment key={index}>
    {index > 0 && (token.startsWith('--') ? ' \\\n  ' : ' ')}
    <span class={index === 0 ? 'p' : token.startsWith('--') ? 'f' : ''}>{token}</span>
  </Fragment>)}</pre>;
}

// `clearData` and `moveData` return to the library, whose dialogs clear, export or import the game data.
// `icons` follows the library's view: the game's icon there, its cartridge otherwise.
export function GameSettingsPage({ id, item, skin, cart3d, icons, onBack, clearData, moveData }: {
  id: string; item?: LibraryItem; skin: Skin; cart3d: Cart3D | 'waiting' | null; icons: boolean; onBack: () => void; clearData: () => void;
  moveData: () => void;
}) {
  const [group, setGroup] = useState<string>(gameGroups[0][0]);
  const [mode, setMode] = useState<string>('normal');
  const [busy, setBusy] = useState(false);
  const [toast, say] = useToast();
  const lock = useRef(false);
  const color = useIconColor(item?.icon ?? '');
  const store = useAutoSave<GameSettings>({
    load: () => rpc<GameSettings>('game_settings.get', { installation_id: id }),
    write: (saved, values) => rpc<GameSettings>('game_settings.set', { installation_id: id, revision: saved.revision, values }),
    check: gameSettingsError, say,
  });
  const { saved, draft, saving, fail } = store;
  const change = (key: string, value: SettingValue) =>
    store.edit(values => changeSetting({ values, inherited: store.latest()!.inherited }, key, value));
  const run = async (action: () => Promise<void>) => {
    if (lock.current) return;
    lock.current = true; setBusy(true);
    try { await action(); } catch (reason) { fail(reason); }
    finally { lock.current = false; setBusy(false); }
  };
  useEffect(() => { void run(store.load); }, [id]);
  // Read from the installed APK each time, so games imported before the hint existed get it too; unreadable means no hint.
  const [presets, setPresets] = useState<string[]>([]);
  useEffect(() => {
    let current = true;
    setPresets([]);
    rpc<LibraryApkInfo>('library.apk_info', { installation_id: id })
      .then(info => { if (current) setPresets(info.device_presets); }, () => {});
    return () => { current = false; };
  }, [id]);
  const open = (kind: string) => void run(async () => { await rpc('library.open_dir', { installation_id: id, kind }); });
  const name = item?.display_name ?? saved?.display_name ?? id;
  const tone = item?.running ? 'running' : statuses[item?.status ?? '']?.tone ?? 'warning';
  const preview = saved?.previews[mode];
  const actions = (...buttons: ComponentChildren[]) => <div class="acts">{buttons}</div>;
  const canOpen = has('open_directory');
  // A copied data pack is part of the game data: the folder field names only a linked folder.
  const copiedPack = !!item?.external.owned && !!item.external.value;
  const linkedPack = !!item && !item.external.owned && !!item.external.value && item.external.status !== 'not_required';
  const launch = <div class="launch">
    <div class="launch-h"><b>{t('settings.game.launchPreview')}</b><span class="tag over">{t('settings.game.fromSaved')}</span>
      <div class="seg" role="radiogroup" aria-label={t('settings.game.launchMode')}>{modes.filter(([key]) => key === 'normal' || has('launch_modes')).map(([key, label]) =>
        <button key={key} role="radio" aria-checked={mode === key} class={mode === key ? 'on' : ''} onClick={() => setMode(key)}>{t(label)}</button>)}</div></div>
    {preview?.error ? <pre class="term" role="alert">{uiText(preview.error)}</pre> : <Argv argv={preview?.argv ?? []} />}
    <div class="launch-f"><span>{mode === 'preflight' ? t('settings.game.preflightNote') : t('settings.game.argvNote')}</span>
      <button class="pill main" disabled={busy || saving || !!preview?.error}
        onClick={() => void run(async () => { await rpc('library.launch', { installation_id: id, mode }); say(t('settings.game.launched')); })}>
        {mode === 'preflight' ? t('settings.game.runPreflight') : t('settings.game.runLaunch')}</button></div>
  </div>;
  const top: Record<string, ComponentChildren> = saved ? {
    input: <Note icon="input" title={t('common.keySettings')}><p>{t('settings.keysHint')}</p></Note>,
    device: <Note icon="device" title="Android 4.4.4 · API 19"><p>{t('settings.game.deviceNote')}{saved.reserved_visible && t('settings.game.presetNote')}</p>
      {actions(<button class="mini" disabled>{t('settings.game.androidId')}<em>{t('settings.game.managementPending')}</em></button>)}</Note>,
    google: <Note icon="google" title={t('settings.googleTitle')}><p>{t('settings.googleNote')}</p></Note>,
    // The game folder once in full; its data and configuration by their names inside it.
    data: <Note icon="data" title={t('settings.game.savesFolders')}>
      {item ? <FolderRows label={t('settings.game.gameFolder')} path={item.game_directory} busy={busy}
        open={canOpen ? () => open('game') : undefined}
        places={[{ label: t('settings.game.gameData'), name: `${relativePath(item.game_directory, item.data_directory)}/`, path: item.data_directory, open: canOpen ? () => open('data') : undefined },
          ...(copiedPack ? [{ label: t('common.dataPack'), name: relativePath(item.game_directory, item.external.value), path: item.external.value,
            open: canOpen ? () => open('external') : undefined }] : []),
          ...(linkedPack ? [{ label: t('common.dataPack'), name: item.external.value, path: item.external.value, outside: true,
            open: canOpen ? () => open('external') : undefined }] : []),
          { label: t('settings.game.config'), name: relativePath(item.game_directory, saved.config_path), path: saved.config_path }]} />
        : <Paths rows={[[t('settings.game.config'), saved.config_path]]} />}
      <div class="acts end">
        <button class="mini" disabled={busy || !item || item.running} title={item?.running ? t('gameData.running') : undefined}
          onClick={() => store.afterSave(moveData)}>{t('gameData.menu')}</button>
        <button class="mini" disabled={busy || !item || item.running} title={item?.running ? t('library.clear.running') : undefined}
          onClick={() => store.afterSave(clearData)}>{t('common.clearGameData')}</button></div></Note>,
  } : {};
  const reservedVisible = saved?.reserved_visible ?? true;
  // This game's values over the global ones: what decides which screen rows show and the size they give.
  const effective = { ...saved?.inherited, ...draft }, display = deviceDisplay();
  const shown = new Set(shownFields(saved?.fields ?? [], reservedVisible).map(field => field.key));
  const presetField = saved?.fields.find(field => field.key === 'device_preset');
  const preset = suggestedPreset(presets, effective.device_preset);
  const resetKeys = Object.keys(draft).filter(key => shown.has(key) && !isInstanceOnlySetting(key));
  return <SettingsFrame skin={skin} art={item?.icon} tint={item ? color : undefined}
    crumb={<>{t('common.gameSettings')} · <b>{name}</b></>} idle={t('common.appliesNextLaunch')} resetLabel={t('settings.inheritAll')}
    resetTitle={t('settings.confirmInheritAll', { n: resetKeys.length })} resetKeys={resetKeys} busy={busy} saving={saving} loaded={!!saved}
    who={<div class="who">
      {icons ? item && <GameIcon game={item} /> : <span class="cart">{item && <TileCart api={cart3d} item={item} tone={tone} />}</span>}
      <div><b>{name}</b><small>{id}</small>
        {/* The count holds its place (hidden) until the settings load, so a line it wraps onto does not shift the header. */}
        <span class="chip"><i class={`led ${tone}`} /><span>{item ? versionLabel(item) : ''}<span class={saved ? undefined : 'pending'}>{t('settings.customizedCount',
          { n: saved ? Object.keys(saved.values).filter(key => !isInstanceOnlySetting(key)).length : 0 })}</span></span></span></div>
    </div>}
    groupsTitle={t('common.gameSettings')} groups={gameGroups.filter(([key]) => groupAvailable(key))} group={group} setGroup={setGroup} fields={overlayFields(screenFields(saved?.fields ?? [], effective, display), effective)} reservedVisible={reservedVisible}
    sectionBefore={{ brand: t('settings.game.identityReserved') }}
    after={saved ? { screen_resolution: <ScreenSizeNote values={effective} display={display} />,
      device_preset: preset && presetField && <div class="row-extra device-hint"><p><b>{t('devicePreset.madeForTegra')}</b></p>
        <button class="mini" disabled={busy} onClick={() => change('device_preset', preset)}>
          {t('settings.useDevicePreset', { name: choiceLabel(presetField, preset) })}</button></div> } : undefined}
    model={field => {
      const overridden = Object.hasOwn(draft, field.key);
      const copied = field.key === 'external_dir' && copiedPack && !overridden;
      return {
        value: overridden ? draft[field.key] : copied ? '' : saved!.inherited[field.key],
        // Shown as ~/…, with a break allowed after each separator so the field wraps between names.
        placeholder: copied ? shortPath(item!.external.value).replace(/([\/\\.])/g, '$1\u200b') : undefined, placeholderIsValue: copied, disabled: busy || playFieldDisabled(field, effective), confirmed: isInstanceOnlySetting(field.key),
        inherit: isInstanceOnlySetting(field.key) ? undefined : { overridden,
          shown: displayValue(field, saved!.inherited[field.key]), fromDefault: field.scope === 'game' },
      };
    }}
    change={(field, value) => change(field.key, value)}
    restoreInherit={field => { if (saved && !busy) store.edit(current => inheritSetting(current, field.key)); }}
    browse={(field, apply) => void run(async () => { const path = await pickPath('directory'); if (path) { if (apply) apply(path); else change(field.key, path); } })}
    fileLabel={t('settings.game.config')} filePath={saved?.config_path ?? ''} kicker={t('settings.game.crumb')} note={t('settings.savesInstantly')}
    top={top[group]} end={group === 'developer' ? launch : undefined} error={store.error} toast={toast}
    back={() => { if (!busy) store.afterSave(onBack); }}
    reload={() => void run(async () => { await store.load(); say(t('settings.reloaded')); })}
    reset={() => store.edit(inheritAllSettings)} />;
}
