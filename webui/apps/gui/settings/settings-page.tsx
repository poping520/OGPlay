import type { ComponentChildren } from 'preact';
import { useEffect, useRef, useState } from 'preact/hooks';
import { rpc } from '../shared/rpc';
import { pickPath } from '../import/import';
import { factRows, groups, isLauncherGroup, overlayFields, playFieldDisabled, settingsError, shownFields, type Settings } from './settings';
import { NavList, NavRow, Note, SettingsFrame, useAutoSave, useToast, type SubPage } from './settings-ui';
import { FolderRows, relativePath } from '../shared/folders';
import { IconPreview } from './icon-preview';
import { CreditList, CreditPage, CreditsRow, type CreditNode } from './credits';
import { StarCard } from './star-card';
import { UpdateCard } from './update-card';
import { useUpdate } from '../shared/update';
import { deviceDisplay, ScreenSizeNote, screenFields } from './screen-size';
import { groupAvailable, has } from '../shared/features';
import { skinOf } from '../kit';
import { resolvedLanguage, setLanguage, t } from '../shared/i18n';

// Pages opened from the About group, each over the one before it.
type AboutPage = { kind: 'credits' } | { kind: 'project'; node: CreditNode } | { kind: 'facts' };

export function SettingsPage({ onBack, onSaved }: { onBack: () => void; onSaved: (settings: Settings) => void }) {
  const [group, setGroup] = useState<string>('general');
  const [pages, setPages] = useState<AboutPage[]>([]);
  const [busy, setBusy] = useState(false);
  const [toast, say] = useToast();
  const update = useUpdate();
  const lock = useRef(false);
  const store = useAutoSave<Settings>({
    load: () => rpc<Settings>('settings.get'),
    write: (saved, values) => rpc<Settings>('settings.set', { revision: saved.revision, values }),
    check: (saved, values) => settingsError(saved.fields, values),
    accepted: onSaved, say,
  });
  const { saved, draft, fail } = store;
  const run = async (action: () => Promise<void>) => {
    if (lock.current) return;
    lock.current = true; setBusy(true);
    try { await action(); } catch (reason) { fail(reason); }
    finally { lock.current = false; setBusy(false); }
  };
  useEffect(() => { void run(store.load); }, []);
  // Language follows the page at once; if a write never lands, leaving restores the saved one.
  useEffect(() => { if (saved) setLanguage(resolvedLanguage(draft.language ?? saved.values.language, saved.system_language)); }, [draft.language, saved]);
  useEffect(() => () => { const latest = store.latest(); if (latest) setLanguage(resolvedLanguage(latest.values.language, latest.system_language)); }, []);
  const openLibrary = () => void run(async () => { await rpc('settings.open_dir', { kind: 'library' }); });
  const actions = (...buttons: ComponentChildren[]) => <div class="acts">{buttons}</div>;
  // The version is on OGPlay's card; the other facts have a page of their own.
  const { ogplay_version: version, ...facts } = saved?.facts ?? {};
  const artifacts = factRows(facts);
  const open = (page: AboutPage) => setPages(current => [...current, page]);
  const openProject = (node: CreditNode) => open({ kind: 'project', node });
  const subPage = (page: AboutPage): SubPage => page.kind === 'project'
    ? { key: page.node.project.id, title: page.node.project.name, content: <CreditPage node={page.node} open={openProject} /> }
    : page.kind === 'credits' ? { key: 'credits', title: t('settings.credits.title'), content: <CreditList open={openProject} /> }
    : { key: 'facts', title: t('settings.facts.title'), content: artifacts.map(([label, value]) =>
        <section key={label}><h3 class="page-h">{label}</h3><pre class="page-pre">{value}</pre></section>) };
  const top: Record<string, ComponentChildren> = saved ? {
    // Closing the launcher window is a desktop matter; the phone has no window to close and shows no such note.
    ...(__OGPLAY_PHONE__ ? {} : { general: <Note icon="info" title={t('settings.global.keepRunning')}><p>{t('settings.global.keepRunningNote')}</p></Note> }),
    input: <Note icon="input" title={t('common.keySettings')}><p>{t('settings.keysHint')}</p></Note>,
    // The library folder once, its configuration file by name inside it, as on a game's page.
    data: <Note icon="data" title={t('common.library')}>
      <FolderRows label={t('settings.global.libraryRoot')} path={saved.library_root} inLibrary={false} busy={busy}
        open={has('open_directory') ? openLibrary : undefined}
        places={[{ label: t('settings.global.config'), name: relativePath(saved.library_root, saved.config_path), path: saved.config_path }]} /></Note>,
    device: <Note icon="device" title="Android 4.4.4 · API 19"><p>{t('settings.game.deviceNote')}{saved.reserved_visible && t('settings.game.presetNote')}</p></Note>,
    google: <Note icon="google" title={t('settings.googleTitle')}><p>{t('settings.googleNote')}</p></Note>,
    about: <><UpdateCard version={version ?? t('common.unknown')} onError={fail} /><StarCard onError={fail} />
      <NavList>
        <CreditsRow onClick={() => open({ kind: 'credits' })} />
        {artifacts.length > 0 && <NavRow icon="data" title={t('settings.facts.title')} onClick={() => open({ kind: 'facts' })} />}
      </NavList></>,
  } : {};
  const end: Record<string, ComponentChildren> = {
    audio: <Note icon="audio"><p>{t('settings.global.audioNote')}</p></Note>,
    diagnostics: <Note icon="diagnostics"><p>{t('settings.global.logsNote')}</p>{has('open_directory') && actions(<button class="mini" disabled={busy} onClick={openLibrary}>{t('settings.global.openLogsLibrary')}</button>)}</Note>,
    developer: <Note icon="developer"><p>{t('settings.global.mcpNote')}</p></Note>,
  };
  // The style setting previews while it is still a draft.
  const skin = skinOf(draft.settings_style ?? saved?.values.settings_style);
  const display = deviceDisplay();
  const resetKeys = saved ? shownFields(saved.fields, saved.reserved_visible).filter(field => draft[field.key] !== field.initial).map(field => field.key) : [];
  return <SettingsFrame skin={skin} crumb={<b>{t('settings.global.title')}</b>} idle={t('settings.global.subtitle')} resetLabel={t('settings.restoreDefaults')}
    resetTitle={t('settings.confirmRestoreDefaults', { n: resetKeys.length })} resetKeys={resetKeys} busy={busy} saving={store.saving} loaded={!!saved}
    groupsTitle={t('settings.global.title')} groups={groups.filter(([key]) => groupAvailable(key))} group={group} setGroup={next => { setGroup(next); setPages([]); }}
    pages={pages.map(subPage)} closePage={() => setPages(current => current.slice(0, -1))} badges={{ about: !!update?.available }} fields={overlayFields(screenFields(saved?.fields ?? [], draft, display), draft)} reservedVisible={saved?.reserved_visible ?? true}
    model={field => ({ value: draft[field.key] ?? field.initial, disabled: busy || playFieldDisabled(field, draft) })}
    change={(field, value) => store.edit(current => ({ ...current, [field.key]: value }))}
    browse={field => void run(async () => { const path = await pickPath('directory'); if (path) store.edit(current => ({ ...current, [field.key]: path })); })}
    fileLabel={t('settings.global.configFile')} filePath={saved?.config_path ?? ''} kicker={t('settings.global.crumb')} note={saved?.reserved_visible === false ? '' : t('settings.global.reservedNote')}
    top={<>{!isLauncherGroup(group) && <p class="scope-note">{t('settings.global.sharedGroup')}</p>}{top[group]}</>} end={end[group]} error={store.error} toast={toast}
    sectionBefore={{ brand: t('settings.game.identityReserved') }}
    after={saved ? { running_icon: <IconPreview value={String(draft.running_icon ?? saved.values.running_icon)} disabled={busy}
      choose={value => store.edit(current => ({ ...current, running_icon: value }))} />,
      screen_resolution: <ScreenSizeNote values={draft} display={display} /> } : undefined}
    back={() => { if (!busy) store.afterSave(onBack); }}
    reload={() => void run(async () => { await store.load(); say(t('settings.reloaded')); })}
    reset={() => { if (saved) store.edit(() => Object.fromEntries(saved.fields.map(field => [field.key, field.initial]))); }} />;
}
