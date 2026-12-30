import { t, uiText, type UiText } from './i18n';
// Host facts only: the Profile value is the id or the catalog error, the data pack value the
// host path; the launcher writes the words.
export interface Condition { status: string; value: string; owned: boolean }
/** GUI-23 `last-run.json` as the host reads it: outcome is the run end, `running`, or `interrupted` (the process died
 *  mid-run); failed marks a run worth investigating. */
export interface LastRun {
  outcome: string; failed: boolean; started_at: string; ended_at: string | null;
  exit_code: number | null; presented: number; error: string | null; exit_error: string | null; suggestions: string[];
}
/** Totals of the game's recorded runs, the one in progress included; times are Unix seconds. */
export interface PlayTotals { runs: number; seconds: number; first_played: number; last_played: number }
/** `library.play_history`: the runs of one game or the whole library. `days` holds [day, seconds, runs], oldest first,
 *  where day counts from 1970-01-01 in the calendar the player had; `sessions` the newest runs, newest first. */
export interface PlayHistory { longest: number; days: [number, number, number][]; sessions: PlaySession[] }
/** Times are Unix seconds, `timezone` minutes east of UTC. */
export interface PlaySession { installation_id: string; start: number; end: number; timezone: number; seconds: number; exit: string }
export interface LibraryItem {
  installation_id: string; display_name: string; package: string;
  localized_names: Record<string, string>;
  status: string; damage_reason: string | null; running: boolean; can_launch: boolean; icon: string;
  /** One of OGPlay's bundled demo games (hidden by the show_demo_games setting, removal turns it off). */
  builtin_demo: boolean;
  profile: Condition | null; external: Condition;
  version_name: string | null; version_code: number | null; imported_at: string | null;
  /** library/<id>, its storage/ (saves and copied data) and its run/ (last-run log and report). */
  game_directory: string; data_directory: string; log_directory: string;
  last_run: LastRun | null;
  /** Null before the first recorded run. */
  play: PlayTotals | null;
  /** The data from before the last game data import is still kept. */
  game_data_undo: boolean;
}
export interface Library { items: LibraryItem[]; library_root: string }
/** `library.storage`: bytes on disk (null when not there yet) and where the data pack mounts in the guest. */
export interface LibraryStorage { apk_bytes: number | null; external_bytes: number | null; data_bytes: number | null; external_guest_dir: string | null }
/** `library.apk_info`: the installed APK's SDK range, lib/ ABIs and the device presets that suit it (recommended first, empty for most
 *  games), read when the install info dialog or the game's settings open. */
export interface LibraryApkInfo { min_sdk: number | null; target_sdk: number | null; abis: string[]; device_presets: string[] }
/** `library.diagnostic_report`: the Markdown a user pastes into a GitHub issue, with its title. */
export interface DiagnosticReport { title: string; markdown: string }
declare global {
  interface Window { rpc?: (request: string) => Promise<unknown>; __ogplaySmoke?: number }
}
let sequence = 0;
export function decodeResponse<T>(response: unknown, id: number): T {
  if (!response || typeof response !== 'object') throw new Error(t('rpc.invalidResponse'));
  const value = response as Record<string, unknown>;
  if (value.jsonrpc !== '2.0' || value.id !== id) throw new Error(t('rpc.idMismatch'));
  if (value.error) {
    // The host names the message (message_id, params) and the next step; message alone is diagnostic text.
    const error = value.error as { message?: string; message_id?: string; next_step_id?: string; params?: Record<string, string> };
    const text: UiText = { text: error.message ?? t('rpc.requestFailed'), id: error.message_id, params: error.params };
    throw new Error(`${uiText(text)}\n${t(error.next_step_id ?? 'rpc.checkGuiLog')}`);
  }
  if (!('result' in value)) throw new Error(t('rpc.missingResult'));
  return value.result as T;
}
export async function rpc<T>(method: string, params: Record<string, unknown> = {}): Promise<T> {
  if (!window.rpc) throw new Error(t('rpc.openFromLauncher'));
  const id = ++sequence;
  let response: unknown;
  try { response = await window.rpc(JSON.stringify({ jsonrpc: '2.0', id, method, params })); }
  catch (reason) {
    if (reason && typeof reason === 'object' && 'message' in reason) {
      const error = reason as { message: string; message_id?: string; next_step_id?: string };
      throw new Error(`${uiText({ text: error.message, id: error.message_id })}\n${t(error.next_step_id ?? 'rpc.checkGuiLog')}`);
    }
    throw reason;
  }
  return decodeResponse<T>(response, id);
}
