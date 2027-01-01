import { Brand } from '../kit';
import { Glyph } from '../../../packages/ui-kit/glyph';
import type { Ref } from 'preact';
import { useEffect, useLayoutEffect, useRef, useState } from 'preact/hooks';
import type { LibraryItem } from '../shared/rpc';
import { t } from '../shared/i18n';
import { has, hostPlatform } from '../shared/features';
import { useUpdate } from '../shared/update';
import { useWide } from '../shared/wide';
import { externalText, filters as allFilters, lastRunText, playText, profileText, sorts, statusDetail, statusOf, visibleItems } from '../library/library';
import { useLauncher, type GameExit, type Launcher } from '../library/launcher';
import { SettingsPage } from '../settings/settings-page';
import { GameSettingsPage } from '../settings/game-settings-page';
import { PhoneStatsPage } from '../stats/phone-stats-page';
import { CartViewer } from '../cartridge/cart-viewer';
import { ImportWizard } from '../import/import-wizard';
import { DataHintDialog } from '../import/data-hint';
import { LicenseHintDialog } from '../library/license-hint';
import { ClearDataDialog, DiagnosticsDialog, InstallInfoDialog, RemoveGameDialog, dataPackPlace } from '../library/game-dialogs';
import { GameDataDialog } from '../library/game-data-dialog';
import { CopyPath } from '../shared/copy';
import { FolderRows } from '../shared/folders';
import { Backdrop, Cartridge } from '../cartridge/cartridge';
import { Hero3D, TileCart } from '../cartridge/cartridge3d';
import { Modal } from '../library/modal';
import { Splash } from '../library/splash';
import { GameIcon } from '../library/game-icon';
import { BackButton, MoreIcon, NextIcon, Sheet, SheetItem } from './parts';
import { closeOnDimmedTap, contextMenuOnLongPress } from './sheet-gestures';
import { useEdgeBack } from './edge-back';
import '../library/library.css';
import './phone.css';
import './tablet.css';

declare global {
  interface Window {
    ogplayIncoming?: boolean;
    ogplayReturning?: boolean;
    ogplayImportClosed?: () => void;
    ogplayTakeExit?: () => Promise<GameExit | null>;
  }
}

// Phone layout (Android phones, portrait, touch): the library as a grid of icons (four a row) or cartridges (three), one page per game with the
// actions at the thumb, full-screen settings and import, bottom sheets for menus and confirmations. Pages stack;
// the back key closes the top dialog first, then the top page. State and actions are useLauncher's, as on the console.
// A wide window (shared/wide.ts: a tablet held sideways) shows the library and the picked game's page side by side.
type Page = { kind: 'home' } | { kind: 'game'; id: string } | { kind: 'settings' } | { kind: 'game-settings'; id: string } | { kind: 'viewer'; id: string }
  | { kind: 'stats'; id: string } | { kind: 'all-stats' };
const isStats = (page: Page | undefined) => page?.kind === 'stats' || page?.kind === 'all-stats';
type SheetState = { kind: 'actions'; id: string } | { kind: 'sort' } | { kind: 'stop'; id: string }
  | { kind: 'switch'; from: string; to: string } | null;
// Waiting for a game asked to quit before the next one starts (Android runs one game at a time).
const SWITCH_TIMEOUT_MS = 15000;
// 'library.filter.launchable' is left to the console: the phone keeps all games and the ones needing attention.
const filters = allFilters.filter(([value]) => value !== 'launchable');

export function PhoneApp() {
  const [splash, setSplash] = useState(!window.ogplayReturning);
  const launcher = useLauncher();
  const wide = useWide();
  const { library, items, loading, refresh, act, busy, query, setQuery, filter, setFilter, sort, setSort, view, setView, applySettings, skin, cartMode, cart3d, viewer, canView, withViewer,
    errors, importing, pendingFile, startImport, dataHint, removing, clearing, setClearing, clearData } = launcher;
  // Files can arrive before the library loads or while a previous import is open.
  useEffect(() => {
    if (hostPlatform() !== 'iOS' || importing || splash || busy) return;
    const receive = () => {
      if (window.ogplayIncoming) {
        window.ogplayIncoming = false;
        startImport();
      }
    };
    window.addEventListener('ogplay-incoming', receive);
    receive();
    return () => window.removeEventListener('ogplay-incoming', receive);
  }, [importing, splash, busy]);
  const [stack, setStack] = useState<Page[]>([{ kind: 'home' }]);
  const [sheet, setSheet] = useState<SheetState>(null);
  const [info, setInfo] = useState('');
  const [searchOpen, setSearchOpen] = useState(false);
  // The cartridge view opens on 3D stills: with games there the splash also waits for the bundle and the first
  // screen's stills (as on the console); the icon view waits only for the library and settings.
  const readyTiles = useRef(new Set<string>());
  const [, setReadyTileCount] = useState(0);
  const tileReady = (id: string) => { if (!readyTiles.current.has(id)) { readyTiles.current.add(id); setReadyTileCount(readyTiles.current.size); } };
  const libraryReady = !loading && cartMode !== 'pending';
  // iOS rebuilds the page after each game. Wait for the exit listener, library and settings before delivery.
  useEffect(() => {
    if (!libraryReady || !window.ogplayTakeExit) return;
    const takeExit = window.ogplayTakeExit;
    delete window.ogplayTakeExit;
    void takeExit().then(detail => {
      if (detail) window.dispatchEvent(new CustomEvent<GameExit>('ogplay-exit', { detail }));
    }).catch(launcher.report);
  }, [libraryReady]);
  const startReady = libraryReady && (view !== 'carts' || library.items.length === 0 ||
    cart3d !== 'waiting' && (cart3d === null || items.slice(0, 12).every(game => readyTiles.current.has(game.installation_id))));
  const update = useUpdate();
  useEffect(() => { if (!filters.some(([value]) => value === filter)) setFilter('all'); }, [filter]);
  // The filter row scrolls away with the games and slides back on the first scroll up (sticky, moved off screen).
  // Over the page background it is bare, like the top bar; only games scrolled under it get a backing.
  const [chipsAway, setChipsAway] = useState(false);
  const [chipsOver, setChipsOver] = useState(false);
  const lastScroll = useRef(0), homeScroll = useRef(0);
  const scrolled = (event: Event) => {
    const top = (event.currentTarget as HTMLElement).scrollTop, delta = top - lastScroll.current;
    homeScroll.current = top;
    setChipsOver(top > 2);
    if (top < 56) setChipsAway(false);
    else if (Math.abs(delta) > 6) setChipsAway(delta > 0);
    else return;
    lastScroll.current = top;
  };
  const search = useRef<HTMLInputElement>(null);
  const page = stack[stack.length - 1];
  const find = (id: string) => library.items.find(game => game.installation_id === id);
  const push = (next: Page) => setStack(current => [...current, next]);
  const pop = () => setStack(current => current.length > 1 ? current.slice(0, -1) : current);
  // Pages of a game that left the library (removed here or elsewhere) go with it.
  useEffect(() => {
    if (!loading) setStack(current => current.filter(entry => !('id' in entry) || library.items.some(game => game.installation_id === entry.id)));
  }, [library.items, loading]);
  const closeSearch = () => { setQuery(''); setSearchOpen(false); search.current?.blur(); };
  const openSearch = () => { setSearchOpen(true); requestAnimationFrame(() => search.current?.focus()); };
  const openGameSettings = (game: LibraryItem) => { if (!busy && !importing) push({ kind: 'game-settings', id: game.installation_id }); };
  // The statistics of a game and of all games lead to each other: the page just left is gone back to, not opened again.
  const openStats = (id: string) => {
    const next: Page = id ? { kind: 'stats', id } : { kind: 'all-stats' };
    if (JSON.stringify(stack[stack.length - 2]) === JSON.stringify(next)) pop(); else push(next);
  };
  const openViewer = (game: LibraryItem) => withViewer(() => push({ kind: 'viewer', id: game.installation_id }));
  // Android runs one game at a time, in its own task: a running game is gone back to (it keeps its place), and
  // starting another first asks whether to go back to the running one or close it.
  const running = library.items.find(entry => entry.running);
  const resume = (game: LibraryItem) => void act('library.resume', game);
  const launch = (game: LibraryItem) => {
    if (game.running) resume(game);
    else if (running) setSheet({ kind: 'switch', from: running.installation_id, to: game.installation_id });
    else if (game.can_launch) void act('library.launch', game);
  };
  const [switching, setSwitching] = useState<{ from: string; to: string; until: number } | null>(null);
  const stopThenStart = async (from: LibraryItem, to: LibraryItem) => {
    if (await act('library.stop', from)) setSwitching({ from: from.installation_id, to: to.installation_id, until: Date.now() + SWITCH_TIMEOUT_MS });
  };
  // The library is read again until the closed game has left it running (its exit event may not come to a launcher
  // started after it), then the next one starts.
  useEffect(() => {
    if (!switching) return;
    const from = find(switching.from), to = find(switching.to);
    if (!from?.running) { setSwitching(null); if (to) void act('library.launch', to); return; }
    if (Date.now() > switching.until) {
      setSwitching(null); launcher.report(t('library.running.didNotQuit', { name: from.display_name })); return;
    }
    const timer = window.setTimeout(() => void refresh().catch(launcher.report), 700);
    return () => window.clearTimeout(timer);
  }, [switching, library.items]);

  // The back key (the host's cancelable ogplay-back): the top dialog or sheet, then a full-screen view (which reads
  // it as Esc: a settings group goes back to the group list first), then the top page, the search and the filters.
  useEffect(() => {
    const back = (event: Event) => {
      const dialogs = document.querySelectorAll<HTMLDialogElement>('dialog[open]');
      if (dialogs.length) dialogs[dialogs.length - 1].dispatchEvent(new Event('cancel', { cancelable: true }));
      else if (page.kind === 'settings' || page.kind === 'game-settings' || page.kind === 'viewer')
        window.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape', cancelable: true }));
      else if (isStats(page) || page.kind === 'game' && !wide) pop();
      else if (searchOpen || query) closeSearch();
      else if (filter !== 'all') setFilter('all');
      else return;
      event.preventDefault();
    };
    window.addEventListener('ogplay-back', back);
    return () => window.removeEventListener('ogplay-back', back);
  });
  useEffect(closeOnDimmedTap, []);
  useEffect(() => hostPlatform() === 'iOS' ? contextMenuOnLongPress('.ph-card') : undefined, []);

  // Settings and the viewer take the whole window, as on the console (the back key reaches them as Esc); the page they
  // were opened from is rendered under them only while a drag from the left edge uncovers it.
  const viewed = page.kind === 'viewer' ? find(page.id) : undefined;
  const full = page.kind === 'settings' || page.kind === 'game-settings' || isStats(page) || !!(viewed && viewer);
  const under = stack[stack.length - 2], base = full ? isStats(under) ? stack.filter(entry => !isStats(entry)).pop()! : under : page;
  // Side by side, the first game stands in until one is picked; turned upright again, only a picked one keeps its page.
  const split = wide && library.items.length > 0;
  const game = base.kind === 'game' ? find(base.id) : split ? items[0] : undefined;
  const open = (id: string) => setStack([{ kind: 'home' }, { kind: 'game', id }]);
  const consoleView = useRef<HTMLDivElement>(null), homeView = useRef<HTMLDivElement>(null), gameView = useRef<HTMLDivElement>(null);
  const fullView = useRef<HTMLDivElement>(null), statsViews = useRef<(HTMLDivElement | null)[]>([]), homeList = useRef<HTMLElement>(null);
  const peek = useEdgeBack({
    depth: full || game && !split ? stack.length : 0, shared: !full,
    top: () => isStats(page) ? statsViews.current[stack.length - 1] : full ? fullView.current : gameView.current,
    under: () => isStats(under) ? statsViews.current[stack.length - 2] : full ? consoleView.current : homeView.current,
    back: () => { if (full && !isStats(page)) window.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape', cancelable: true })); else pop(); },
  });
  const home = split || !game || !full && peek, homeUnder = home && !!game && !split;
  // The library comes back where it was left.
  useLayoutEffect(() => { if (home) homeList.current?.scrollTo({ top: homeScroll.current }); }, [home, full && !peek]);

  const overlays = <>
    {splash && <Splash ready={startReady} onDone={() => setSplash(false)} />}
    {importing && <ImportWizard file={pendingFile} onClose={() => {
      window.ogplayImportClosed?.(); launcher.closeImport();
    }} onImported={async id => {
      window.ogplayImportClosed?.();
      closeSearch(); await launcher.imported(); setStack([{ kind: 'home' }, { kind: 'game', id }]);
    }} />}
    {launcher.licenseHint && <LicenseHintDialog name={find(launcher.licenseHint)?.display_name ?? launcher.licenseHint}
      busy={busy} onClose={launcher.closeLicenseHint} onApply={launcher.applyLicenseHint} />}
    {dataHint && <DataHintDialog id={dataHint.id} initial={dataHint.hint} name={find(dataHint.id)?.display_name ?? dataHint.id}
      onClose={launcher.closeDataHint} onApplied={launcher.applyDataHint} />}
    {clearing && <ClearDataDialog item={find(clearing.installation_id) ?? clearing} busy={busy}
      onConfirm={() => void clearData(clearing)} onExport={() => launcher.setGameData(clearing)}
      onClose={() => { if (!busy) setClearing(null); }} />}
    {/* After the clear dialog, so an export asked for there opens on top of it. */}
    {launcher.gameData && <GameDataDialog item={find(launcher.gameData.installation_id) ?? launcher.gameData}
      onDone={launcher.refresh} onClose={() => launcher.setGameData(null)} />}
    {removing && <RemoveGameDialog item={removing} busy={busy} onConfirm={withSaves => void launcher.remove(removing, withSaves)}
      onClose={() => { if (!busy) launcher.cancelRemoval(); }} />}
    {launcher.diagnosing && find(launcher.diagnosing) && <DiagnosticsDialog item={find(launcher.diagnosing)!} onClose={() => launcher.setDiagnosing(null)} />}
    {info && find(info) && <InstallInfoDialog item={find(info)!} busy={busy} onClose={() => setInfo('')} />}
    {sheet?.kind === 'sort' && <Sheet title={t('library.sort.label')} onClose={() => setSheet(null)}>{sorts.map(([key, label]) =>
      <SheetItem key={key} label={t(label)} checked={key === sort} onClick={() => { setSort(key); setSheet(null); }} />)}
      <h2>{t('library.view.label')}</h2>
      {([['icons', t('library.view.icons')], ['carts', t('library.view.carts')]] as const).map(([key, label]) =>
        <SheetItem key={key} label={label} checked={key === view} onClick={() => { setView(key); setSheet(null); }} />)}</Sheet>}
    {sheet?.kind === 'actions' && find(sheet.id) && <GameSheet launcher={launcher} game={find(sheet.id)!} close={() => setSheet(null)}
      start={launch} settings={openGameSettings} view={canView ? openViewer : undefined} info={game => setInfo(game.installation_id)}
      stop={game => setSheet({ kind: 'stop', id: game.installation_id })} />}
    {sheet?.kind === 'stop' && find(sheet.id) && <Sheet title={t('library.running.closeTitle', { name: find(sheet.id)!.display_name })} onClose={() => setSheet(null)}>
      <SheetItem label={t('library.running.close')} note={t('library.running.unsavedLost')} danger disabled={busy}
        onClick={() => { const game = find(sheet.id)!; setSheet(null); void act('library.stop', game); }} />
      <SheetItem label={t('common.cancel')} onClick={() => setSheet(null)} /></Sheet>}
    {sheet?.kind === 'switch' && find(sheet.from) && find(sheet.to) && <Sheet title={t('library.running.isRunning', { name: find(sheet.from)!.display_name })} onClose={() => setSheet(null)}>
      <SheetItem label={t('library.running.backTo', { name: find(sheet.from)!.display_name })} disabled={busy}
        onClick={() => { const game = find(sheet.from)!; setSheet(null); resume(game); }} />
      <SheetItem label={t('library.running.closeAndStart', { name: find(sheet.to)!.display_name })} note={t('library.running.oneAtATime')} danger disabled={busy}
        onClick={() => { const from = find(sheet.from)!, to = find(sheet.to)!; setSheet(null); void stopThenStart(from, to); }} />
      <SheetItem label={t('common.cancel')} onClick={() => setSheet(null)} /></Sheet>}
    {!importing && errors.length > 0 && <Modal title={errors[0].title ?? t('common.notice')} onDismiss={launcher.dismissError}
      action={errors[0].game && library.items.some(game => game.installation_id === errors[0].game) &&
        <button onClick={() => { launcher.setDiagnosing(errors[0].game!); launcher.dismissError(); }}>{t('library.diagnostics.title')}</button>}><pre>{errors[0].text}</pre></Modal>}
  </>;

  const leaveSettings = () => { pop(); void refresh().catch(launcher.report); };
  const fullPage = page.kind === 'settings' ? <SettingsPage onBack={leaveSettings} onSaved={applySettings} /> :
    page.kind === 'game-settings' ? <GameSettingsPage id={page.id} item={find(page.id)} skin={skin} cart3d={cart3d} icons={view === 'icons'}
      onBack={leaveSettings} clearData={() => { const game = find(page.id); pop(); if (game) setClearing(game); }}
      moveData={() => { const game = find(page.id); pop(); if (game) launcher.setGameData(game); }} /> :
    viewed && viewer && <CartViewer api={viewer} items={items.some(game => game === viewed) ? items : [viewed]} selected={viewed} skin={skin}
      select={id => setStack(current => [...current.slice(0, -1), { kind: 'viewer', id }])} onBack={pop} />;

  return <>{(!full || peek && !isStats(under)) && <div key="library" ref={consoleView} class={`console phone skin-${skin} ${split ? 'ph-split' : ''}`} inert={full}>
    <Backdrop item={game} skin={skin} still={splash || full} />
    {/* The viewer holds the one 3D canvas, so a game page under it keeps its stage empty until the viewer is gone. */}
    {game && <GamePage key={game.installation_id} page={gameView} launcher={page.kind === 'viewer' && full && cart3d ? { ...launcher, cart3d: 'waiting' } : launcher} game={game} icons={view === 'icons'} back={split ? undefined : pop} more={() => setSheet({ kind: 'actions', id: game.installation_id })}
      start={launch} settings={openGameSettings} view={canView ? openViewer : undefined} stats={openStats} />}
    {home && <div ref={homeView} class="ph-page ph-home" inert={homeUnder}>
      <header class="ph-bar">
        <Brand />
        <span class="ph-spacer" />
        <button class="ph-icon" aria-label={t('library.search.label')} aria-pressed={searchOpen || !!query} onClick={() => searchOpen || query ? closeSearch() : openSearch()}><Glyph name="search" /></button>
        {library.items.length > 0 && <button class="ph-icon" aria-label={t('stats.title')} onClick={() => openStats('')}><Glyph name="stats" /></button>}
        <button class="ph-icon" aria-label={update?.available ? t('library.settingsUpdate') : t('common.settings')} disabled={busy || importing} onClick={() => push({ kind: 'settings' })}><Glyph name="settings" />{update?.available && <i class="update-dot" aria-hidden="true" />}</button>
      </header>
      {(searchOpen || query) && <div class="ph-search">
        <Glyph name="search" />
        <input ref={search} type="search" enterKeyHint="search" placeholder={t('library.search.placeholder')} aria-label={t('library.search.label')} value={query}
          onInput={event => setQuery(event.currentTarget.value)} onKeyDown={event => { if (event.key === 'Enter') event.currentTarget.blur(); }} />
        <button onClick={closeSearch}>{t('common.cancel')}</button>
      </div>}
      <main ref={homeList} class="ph-scroll" aria-busy={loading} onScroll={scrolled}>
        <nav class={`ph-chips ${chipsAway ? 'away' : ''} ${chipsOver ? 'over' : ''}`} aria-label={t('library.filter.label')}>
          {filters.map(([value, label]) => <button key={value} aria-pressed={filter === value} onClick={() => setFilter(value)}>
            {t(label)}<span class="count">{visibleItems(library.items, '', value, 'name').length}</span></button>)}
          <span class="ph-spacer" />
          <button class="sort" aria-label={`${t('library.sort.label')} · ${t('library.view.label')} · ${t(sorts.find(([key]) => key === sort)![1])}`} onClick={() => setSheet({ kind: 'sort' })}>
            {t(sorts.find(([key]) => key === sort)![1])}<Glyph name="down" /></button>
        </nav>
        {running && <button class="ph-running" disabled={busy} onClick={() => resume(running)}>
          <i class="led running" /><span><b>{running.display_name}</b>{switching ? t('library.running.closing') : t('library.status.running')}</span>
          {!switching && <em>{t('library.running.back')}<NextIcon /></em>}</button>}
        {loading ? <p class="ph-empty">{t('library.loading')}</p> :
          library.items.length === 0 ? <div class="ph-welcome">
            <button class="ghost-cart" aria-label={t('library.empty.chooseFile')} disabled={importing} onClick={startImport}>＋</button>
            <div class="kicker"><i />Welcome to OGPlay</div>
            <h1>{t('library.empty.headline', { br: '' })}</h1>
            <p>{t('library.empty.choose')}</p>
            <button class="pill main" disabled={importing} onClick={startImport}>{t('library.empty.chooseFile')}</button>
            <small>{t('library.empty.singleApkOnly')}</small>
          </div> :
          items.length === 0 ? <div class="ph-welcome">
            <h1 class="small">{query ? t('library.filter.emptyMatches') : t('library.filter.emptyCategory')}</h1>
            <button class="pill" onClick={() => { closeSearch(); launcher.resetFilters(); }}>{t('library.filter.clear')}</button>
          </div> :
          <div class={`ph-grid ${view}`}>{items.map(entry => {
            const status = statusOf(entry), tone = entry.running ? 'running' : status.tone;
            return <button key={entry.installation_id} class="ph-card" aria-label={t('{name}，{status}', { name: entry.display_name, status: status.label })}
              aria-pressed={split ? entry === game : undefined} onClick={() => open(entry.installation_id)}
              onContextMenu={event => { event.preventDefault(); setSheet({ kind: 'actions', id: entry.installation_id }); }}>
              {view === 'carts' ? <span class="ph-cart"><TileCart api={cart3d} item={entry} tone={tone} ready={() => tileReady(entry.installation_id)} /></span> : <GameIcon game={entry} />}
              <b class="ph-name">{entry.display_name}</b>
              {/* Ready games say so with the cartridge's own LED; anything else is written out. */}
              {tone !== 'ready' && <small class={`ph-status ${tone}`}><i class={`led ${tone}`} />{entry.running ? t('library.status.running') : status.label}</small>}
            </button>;
          })}</div>}
      </main>
      {library.items.length > 0 && <button class="ph-fab pill main" disabled={importing} onClick={startImport}><b aria-hidden="true">＋</b>{t('common.importGame')}</button>}
    </div>}
    {!full && overlays}
  </div>}
  {/* Statistics pages stay in the document under the one opened from them, so each keeps its place and its chart. */}
  {stack.map((entry, index) => isStats(entry) && <div key={`stats-${index}`} ref={element => { statsViews.current[index] = element; }} class="ph-full" inert={entry !== page}
    style={{ visibility: entry === page || peek && entry === under ? '' : 'hidden' }}>
    <PhoneStatsPage game={entry.kind === 'stats' ? find(entry.id) : undefined} items={library.items} skin={skin} open={openStats} onBack={pop} /></div>)}
  {full && !isStats(page) && <div key="full" ref={fullView} class="ph-full">{fullPage}</div>}</>;
}

interface GameActions {
  start: (game: LibraryItem) => void; settings: (game: LibraryItem) => void; view?: (game: LibraryItem) => void;
}

// One game: its cartridge, the facts the console hero shows (written out here, not left to tooltips) and the actions
// in a bar under the thumb (settings and "⋯" beside the main button). Each fact appears once: version and data pack in the two tiles, the state only when it is
// not plain ready (the play button says that), the folders as the library-tagged tree the settings pages use. The 3D cartridge turns under a drag; a tap opens the viewer. Picked from the icon view,
// the page leads with the game's icon instead, as the library did; the cartridge stays one tap away in "⋯". Beside
// the library there is nothing to go back to: `back` is left out.
function GamePage({ page, launcher, game, icons, back, more, start, settings, view, stats }: GameActions & {
  page: Ref<HTMLDivElement>; launcher: Launcher; game: LibraryItem; icons: boolean; back?: () => void; more: () => void; stats: (id: string) => void;
}) {
  const { busy, importing, cart3d, items } = launcher;
  const status = statusOf(game), tone = game.running ? 'running' : status.tone;
  const detail = game.status === 'running' ? '' : statusDetail(game), profile = profileText(game), external = externalText(game), lastRun = game.running ? null : lastRunText(game), play = playText(game);
  const pack = dataPackPlace(game);
  const position = items.findIndex(entry => entry.installation_id === game.installation_id) + 1;
  return <div ref={page} class="ph-page ph-game">
    {back && <header class="ph-bar">
      <BackButton onClick={back} />
    </header>}
    <main class="ph-scroll">
      {icons ? <div class="ph-icon-hero">
        <GameIcon game={game} />
        {(game.running || status.tone !== 'ready') && <span class={`flag ${tone}`}>{game.running ? t('library.status.runningBadge') : status.label}</span>}
      </div> :
      <div class="ph-showcase">
        {(game.running || status.tone !== 'ready') && <span class={`flag ${tone}`}>{game.running ? t('library.status.runningBadge') : status.label}</span>}
        {cart3d ? <Hero3D api={cart3d} item={game} tone={tone} shown={() => { /* no splash waits on it here */ }} neighbours={[]} inspect={() => view?.(game)} /> :
          <><div class="float"><div class="tilt"><Cartridge item={game} tone={tone} hero /></div></div><div class="floor" /></>}
      </div>}
      <section class="ph-info">
        <div class="kicker"><i />{position > 0 ? `No.${String(position).padStart(2, '0')} / ${String(items.length).padStart(2, '0')}` : 'OGPlay'}</div>
        <h1>{game.display_name}</h1>
        <p class="mono">{game.package ? <CopyPath text={game.package} /> : t('library.packageUnavailable')}</p>
        <dl class="ph-stats">
          <div><dt>{t('common.version')}</dt><dd class="ph-version"><span>{game.version_name || (game.version_code === null ? t('library.status.metadataUnavailable') : String(game.version_code))}</span>
            {game.version_name && game.version_code !== null && <small>{game.version_code}</small>}</dd></div>
          {profile && <div><dt>Profile</dt><dd>{profile.value}</dd></div>}
          <div><dt>{t('common.dataPack')}</dt><dd>{external.value}</dd></div>
        </dl>
        {(game.running || tone !== 'ready' || detail) && <div class={`ph-state ${tone}`}><i class={`led ${tone}`} />
          <div><b>{game.running ? t('library.status.running') : status.label}</b>{detail && <small>{detail}</small>}</div></div>}
        {hostPlatform() === 'iOS' && game.last_run && !game.running && !game.last_run.failed &&
          <div class="ph-state"><i class="led ready" /><b>{t('library.lastRun.success')} · {new Date(game.last_run.ended_at ?? game.last_run.started_at).toLocaleString()}</b></div>}
        {lastRun && <div class="ph-state danger"><i class="led danger" />
          <div><b>{lastRun.label}</b>{lastRun.error && <small>{lastRun.error}</small>}</div></div>}
        {lastRun && <button class="pill ph-fix" onClick={() => launcher.setDiagnosing(game.installation_id)}>{t('library.diagnostics.title')}</button>}
        {game.status === 'damaged' && !game.running && <button class="pill ph-fix" disabled={busy} onClick={() => launcher.requestRemoval(game)}>{t('library.deleteAndReimport')}</button>}
        <div class="ph-facts">
          <FolderRows label={t('library.info.gameDirectory')} path={game.game_directory} busy={busy} places={pack ? [pack] : []} />
          {play && <button class="folders" onClick={() => stats(game.installation_id)}><div class="fr"><span class="fr-label">{t('library.play.title')}</span>
            <span class="fr-path">{play.label}</span><NextIcon /></div></button>}
          {game.imported_at && <div class="folders"><div class="fr"><span class="fr-label">{t('library.info.importedAt')}</span>
            <span class="fr-path">{game.imported_at.slice(0, 10)}</span></div></div>}
        </div>
      </section>
    </main>
    <footer class="ph-actions">
      <button class="pill ph-square" aria-label={t('common.gameSettings')} disabled={busy || importing} onClick={() => settings(game)}><Glyph name="settings" /></button>
      <button class="pill ph-square" aria-label={t('common.more')} onClick={more}><MoreIcon /></button>
      {game.running
        ? <button class="pill main" disabled={busy} onClick={() => start(game)}><i class="led running" />{t('library.running.back')}</button>
        : <button class="pill main" disabled={busy || !game.can_launch} onClick={() => start(game)}>{t('library.play')}</button>}
    </footer>
  </div>;
}

// Long press on a card, or 'common.more' on a game page: everything one entry offers here.
function GameSheet({ launcher, game, close, start, settings, view, info, stop }: GameActions & {
  launcher: Launcher; game: LibraryItem; close: () => void; info: (game: LibraryItem) => void; stop: (game: LibraryItem) => void;
}) {
  const { busy, importing } = launcher;
  const then = (action: () => void) => () => { close(); action(); };
  return <Sheet title={game.display_name} onClose={close}>
    {game.running ? <>
      <SheetItem glyph="play" label={t('library.running.back')} disabled={busy} onClick={then(() => start(game))} />
      <SheetItem glyph="stop" label={t('library.running.close')} note={t('library.running.unsavedLost')} danger disabled={busy} onClick={then(() => stop(game))} />
    </> : <SheetItem glyph="play" label={t('library.play')} disabled={busy || !game.can_launch} note={game.can_launch ? undefined : statusDetail(game)} onClick={then(() => start(game))} />}
    <SheetItem glyph="settings" label={t('common.gameSettings')} note={t('common.appliesNextLaunch')} disabled={busy || importing} onClick={then(() => settings(game))} />
    <SheetItem glyph="info" label={t('common.installInfo')} onClick={then(() => info(game))} />
    <SheetItem glyph="diagnostics" label={t('library.diagnostics.title')} note={t('library.diagnostics.hint')} onClick={then(() => launcher.setDiagnosing(game.installation_id))} />
    {view && <SheetItem glyph="cartridge" label={t('library.viewCartridge')} note={t('library.viewCartridgeHint')} onClick={then(() => view(game))} />}
    <SheetItem glyph="transfer" label={t('gameData.menu')} note={t('gameData.menuHint')} disabled={busy || importing || game.running}
      onClick={then(() => launcher.setGameData(game))} />
    <SheetItem glyph="erase" label={t('common.clearGameData')} note={t('library.clearDataHint')} danger disabled={busy || importing || game.running}
      onClick={then(() => launcher.setClearing(game))} />
    <SheetItem glyph="trash" label={t('common.deleteGame')} note={t('library.savesDeletedOnDelete')} danger disabled={busy || importing || game.running} onClick={then(() => launcher.requestRemoval(game))} />
  </Sheet>;
}
