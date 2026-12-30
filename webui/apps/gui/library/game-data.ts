import { t, type UiText } from '../shared/i18n';
import { formatBytes } from '../import/import';

// Game data (/data/data/<package>, whole) going out to a ZIP and coming back in; the host does the work as one job the
// page polls. See src/frontend/library/MODULE.md for what counts as game data and how its root is recognized.
export interface GameDataItem { name: string; directory: boolean; files: number; bytes: number }
/** A directory that stands for the game data. `entries` is capped by the host, `entry_count` is not. */
export interface GameDataCandidate {
  /** The backup inside the chosen folder or archive that holds it; empty when that is the choice itself. */
  archive: string;
  root: string; package: string | null; files: number; bytes: number;
  entries: GameDataItem[]; entry_count: number;
  /** Carries the ANDROID_ID and serial number it was exported with. */
  identity: boolean; version_code: number | null;
}
export interface GameDataJob {
  job: string; installation_id: string;
  state: 'opening' | 'ready' | 'importing' | 'imported' | 'exporting' | 'saving' | 'saved' | 'cancelled' | 'failed';
  failure?: UiText; progress?: { copied_bytes: number; total_bytes: number };
  candidates?: GameDataCandidate[]; skipped?: number;
  undo?: boolean; path?: string; files?: number; bytes?: number;
}
export interface GameDataListing { directory: string; entries: GameDataItem[]; entry_count: number; candidate: GameDataCandidate | null }

export const gameDataWorking = (state: GameDataJob['state']) => state === 'opening' || state === 'importing' || state === 'exporting' || state === 'saving';
export const describeGameData = (value: { files: number; bytes: number }) => t('import.fileCount', { files: value.files, size: formatBytes(value.bytes) });
/** Where a candidate was found, as one line; empty when it is the whole choice. */
export const gameDataPlace = (candidate: GameDataCandidate) => [candidate.archive, candidate.root].filter(Boolean).join(' › ');

/** What to know before replacing: `confirm` ones need the user's explicit yes. */
export interface GameDataWarning { text: string; confirm: boolean }
export function gameDataWarnings(candidate: GameDataCandidate, game: { package: string; version_code: number | null }): GameDataWarning[] {
  const warnings: GameDataWarning[] = [];
  if (candidate.package && candidate.package !== game.package)
    warnings.push({ text: t('gameData.otherPackage', { found: candidate.package, package: game.package }), confirm: true });
  if (candidate.version_code !== null && game.version_code !== null && candidate.version_code !== game.version_code)
    warnings.push({ text: t('gameData.otherVersion', { from: candidate.version_code, to: game.version_code }), confirm: false });
  return warnings;
}
/** Whether the import wizard ticks game data packed with a game: never over data the target already has. */
export const takesGameData = (summary: { saves_kept?: boolean }, replacing: boolean) => !replacing && !summary.saves_kept;
