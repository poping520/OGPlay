import { useEffect, useState } from 'preact/hooks';
import { rpc } from './rpc';

// OGPlay release check. The host checks GitHub on its own at most once a day, checks by hand at once, and keeps the
// result; the page only reads it (update.status), asks for a check (update.check) and opens the fixed release page
// (update.open_release). Every view reads one shared status, polled while a check runs.
export interface UpdateStatus {
  current: string;
  /** Newest release from the last successful check; null when none was found or none was made. */
  latest: string | null;
  /** Unix ms of the last successful check. */
  checked_at: number | null;
  checking: boolean;
  /** This launcher's latest attempt failed; the stored result stays. */
  failed: boolean;
  available: boolean;
  /** update.check only: false when a check was already running. */
  started?: boolean;
}

const POLL_MS = 1500;
let current: UpdateStatus | null = null;
let timer: ReturnType<typeof setTimeout> | undefined;
const listeners = new Set<(status: UpdateStatus) => void>();

function publish(status: UpdateStatus) {
  current = status;
  for (const listener of listeners) listener(status);
  if (status.checking && timer === undefined)
    timer = setTimeout(() => { timer = undefined; void refreshUpdate().catch(() => undefined); }, POLL_MS);
}

export async function refreshUpdate(): Promise<UpdateStatus> {
  const status = await rpc<UpdateStatus>('update.status');
  publish(status);
  return status;
}

export async function checkUpdate(): Promise<UpdateStatus> {
  const status = await rpc<UpdateStatus>('update.check');
  publish(status);
  return status;
}

export const openRelease = () => rpc('update.open_release');

/** The shared status; null until the host answered. A host without the check simply never shows an update. */
export function useUpdate(): UpdateStatus | null {
  const [status, setStatus] = useState(current);
  useEffect(() => {
    listeners.add(setStatus);
    if (!current) void refreshUpdate().catch(() => undefined);
    return () => { listeners.delete(setStatus); };
  }, []);
  return status;
}
