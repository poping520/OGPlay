import { useEffect, useState } from 'preact/hooks';
import { rpc, type LibraryItem, type PlayHistory } from '../shared/rpc';
import { t } from '../shared/i18n';
import { playTime } from '../library/library';
import { chartAxis, chartBars, dayText, durationText, sessionTimes, splitUnit, sumBars, type Range } from './stats';
import './stats.css';

// What the desktop and the phone statistics pages share: reading the history, the four figures and the chart.

export interface Loaded { id: string; history?: PlayHistory; error?: string }
/** The history of one game, or of all with an empty id. The last one read stays until the next arrives, under its own
 *  id, so switching games does not flash an empty page. Read again when the library reports other totals. */
export function usePlayHistory(id: string, items: LibraryItem[]): Loaded | null {
  const [loaded, setLoaded] = useState<Loaded | null>(null);
  const totals = JSON.stringify(items.filter(item => !id || item.installation_id === id).map(item => [item.play, item.running]));
  useEffect(() => {
    let current = true;
    void rpc<{ history: PlayHistory }>('library.play_history', id ? { installation_id: id } : {}).then(
      ({ history }) => { if (current) setLoaded({ id, history }); },
      reason => { if (current) setLoaded({ id, error: reason instanceof Error ? reason.message : String(reason) }); });
    return () => { current = false; };
  }, [id, totals]);
  return loaded;
}

export function Figures({ history, items, game }: { history: PlayHistory; items: LibraryItem[]; game?: LibraryItem }) {
  const recent = sumBars(chartBars(history.days, 'days'));
  const seconds = history.days.reduce((sum, day) => sum + day[1], 0), runs = history.days.reduce((sum, day) => sum + day[2], 0);
  const last = history.sessions[0];
  const figures = [
    [t('library.play.title'), playTime(seconds), t('stats.last30', { value: playTime(recent.seconds) })],
    [t('library.play.count'), t('library.play.runs', { n: runs }), t('stats.last30', { value: t('library.play.runs', { n: recent.runs }) })],
    game ? [t('stats.average'), playTime(seconds / runs), t('stats.longest', { time: durationText(history.longest) })]
      : [t('stats.gamesPlayed'), t('library.gameCount', { n: items.filter(item => item.play).length }), t('stats.inLibrary', { n: items.length })],
    [t('library.play.last'), sessionTimes(last).day, game ? t('stats.first', { date: dayText(history.days[0][0]) })
      : items.find(item => item.installation_id === last.installation_id)?.display_name ?? last.installation_id],
  ];
  return <div class="st-tiles">{figures.map(([label, text, note]) => {
    const [value, unit] = splitUnit(text);
    return <div key={label} class="st-tile"><span>{label}</span><b title={text}>{value}{unit && <i>{unit}</i>}</b><em title={note}>{note}</em></div>;
  })}</div>;
}

export function Chart({ history }: { history: PlayHistory }) {
  const [range, setRange] = useState<Range>('days');
  const [tip, setTip] = useState(-1);
  const bars = chartBars(history.days, range), sum = sumBars(bars), axis = chartAxis(bars);
  const height = (seconds: number) => `${seconds / axis.top * 100}%`;
  const peak = sum.seconds ? bars.reduce((best, bar, index) => bar.seconds > bars[best].seconds ? index : best, 0) : -1;
  const choose = (next: Range) => { setRange(next); setTip(-1); };
  const time = playTime(sum.seconds);
  // Labels wider than their bar lean inwards near either end.
  const lean = (index: number) => { const at = (index + .5) / bars.length; return at > .8 ? 'r' : at < .2 ? 'l' : ''; };
  return <section class="st-card">
    <div class="st-cap"><div><h2>{range === 'days' ? t('stats.daily') : t('stats.monthly')}</h2>
      <p>{!sum.runs ? t('stats.noRuns') : range === 'days' ? t('stats.dailySum', { time, n: sum.active }) : t('stats.monthlySum', { time, n: sum.active })}</p></div>
      <div class="seg" role="radiogroup" aria-label={t('stats.range')}>{([['days', t('stats.range.days')], ['months', t('stats.range.months')]] as const).map(([key, label]) =>
        <button key={key} role="radio" aria-checked={range === key} class={range === key ? 'on' : ''} onClick={() => choose(key)}>{label}</button>)}</div></div>
    <div class="st-chart">
      {axis.lines.map(line => <div key={line.seconds} class="g" style={{ bottom: height(line.seconds) }}><span>{line.label}</span></div>)}
      <div class={`st-bars ${range}`} role="list" onPointerLeave={event => { if (event.pointerType === 'mouse') setTip(-1); }}>{bars.map((bar, index) => {
        const value = bar.runs ? `${durationText(bar.seconds)} · ${t('library.play.runs', { n: bar.runs })}` : t('stats.noRuns');
        return <div key={`${range}${index}`} role="listitem" aria-label={`${bar.name} · ${value}`} class={tip === index ? 'tip' : ''}
          onPointerEnter={event => { if (event.pointerType === 'mouse') setTip(index); }} onClick={() => setTip(index)}>
          {bar.seconds > 0 && <i style={{ height: `max(2px, ${height(bar.seconds)})` }} />}
          {index === peak && tip < 0 && <b class={lean(index)} style={{ bottom: height(bar.seconds) }}>{durationText(bar.seconds)}</b>}
          {bar.tick && <span>{bar.tick}</span>}
          {tip === index && <em class={lean(index)}>{bar.name}<br />{value}</em>}
        </div>;
      })}</div>
    </div>
  </section>;
}

const FIRST = 8, STEP = 50;
/** The newest runs, a few first; the host sends only so many of them, and past the last one the list says so. */
export function Sessions({ history, title, row }: { history: PlayHistory; title: string; row: (session: PlayHistory['sessions'][number]) => preact.JSX.Element }) {
  const [shown, setShown] = useState(FIRST);
  const runs = history.days.reduce((sum, day) => sum + day[2], 0), listed = history.sessions.length;
  return <section class="st-card">
    <div class="st-cap"><div><h2>{title}</h2></div></div>
    <div class="st-list">{history.sessions.slice(0, shown).map(row)}</div>
    {shown < listed ? <button class="st-more" onClick={() => setShown(shown + STEP)}>{t('stats.more', { n: runs - shown })}</button>
      : listed < runs && <p class="st-end">{t('stats.onlyNewest', { n: listed })}</p>}
  </section>;
}

/** In place of the figures: the error, or that nothing has been played yet. */
export function Placeholder({ error }: { error?: string }) {
  return <section class="st-card st-empty">{error ? <pre role="alert">{error}</pre> : <><b>{t('stats.empty')}</b><p>{t('stats.emptyHint')}</p></>}</section>;
}
