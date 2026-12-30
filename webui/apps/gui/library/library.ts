import type { GameSettings } from '../settings/game-settings';
import type { LastRun, LibraryItem, LibraryStorage } from '../shared/rpc';
import { formatBytes } from '../import/import';
import { language, t } from '../shared/i18n';

export type Filter = 'all' | 'launchable' | 'attention';
export const sorts = [['name', 'library.sort.name'], ['recent', 'library.sort.recent'], ['playtime', 'library.sort.playtime'],
  ['newest', 'library.sort.newest'], ['oldest', 'library.sort.oldest']] as const;
export type Sort = typeof sorts[number][0];
/** The remembered sort order; by name when nothing valid was remembered. */
export function sortOf(value: string | null): Sort { return sorts.find(([key]) => key === value)?.[0] ?? 'name'; }
export const filters: readonly (readonly [Filter, string])[] = [['all', 'library.filter.all'], ['launchable', 'library.filter.launchable'], ['attention', 'library.filter.attention']];
export const statuses: Record<string, { label: string; tone: string }> = {
  damaged: { label: 'library.status.damaged', tone: 'danger' },
  profile_catalog_unavailable: { label: 'library.status.profileUnavailable', tone: 'danger' },
  missing_external: { label: 'library.status.missingDataPack', tone: 'warning' },
  running: { label: 'library.status.running', tone: 'running' },
  ready: { label: 'library.status.ready', tone: 'ready' },
};
// Host status as shown: translated label and LED tone; an unknown status reads as a warning.
export function statusOf(item: LibraryItem): { label: string; tone: string } {
  const status = statuses[item.status] ?? { label: 'library.status.unknown', tone: 'warning' };
  return { ...status, label: t(status.label) };
}
export interface Worded { value: string; detail: string }
// The host sends codes, ids and paths; every sentence about them is written here, in the launcher language.
export function externalText(item: LibraryItem): Worded {
  const { status, value: path, owned } = item.external;
  if (status === 'ready') return { value: t('library.condition.ready'), detail: owned ? t('library.condition.copied', { path }) : t('library.condition.linked', { path }) };
  if (status === 'missing') return { value: t('library.condition.missing'), detail: t('library.condition.externalUnavailable', { path }) };
  if (status === 'not_required') return { value: t('library.condition.notSet'), detail: t('library.condition.chooseExternal') };
  return { value: t('library.condition.unknown'), detail: t('library.condition.metadataUnavailable') };
}
/** Size text for one install-info storage cell: measuring, failed, nothing there yet (`absent`), or the byte count. */
export function storageText(storage: LibraryStorage | 'failed' | undefined, bytes: number | null | undefined, absent: string): string {
  if (storage === undefined) return t('library.info.measuring');
  if (storage === 'failed') return t('library.info.unreadable');
  return bytes == null ? t(absent) : formatBytes(bytes);
}
export function profileText(item: LibraryItem): Worded | null {
  if (!item.profile) return null;
  const { status, value } = item.profile;
  if (status === 'ready') return { value, detail: t('library.condition.profileMatched') };
  if (status === 'missing') return { value, detail: t('library.condition.profileMissing') };
  return { value: t('library.condition.unknown'), detail: t('library.condition.profilesUnavailable', { error: value }) };
}
/** Why the entry needs attention or cannot start now; empty when it is ready. */
export function statusDetail(item: LibraryItem): string {
  switch (item.status) {
  case 'damaged': return t('library.condition.damaged', { reason: item.damage_reason ?? t('library.status.metadataUnavailable') });
  case 'profile_catalog_unavailable': return item.profile?.status === 'missing'
    ? t('library.condition.profileMissingFix', { id: item.profile.value })
    : t('library.condition.profilesUnavailableFix', { error: item.profile?.value ?? '' });
  case 'missing_external': return item.external.owned
    ? t('library.condition.copiedMissingFix', { path: item.external.value })
    : t('library.condition.externalUnavailableFix', { path: item.external.value });
  case 'running': return t('library.condition.running');
  default: return '';
  }
}
const runOutcomes: Record<string, string> = {
  startup_failed: 'library.lastRun.failedToStart', fault: 'library.lastRun.error', crashed: 'library.lastRun.crashed',
  no_frame: 'library.lastRun.noFrames', interrupted: 'library.lastRun.cutOff',
};
/** The failed last run in the launcher language: what happened and when, apart and as one label; the host's error text is only the tooltip.
 *  Null when the last run went well. */
export function lastRunText(item: LibraryItem): { outcome: string; when: string; label: string; error: string } | null {
  const run = item.last_run;
  if (!run?.failed) return null;
  const outcome = t(runOutcomes[run.outcome] ?? 'library.lastRun.exitError');
  const time = Date.parse(run.ended_at ?? run.started_at);
  const when = Number.isFinite(time)
    ? new Date(time).toLocaleString(undefined, { month: '2-digit', day: '2-digit', hour: '2-digit', minute: '2-digit' }) : '';
  return {
    outcome, when, label: when ? `${outcome} · ${when}` : outcome,
    error: run.error ?? run.exit_error ?? '',
  };
}
/** A played time in one unit: minutes below an hour, else hours to one decimal. */
export function playTime(seconds: number): string {
  const minutes = Math.floor(seconds / 60);
  const number = (value: number) => new Intl.NumberFormat(language(), { maximumFractionDigits: 1 }).format(value);
  return minutes < 1 ? t('library.play.underMinute') : minutes < 60 ? t('library.play.minutes', { n: number(minutes) }) :
    t('library.play.hours', { n: number(Math.floor(minutes / 6) / 10) });
}
/** How long, how often and when last a game was played, in the launcher language; null before its first recorded run. */
export function playText(item: LibraryItem, now = new Date()): { time: string; count: string; runs: string; when: string; label: string } | null {
  if (!item.play) return null;
  const time = playTime(item.play.seconds), last = new Date(item.play.last_played * 1000);
  const day = (date: Date) => Date.UTC(date.getFullYear(), date.getMonth(), date.getDate()) / 86_400_000;
  const days = Math.max(0, day(now) - day(last));
  const when = days < 30 ? new Intl.RelativeTimeFormat(language(), { numeric: 'auto' }).format(-days, 'day') : last.toLocaleDateString(language());
  const runs = t('library.play.runs', { n: item.play.runs });
  return { time, count: new Intl.NumberFormat(language()).format(item.play.runs), runs, when, label: `${time} · ${runs} · ${when}` };
}
/** First letters of a name's words with its numbers kept whole: "Dungeon Hunter 2 HD" gives "dh2hd". */
function initials(name: string): string {
  const words = name.toLocaleLowerCase().replace(/['’]/g, '').match(/\p{N}+|[\p{L}\p{M}]+/gu) ?? [];
  return words.map(word => /^\p{N}/u.test(word) ? word : [...word][0]).join('');
}
/** Each search term must occur in the item's text or, from two characters on, start the initials of one of its names. */
export function visibleItems(items: LibraryItem[], query: string, filter: Filter, sort: Sort): LibraryItem[] {
  const terms = query.trim().toLocaleLowerCase().split(/\s+/).filter(Boolean);
  const date = (value: string | null | undefined) => {
    const parsed = Date.parse(value ?? '');
    return Number.isFinite(parsed) ? parsed : null;
  };
  // What the order compares, larger first except for 'oldest'; games without it go last.
  const rank = (item: LibraryItem) => sort === 'playtime' ? item.play?.seconds ?? null :
    // Games last run by a version that did not record play yet still have that run's report.
    sort === 'recent' ? (item.play ? item.play.last_played * 1000 : date(item.last_run?.ended_at ?? item.last_run?.started_at)) :
    date(item.imported_at);
  return items.filter(item => {
    const names = [item.display_name, ...Object.values(item.localized_names)];
    const text = [...names, item.package, item.installation_id, versionLabel(item)]
      .join(' ').toLocaleLowerCase();
    return terms.every(term => text.includes(term) || (term.length > 1 && names.some(name => initials(name).startsWith(term)))) &&
      (filter === 'all' || (filter === 'launchable' && item.can_launch) ||
       (filter === 'attention' && (!['ready', 'running'].includes(item.status) || !!item.last_run?.failed)));
  }).sort((left, right) => {
    if (sort !== 'name') {
      const a = rank(left), b = rank(right);
      if (a === null && b !== null) return 1;
      if (a !== null && b === null) return -1;
      if (a !== null && b !== null && a !== b) return sort === 'oldest' ? a - b : b - a;
    }
    return left.display_name.localeCompare(right.display_name, 'zh-CN', { numeric: true }) ||
      left.installation_id.localeCompare(right.installation_id);
  });
}
export function versionLabel(item: LibraryItem): string {
  return item.version_code === null ? t('library.status.metadataUnavailable') :
    item.version_name ? `${item.version_name} (${item.version_code})` : `versionCode ${item.version_code}`;
}
export function validatePackageSelection(files: Pick<File, 'name' | 'size'>[]): string | null {
  if (files.length !== 1) return t('library.pick.oneAtATime');
  if (/\.(zip|rar|gpk)$/i.test(files[0].name)) return t('import.gameArchiveHint');
  if (!/\.(apk|xapk|apkm|apks)$/i.test(files[0].name)) return t('library.pick.unsupportedType');
  if (files[0].size === 0) return t('library.pick.empty');
  return null;
}
// Wraps around so L/R and arrow keys can cycle without dead ends.
export function cycle<T>(values: readonly T[], current: T, delta: number): T {
  const index = values.indexOf(current);
  return values.length ? values[((index < 0 ? 0 : index) + delta + values.length * Math.abs(delta)) % values.length] : current;
}
// Cartridge colour from the icon's subject. Pixels fall into twelve 30° hue bins plus a neutral one, weighted by chroma
// and by closeness to the centre. When one hue covers most of the outer ring it is the background or frame (a yellow
// border, a sky) and is left out, so the character or object in front decides; it only counts again when the rest
// carries too little colour (a single-colour icon). Neutral wins only then too, and becomes a cool graphite so warm
// studio light does not read it as gold.
const NEUTRAL = 12, RING = 2, RING_SHARE = 0.35, SUBJECT_SHARE = 0.12;
export function vividIconColor(pixels: Uint8ClampedArray, width = Math.round(Math.sqrt(pixels.length / 4))): [number, number, number] {
  const bins = Array.from({ length: 13 }, () => [0, 0, 0, 0]), ring = new Array<number>(13).fill(0);
  const height = Math.ceil(pixels.length / 4 / width);
  let ringTotal = 0;
  for (let i = 0; i + 3 < pixels.length; i += 4) {
    const [red, green, blue] = [pixels[i], pixels[i + 1], pixels[i + 2]], alpha = pixels[i + 3] / 255;
    const max = Math.max(red, green, blue), chroma = max - Math.min(red, green, blue);
    const hue = !chroma ? 0 : max === red ? ((green - blue) / chroma + 6) % 6 : max === green ? (blue - red) / chroma + 2 : (red - green) / chroma + 4;
    const index = chroma < 24 ? NEUTRAL : Math.floor(hue * 2) % 12;
    const x = (i / 4) % width, y = Math.floor(i / 4 / width);
    if (Math.min(x, y, width - 1 - x, height - 1 - y) < RING) { ring[index] += alpha; ringTotal += alpha; }
    const dx = (x + 0.5) / width - 0.5, dy = (y + 0.5) / height - 0.5;
    const weight = alpha * Math.exp(-(dx * dx + dy * dy) / 0.18) * (0.04 + chroma / 255);
    const bin = bins[index];
    bin[0] += red * weight; bin[1] += green * weight; bin[2] += blue * weight; bin[3] += weight;
  }
  const top = ring.indexOf(Math.max(...ring));
  const background = ringTotal && ring[top] / ringTotal > RING_SHARE ? top : -1;
  const colour = (keep: (index: number) => boolean) => bins.slice(0, NEUTRAL).reduce((sum, bin, index) => sum + (keep(index) ? bin[3] : 0), 0);
  const total = colour(() => true);
  const subject = background >= 0 && total > 0 && colour(index => index !== background) >= SUBJECT_SHARE * total;
  const candidates = bins.map((_, index) => index).filter(index => subject ? index !== background && index !== NEUTRAL : true);
  const best = candidates.reduce((left, right) => bins[right][3] > bins[left][3] ? right : left);
  const [red, green, blue, weight] = bins[best];
  if (!weight) return [124, 156, 255];
  const rgb = [red, green, blue].map(value => Math.round(value / weight)) as [number, number, number];
  if (best !== NEUTRAL) return rgb;
  const grey = Math.round((rgb[0] + rgb[1] + rgb[2]) / 3);
  return [Math.max(0, grey - 6), grey, Math.min(255, grey + 14)];
}
// Cartridge shell tints from the icon colour: very dark or very pale icons are pulled toward a printable plastic tone.
export function shellPalette([red, green, blue]: [number, number, number]): { shell: string; light: string; dark: string } {
  const mix = (value: number, target: number, amount: number) => Math.round(value + (target - value) * amount);
  const luma = 0.299 * red + 0.587 * green + 0.114 * blue;
  const lift = luma < 80 ? (80 - luma) / 80 * 0.45 : luma > 210 ? -(luma - 210) / 45 * 0.25 : 0;
  const base = [red, green, blue].map(value => lift >= 0 ? mix(value, 150, lift) : mix(value, 40, -lift));
  const rgb = (values: number[]) => `rgb(${values.join(', ')})`;
  return { shell: rgb(base), light: rgb(base.map(value => mix(value, 255, 0.32))), dark: rgb(base.map(value => mix(value, 0, 0.42))) };
}

/** Runtime evidence plus current effective settings; never infer licensing from an exit code or log. */
export function shouldSuggestPlayLicenseCompat(run: LastRun | null, saved: Pick<GameSettings, 'values' | 'inherited'>): boolean {
  const effective = { ...saved.inherited, ...saved.values };
  return run?.suggestions?.includes('play_license_compat') === true && effective.google_play === true &&
    effective.google_play_license === 'licensed' && effective.google_play_license_compat === false;
}
/** game_settings.set replaces all overrides, so retain unrelated values and the optimistic revision. */
export function playLicenseCompatUpdate(saved: Pick<GameSettings, 'installation_id' | 'revision' | 'values'>) {
  return { installation_id: saved.installation_id, revision: saved.revision,
    values: { ...saved.values, google_play_license_compat: true } };
}
