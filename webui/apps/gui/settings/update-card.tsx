import { hostPlatform } from '../shared/features';
import { t } from '../shared/i18n';
import { checkUpdate, openRelease, useUpdate, type UpdateStatus } from '../shared/update';
import { Note, Paths } from './settings-ui';

// About page: OGPlay's release check. With an update the button opens the latest release on GitHub (the host holds
// the URL); otherwise it asks the host for a check, which runs at once (the daily limit only holds off the automatic
// check).
const checkedTime = (time: number) =>
  new Date(time).toLocaleString(undefined, { year: 'numeric', month: '2-digit', day: '2-digit', hour: '2-digit', minute: '2-digit' });

export function updateSummary(status: UpdateStatus | null): string {
  if (!status) return t('common.reading');
  if (status.checking) return t('settings.update.checking');
  if (status.available) return t('settings.update.available', { version: status.latest ?? '' });
  if (status.failed) return t('settings.update.failed');
  if (status.checked_at === null) return t('settings.update.notChecked');
  return t('settings.update.upToDate');
}

export function UpdateCard({ onError }: { onError: (message: string) => void }) {
  const status = useUpdate();
  const fail = (reason: unknown) => onError(reason instanceof Error ? reason.message : String(reason));
  const act = () => {
    if (status?.available) { void openRelease().catch(fail); return; }
    void checkUpdate().catch(fail);
  };
  const rows: [string, string][] = [[t('settings.update.current'), status?.current ?? t('common.unknown')]];
  if (status?.latest) rows.push([t('settings.update.latest'), status.latest]);
  if (status?.checked_at) rows.push([t('settings.update.checkedAt'), checkedTime(status.checked_at)]);
  return <Note icon="update" title={t('settings.update.title')}>
    <p class={status?.available ? 'update-new' : ''}>{updateSummary(status)}</p>
    {status?.available && hostPlatform() === 'Linux' && <p>{t('settings.update.linuxDeb')}</p>}
    <Paths rows={rows} />
    <div class="acts">
      <button class={`mini${status?.available ? ' accent' : ''}`} disabled={!status || status.checking} onClick={act}>
        {status?.available ? t('settings.update.open') : status?.checking ? t('settings.update.checking') : t('settings.update.check')}
      </button>
    </div>
  </Note>;
}
