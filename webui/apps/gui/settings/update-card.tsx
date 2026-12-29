import { hostPlatform } from '../shared/features';
import { language, t } from '../shared/i18n';
import { checkUpdate, openRelease, useUpdate, type UpdateStatus } from '../shared/update';
import { Note } from './settings-ui';

// About page: OGPlay's own card, its version and the release check. With an update the button opens the latest
// release on GitHub (the host holds the URL); otherwise it asks the host for a check, which runs at once (the daily
// limit only holds off the automatic check).
export const checkedTime = (time: number) =>
  new Date(time).toLocaleString(language(), { year: 'numeric', month: '2-digit', day: '2-digit', hour: '2-digit', minute: '2-digit' });

/** The state of the check. A newer version is named here; an older or equal one would only confuse. */
export function updateSummary(status: UpdateStatus | null): string {
  if (!status) return t('common.reading');
  if (status.checking) return t('settings.update.checking');
  if (status.available) return t('settings.update.available', { version: status.latest ?? '' });
  if (status.failed) return t('settings.update.failed');
  if (status.checked_at === null) return t('settings.update.notChecked');
  return t('settings.update.upToDate');
}

export function UpdateCard({ version, onError }: { version: string; onError: (message: string) => void }) {
  const status = useUpdate();
  const fail = (reason: unknown) => onError(reason instanceof Error ? reason.message : String(reason));
  const act = () => {
    if (status?.available) { void openRelease().catch(fail); return; }
    void checkUpdate().catch(fail);
  };
  return <Note icon="update" title="OGPlay">
    <div class="about-ogplay">
      <div>
        <p class="ver">{status?.current ?? version}</p>
        <p class={status?.available ? 'update-new' : ''}>{updateSummary(status)}</p>
        {status?.checked_at && <p class="checked">{t('settings.update.checkedAt')} {checkedTime(status.checked_at)}</p>}
        {status?.available && hostPlatform() === 'Linux' && <p>{t('settings.update.linuxDeb')}</p>}
      </div>
      <button class={`mini${status?.available ? ' accent' : ''}`} data-nav disabled={!status || status.checking} onClick={act}>
        {status?.available ? t('settings.update.open') : status?.checking ? t('settings.update.checking') : t('settings.update.check')}
      </button>
    </div>
  </Note>;
}
