import type { LibraryItem, PlayHistory, PlaySession } from '../shared/rpc';
import { language, t } from '../shared/i18n';
import { playTime } from '../library/library';

// What the statistics page works out from the host's play history. A day is its number since 1970-01-01 in the player's
// calendar (the host counts them the same way), so dates are formatted as UTC throughout.
export type Range = 'days' | 'months';
export interface Bar { seconds: number; runs: number; name: string; tick: string }
export interface Sum { seconds: number; runs: number; active: number }

const DAY_MS = 86_400_000;
export const today = (now = new Date()) => Date.UTC(now.getFullYear(), now.getMonth(), now.getDate()) / DAY_MS;
const format = (day: number, options: Intl.DateTimeFormatOptions) =>
  new Date(day * DAY_MS).toLocaleDateString(language(), { ...options, timeZone: 'UTC' });
const yearOf = (day: number) => new Date(day * DAY_MS).getUTCFullYear();

/** 'Today', 'Yesterday' or the date, with its year unless it is this one. */
export function dayText(day: number, now = new Date()): string {
  const ago = today(now) - day;
  if (ago === 0 || ago === 1) {
    const text = new Intl.RelativeTimeFormat(language(), { numeric: 'auto' }).format(-ago, 'day');
    return text.charAt(0).toLocaleUpperCase(language()) + text.slice(1);
  }
  return format(day, { month: 'short', day: 'numeric', ...(yearOf(day) === yearOf(today(now)) ? {} : { year: 'numeric' }) });
}
/** A run's day and its clock times, in the time zone it was played in. */
export function sessionTimes(session: PlaySession, now = new Date()): { day: string; span: string } {
  const local = (seconds: number) => (seconds + session.timezone * 60) * 1000;
  const clock = (seconds: number) => new Date(local(seconds)).toLocaleTimeString(language(), { hour: '2-digit', minute: '2-digit', hourCycle: 'h23', timeZone: 'UTC' });
  return { day: dayText(Math.floor(local(session.start) / DAY_MS), now), span: `${clock(session.start)} – ${clock(session.end)}` };
}
/** A length to the minute, for single runs and chart values; totals use playTime. */
export function durationText(seconds: number): string {
  const minutes = Math.floor(seconds / 60);
  return minutes > 60 && minutes % 60 ? t('stats.hoursMinutes', { h: Math.floor(minutes / 60), m: minutes % 60 }) : playTime(seconds);
}
/** "12.5 h" as its number and its unit, so the unit can be set smaller; text that is no plain number stays whole. */
export function splitUnit(text: string): [string, string] {
  const parts = /^([\d.,\s]*\d)\s*(\D+)$/.exec(text);
  return parts ? [parts[1], parts[2]] : [text, ''];
}

const exits: Record<string, [string, string]> = {
  closed: ['stats.exit.closed', ''], exited: ['stats.exit.exited', ''], fault: ['stats.exit.fault', 'danger'],
  crashed: ['stats.exit.crashed', 'danger'], interrupted: ['stats.exit.interrupted', 'warning'],
};
/** How a run ended, with its LED tone when it did not end well. The run in progress is on record as interrupted. */
export function exitText(session: PlaySession, running: boolean): { label: string; tone: string } {
  if (running && session.exit === 'interrupted') return { label: t('library.status.running'), tone: 'running' };
  const [id, tone] = exits[session.exit] ?? ['stats.exit.other', ''];
  return { label: t(id), tone };
}

/** One bar for each of the last 30 days or 12 calendar months, the current one last. */
export function chartBars(days: PlayHistory['days'], range: Range, now = new Date()): Bar[] {
  const last = today(now), month = now.getFullYear() * 12 + now.getMonth();
  const bars: Bar[] = Array.from({ length: range === 'days' ? 30 : 12 }, (_, index) => {
    if (range === 'days') {
      const day = last - 29 + index;
      return { seconds: 0, runs: 0, name: format(day, { month: 'short', day: 'numeric' }),
        tick: day === last ? dayText(day, now) : (last - day) % 7 ? '' : format(day, { month: 'numeric', day: 'numeric' }) };
    }
    const first = Date.UTC(now.getFullYear(), now.getMonth() - 11 + index) / DAY_MS;
    return { seconds: 0, runs: 0, name: format(first, { year: 'numeric', month: 'long' }), tick: format(first, { month: 'short' }) };
  });
  for (const [day, seconds, runs] of days) {
    const date = new Date(day * DAY_MS);
    const bar = bars[range === 'days' ? day - last + 29 : date.getUTCFullYear() * 12 + date.getUTCMonth() - month + 11];
    if (bar) { bar.seconds += seconds; bar.runs += runs; }
  }
  return bars;
}
export const sumBars = (bars: Bar[]): Sum => bars.reduce((sum, bar) =>
  ({ seconds: sum.seconds + bar.seconds, runs: sum.runs + bar.runs, active: sum.active + (bar.runs ? 1 : 0) }), { seconds: 0, runs: 0, active: 0 });

const STEPS = [10, 15, 30, 60, 120, 300, 600, 1200, 3000, 6000, 12_000, 30_000, 60_000];
/** Grid lines at round values, at most four above zero, all in one unit; `top` in seconds. */
export function chartAxis(bars: Bar[]): { top: number; lines: { seconds: number; label: string }[] } {
  const max = Math.max(...bars.map(bar => bar.seconds)) / 60;
  const step = STEPS.find(value => max <= value * 4) ?? Math.ceil(max / 240) * 60;
  const count = Math.max(1, Math.ceil(max / step)), hours = count * step > 120;
  return { top: count * step * 60, lines: Array.from({ length: count + 1 }, (_, index) => {
    const minutes = index * step;
    return { seconds: minutes * 60, label: !minutes ? '0' : hours ? t('stats.axis.hours', { n: minutes / 60 }) : t('stats.axis.minutes', { n: minutes }) };
  }) };
}

/** The games with recorded runs, longest played first. */
export const playedGames = (items: LibraryItem[]) => items.filter(item => item.play)
  .sort((a, b) => b.play!.seconds - a.play!.seconds || a.display_name.localeCompare(b.display_name, language(), { numeric: true }));
