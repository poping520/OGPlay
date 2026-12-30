import { afterEach, describe, expect, it } from 'vitest';
import { setLanguage } from '../shared/i18n';
import type { PlaySession } from '../shared/rpc';
import { chartAxis, chartBars, dayText, durationText, exitText, sessionTimes, splitUnit, sumBars, today } from './stats';

const now = new Date(2026, 11, 30, 15, 20), day = today(now);
const session = (values: Partial<PlaySession> = {}): PlaySession =>
  ({ installation_id: 'one', start: 1798559400, end: 1798561200, timezone: 480, seconds: 1700, exit: 'closed', ...values });

describe('play statistics', () => {
  afterEach(() => setLanguage('zh-CN'));

  it('sums runs into the last 30 days and the last 12 calendar months', () => {
    const history: [number, number, number][] = [[day - 400, 999, 9], [Date.UTC(2026, 0, 1) / 86_400_000, 60, 1], [day - 30, 120, 1], [day - 29, 600, 2], [day, 1800, 1]];
    const days = chartBars(history, 'days', now), months = chartBars(history, 'months', now);
    expect(days).toHaveLength(30);
    expect([days[0], days[29]].map(bar => [bar.seconds, bar.runs])).toEqual([[600, 2], [1800, 1]]);
    expect(days.map(bar => bar.tick).filter(Boolean)).toEqual(['12/2', '12/9', '12/16', '12/23', '今天']);
    expect(sumBars(days)).toEqual({ seconds: 2400, runs: 3, active: 2 });
    expect(months.map(bar => bar.seconds)).toEqual([60, 0, 0, 0, 0, 0, 0, 0, 0, 0, 120, 2400]);
    expect([months[0].tick, months[11].tick]).toEqual(['1月', '12月']);
    // In March the twelve months start in the year before.
    expect(chartBars([], 'months', new Date(2026, 2, 5))[0].name).toBe('2025年4月');
  });
  it('marks the axis at round values in one unit', () => {
    const axis = (minutes: number) => {
      const { top, lines } = chartAxis([{ seconds: minutes * 60, runs: 1, name: '', tick: '' }]);
      return [top / 60, ...lines.map(line => line.label)];
    };
    expect(axis(0)).toEqual([10, '0', '10 分']);
    expect(axis(83)).toEqual([90, '0', '30 分', '60 分', '90 分']);
    expect(axis(200)).toEqual([240, '0', '1 时', '2 时', '3 时', '4 时']);
    expect(axis(60 * 73)).toEqual([4800, '0', '20 时', '40 时', '60 时', '80 时']);
  });
  it('words days, clock times, lengths and endings', () => {
    expect([0, 1, 5, 400].map(ago => dayText(day - ago, now))).toEqual(['今天', '昨天', '12月25日', '2025年11月25日']);
    // 23:50 where it was played, whatever this machine's time zone is.
    expect(sessionTimes(session(), now)).toEqual({ day: '昨天', span: '23:50 – 00:20' });
    expect([30, 1800, 3600, 4200, 7200].map(durationText)).toEqual(['不到 1 分钟', '30 分钟', '1 小时', '1 小时 10 分', '2 小时']);
    expect(['12.5 小时', '12,5 ч', '1 234회', '不到 1 分钟'].map(splitUnit)).toEqual([['12.5', '小时'], ['12,5', 'ч'], ['1 234', '회'], ['不到 1 分钟', '']]);
    expect(exitText(session({ exit: 'interrupted' }), false)).toEqual({ label: '意外中断', tone: 'warning' });
    expect(exitText(session({ exit: 'interrupted' }), true).tone).toBe('running');
    expect(exitText(session({ exit: 'teleported' }), false)).toEqual({ label: '其他', tone: '' });
    setLanguage('en-US');
    expect(dayText(day, now)).toBe('Today');
  });
});
