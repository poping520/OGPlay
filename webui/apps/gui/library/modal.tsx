import type { ComponentChildren } from 'preact';
import { useEffect, useRef } from 'preact/hooks';
import { t } from '../shared/i18n';

// Notice dialog for the library: errors and the running-games list, dismissed with Esc or its close button. `action` is
// what else the notice offers.
export function Modal({ title, onDismiss, action, children }: { title: string; onDismiss: () => void; action?: ComponentChildren; children: ComponentChildren }) {
  const dialog = useRef<HTMLDialogElement>(null);
  useEffect(() => { const element = dialog.current!; element.showModal(); return () => element.close(); }, []);
  return <dialog ref={dialog} aria-label={title} onCancel={event => { event.preventDefault(); onDismiss(); }}>
    <h2>{title}</h2>{children}<div class="modal-actions">{action}<button autoFocus onClick={onDismiss}>{t('common.close')}</button></div>
  </dialog>;
}
