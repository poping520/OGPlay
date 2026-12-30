import type { LibraryItem } from '../shared/rpc';
import { t } from '../shared/i18n';
import type { Skin } from '../kit';
import { Backdrop } from '../cartridge/cartridge';
import { GameIcon } from '../library/game-icon';
import { playTime } from '../library/library';
import { BackButton } from '../phone/parts';
import { durationText, exitText, playedGames, sessionTimes } from './stats';
import { Chart, Figures, Placeholder, Sessions, usePlayHistory } from './stats-view';

// Statistics on the phone: one game's page with its runs, or without a game the ranking of all, each opening its page.
export function PhoneStatsPage({ game, items, skin, open, onBack }: {
  game?: LibraryItem; items: LibraryItem[]; skin: Skin; open: (id: string) => void; onBack: () => void;
}) {
  const loaded = usePlayHistory(game?.installation_id ?? '', items), history = loaded?.history;
  const played = playedGames(items);
  return <div class={`console phone skin-${skin}`}>
    <Backdrop item={game} skin={skin} still />
    <div class="ph-page">
      <header class="ph-bar"><BackButton onClick={onBack} />
        {game ? <><div class="st-title"><GameIcon game={game} /><h1>{game.display_name}</h1></div>
          <button class="st-all" onClick={() => open('')}>{t('stats.allGames')}</button></> : <h1>{t('stats.title')}</h1>}</header>
      <main class="ph-scroll">{loaded && <div class="st">
        {history?.sessions.length ? <>
          <Figures history={history} items={items} game={game} />
          <Chart history={history} />
          {game ? <Sessions history={history} title={t('stats.sessions')} row={session => {
            const { day, span } = sessionTimes(session), { label, tone } = exitText(session, game.running && session === history.sessions[0]);
            return <div key={session.start} class="st-hist"><div><b>{day} {span}</b><span class={tone ? 'bad' : ''}>{tone && <i class={`led ${tone}`} />}{label}</span></div>
              <em>{durationText(session.seconds)}</em></div>;
          }} /> : <section class="st-card"><div class="st-cap"><div><h2>{t('stats.ranking')}</h2></div></div>
            <div class="st-list">{played.map(item => <button key={item.installation_id} class="st-rank" onClick={() => open(item.installation_id)}>
              <GameIcon game={item} /><span><b>{item.display_name}</b><u style={{ width: `${item.play!.seconds / Math.max(1, played[0].play!.seconds) * 100}%` }} /></span>
              <em>{playTime(item.play!.seconds)}<small>{t('library.play.runs', { n: item.play!.runs })}</small></em></button>)}</div></section>}
        </> : <Placeholder error={loaded.error} />}
      </div>}</main>
    </div>
  </div>;
}
