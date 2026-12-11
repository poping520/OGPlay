import { useEffect, useRef } from 'preact/hooks';
import { t } from '../shared/i18n';
import { SETTING_ICONS } from '../settings/setting-icons';

/** Offered only after the host recorded a rejected local license response. The setting it turns on is drawn
 *  as its settings-page row with a plain off → on state, not a control; only the primary button applies it. */
export function LicenseHintDialog({ name, busy, onClose, onApply }: {
  name: string; busy: boolean; onClose: () => void; onApply: () => Promise<void>;
}) {
  const dialog = useRef<HTMLDialogElement>(null);
  useEffect(() => { const element = dialog.current!; element.showModal(); return () => element.close(); }, []);
  const title = t('licenseHint.title');
  return <dialog ref={dialog} class="import-wizard data-hint license-hint" aria-label={title}
    onCancel={event => { event.preventDefault(); if (!busy) onClose(); }}>
    <header class="iw-head"><h2>{title}</h2></header>
    <p class="dh-lead">{t('licenseHint.body', { name })}</p>
    <div class="lh-setting">
      <span class="lh-ic"><svg viewBox="0 0 24 24" aria-hidden="true" dangerouslySetInnerHTML={{ __html: SETTING_ICONS.google_play_license_compat }} /></span>
      <span class="lh-label"><b>{t('setting.google_play_license_compat.label')}</b>
        <small>{t('settings.group.google')} · {t('licenseHint.onlyThisGame')}</small></span>
      <span class="lh-state"><span>{t('setting.choice.off')}</span><span aria-hidden="true">→</span><b>{t('setting.choice.on')}</b></span>
    </div>
    <div class="modal-actions">
      <button disabled={busy} onClick={onClose}>{t('licenseHint.later')}</button>
      <span class="iw-spacer" />
      <button class="primary" disabled={busy} onClick={() => void onApply()}>{t('licenseHint.enableAndRelaunch')}</button>
    </div>
  </dialog>;
}
