import { useEffect, useRef } from 'preact/hooks';
import type { LibraryItem } from '../shared/rpc';
import { t } from '../shared/i18n';
import { Back, Brand, type Skin } from '../kit';
import { Key } from '../../../packages/ui-kit/key';
import { GameIcon } from '../library/game-icon';
import { playTime, versionLabel } from '../library/library';
import { GroupIcon, SettingsBackdrop } from '../settings/settings-ui';
import { durationText, exitText, playedGames, sessionTimes } from './stats';
import { Chart, Figures, Placeholder, Sessions, usePlayHistory } from './stats-view';

// Desktop statistics: the settings pages' frame, with all games and each played one (longest first) at the side.
export function StatsPage({ id, items, skin, busy, select, start, onBack }: {
  id: string; items: LibraryItem[]; skin: Skin; busy: boolean; select: (id: string) => void; start: (game: LibraryItem) => void; onBack: () => void;
}) {
  const played = playedGames(items), order = ['', ...played.map(item => item.installation_id)];
  const find = (key: string) => items.find(item => item.installation_id === key);
  const selected = find(id), loaded = usePlayHistory(id, items);
  // The page follows the history just read; the side already marks the next choice.
  const game = loaded ? find(loaded.id) : selected, history = loaded?.history;
  const groups = useRef<HTMLElement>(null), main = useRef<HTMLElement>(null);
  const launch = () => { if (selected?.can_launch && !selected.running && !busy) start(selected); };
  useEffect(() => { groups.current?.querySelector('.on')?.scrollIntoView({ block: 'nearest' }); }, [id]);
  useEffect(() => { main.current?.scrollTo({ top: 0 }); }, [loaded?.id]);
  useEffect(() => {
    const keydown = (event: KeyboardEvent) => {
      if (event.metaKey || event.ctrlKey || event.altKey) return;
      const button = (event.target as HTMLElement | null)?.closest?.('button');
      if (event.key === 'Escape' || event.key === 'b') { event.preventDefault(); onBack(); }
      else if (event.key === 'ArrowUp' || event.key === 'ArrowDown') {
        event.preventDefault();
        const next = Math.min(order.length - 1, Math.max(0, order.indexOf(id) + (event.key === 'ArrowDown' ? 1 : -1)));
        select(order[next]);
        if (groups.current?.contains(button ?? null)) groups.current!.querySelectorAll('button')[next]?.focus();
      // Enter presses the focused button, unless that is the game already picked.
      } else if (event.key === 'a' || event.key === 'Enter' && (!button || button.getAttribute('aria-current') === 'page')) { event.preventDefault(); launch(); }
    };
    window.addEventListener('keydown', keydown);
    return () => window.removeEventListener('keydown', keydown);
  });
  const choice = (key: string, icon: preact.JSX.Element, name: string, seconds: number) =>
    <button key={key} class={key === id ? 'on' : ''} aria-current={key === id ? 'page' : undefined} title={name} onClick={() => select(key)}>
      {icon}<span class="nm">{name}</span><span class="n">{seconds ? playTime(seconds) : ''}</span></button>;
  return <div class={`cfg skin-${skin}`}>
    <SettingsBackdrop icon={game?.icon ?? ''} />
    <header class="cfg-top"><Brand /><Back onClick={onBack} /><span class="crumb"><b>{t('stats.title')}</b></span></header>
    <aside class="cfg-side"><nav class="groups" ref={groups} aria-label={t('stats.chooseGame')}>
      {choice('', <GroupIcon name="stats" />, t('stats.allGames'), played.reduce((sum, item) => sum + item.play!.seconds, 0))}
      {played.length > 0 && <div class="groups-h">{t('stats.byTime')}</div>}
      {played.map(item => choice(item.installation_id, <GameIcon game={item} />, item.display_name, item.play!.seconds))}
    </nav></aside>
    <main class="cfg-main" ref={main}>{loaded && <div class="st" key={loaded.id}>
      <div class="st-head">{game && <GameIcon game={game} />}
        <div><h1 title={game?.display_name}>{game ? game.display_name : t('stats.allGames')}</h1><p>{game ? `${t('common.version')} ${versionLabel(game)}` : t('stats.localOnly')}</p></div>
        {game && <button class="pill main" disabled={busy || game.running || !game.can_launch} onClick={() => start(game)}><Key>A</Key>{game.running ? t('library.status.running') : t('library.play')}</button>}</div>
      {history?.sessions.length ? <>
        <Figures history={history} items={items} game={game} />
        <Chart history={history} />
        <Sessions history={history} title={game ? t('stats.sessions') : t('stats.recent')} row={session => {
          const of = find(session.installation_id), { day, span } = sessionTimes(session);
          const { label, tone } = exitText(session, !!of?.running && session === history.sessions.find(entry => entry.installation_id === session.installation_id));
          const name = of?.display_name ?? session.installation_id;
          return <div key={`${session.installation_id}/${session.start}`} class={`st-row ${game ? '' : 'all'}`}>
            {game ? <><b>{day}</b><span class="t">{span}</span></>
              : <><span class="n">{of && <GameIcon game={of} />}<b title={name}>{name}</b></span><span class="t">{day} {span}</span></>}
            <span class={`x ${tone ? 'bad' : ''}`}>{tone && <i class={`led ${tone}`} />}{label}</span><span class="d">{durationText(session.seconds)}</span></div>;
        }} />
      </> : <Placeholder error={loaded.error} />}
    </div>}</main>
    <footer class="cfg-foot">
      <span class="hk"><Key>↑ ↓</Key>{t('stats.chooseGame')}</span><span class="hk"><Key>A</Key>{t('library.play')}<kbd>Enter</kbd></span><span class="hk"><Key>B</Key>{t('common.back')}<kbd>Esc</kbd></span>
    </footer>
  </div>;
}
