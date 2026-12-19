import { motionOff } from '../shared/motion';

// Touch gestures of the phone layout: long press for a menu, and two that close a dialog. The closing ones ask with
// `cancel`, as the back key does (phone-app.tsx), so a busy dialog may stay open. They read touch events because
// WebKit on iOS makes no click from a tap on the dimmed screen.

const TAP_SLOP = 10, DRAG_SLOP = 6, SLIDE_MS = 180, LONG_PRESS_MS = 500;
const requestClose = (dialog: HTMLDialogElement) => { dialog.dispatchEvent(new Event('cancel', { cancelable: true })); };

/** The open dialog whose dimmed surroundings, not its own box, were hit at this point. */
function dimmedAt(target: EventTarget | null, point: { clientX: number; clientY: number }): HTMLDialogElement | null {
  if (!(target instanceof HTMLDialogElement) || !target.open) return null;
  const box = target.getBoundingClientRect();
  return point.clientX < box.left || point.clientX > box.right || point.clientY < box.top || point.clientY > box.bottom ? target : null;
}

/** For WebKit on iOS, which sends no `contextmenu` for a long press as Android's WebView does: holding still on an
 *  element matching `selector` sends it one, and letting go then does not click it. Returns the clean-up. */
export function contextMenuOnLongPress(selector: string): () => void {
  let start: { x: number; y: number } | null = null, timer = 0, fired = false;
  const stop = () => { window.clearTimeout(timer); start = null; };
  const down = (event: TouchEvent) => {
    stop(); fired = false;
    const held = event.target instanceof Element ? event.target.closest(selector) : null;
    if (!held || event.touches.length > 1) return;
    const { clientX, clientY } = event.touches[0];
    start = { x: clientX, y: clientY };
    timer = window.setTimeout(() => {
      start = null;
      if (!held.isConnected) return;
      fired = true;
      held.dispatchEvent(new MouseEvent('contextmenu', { bubbles: true, cancelable: true, clientX, clientY }));
    }, LONG_PRESS_MS);
  };
  const move = (event: TouchEvent) => {
    const touch = event.touches[0];
    if (start && Math.hypot(touch.clientX - start.x, touch.clientY - start.y) > TAP_SLOP) stop();
  };
  const up = (event: TouchEvent) => { stop(); if (fired && event.cancelable) event.preventDefault(); fired = false; };
  const cancel = () => { stop(); fired = false; };
  window.addEventListener('touchstart', down, { passive: true });
  window.addEventListener('touchmove', move, { passive: true });
  window.addEventListener('touchend', up);
  window.addEventListener('touchcancel', cancel);
  return () => {
    stop();
    window.removeEventListener('touchstart', down);
    window.removeEventListener('touchmove', move);
    window.removeEventListener('touchend', up);
    window.removeEventListener('touchcancel', cancel);
  };
}

/** A tap on the dimmed screen around any dialog or sheet dismisses it. Returns the clean-up. */
export function closeOnDimmedTap(): () => void {
  let start: { dialog: HTMLDialogElement; x: number; y: number } | null = null;
  const down = (event: TouchEvent) => {
    const touch = event.touches[0], dialog = event.touches.length === 1 ? dimmedAt(event.target, touch) : null;
    start = dialog && { dialog, x: touch.clientX, y: touch.clientY };
  };
  const up = (event: TouchEvent) => {
    const from = start, touch = event.changedTouches[0];
    start = null;
    if (!from || event.touches.length || Math.hypot(touch.clientX - from.x, touch.clientY - from.y) > TAP_SLOP) return;
    if (event.cancelable) event.preventDefault();      // no click follows, so nothing under the dialog is pressed
    requestClose(from.dialog);
  };
  const cancel = () => { start = null; };
  const click = (event: MouseEvent) => { const dialog = dimmedAt(event.target, event); if (dialog) requestClose(dialog); };
  window.addEventListener('touchstart', down, { passive: true });
  window.addEventListener('touchend', up);
  window.addEventListener('touchcancel', cancel);
  window.addEventListener('click', click);
  return () => {
    window.removeEventListener('touchstart', down);
    window.removeEventListener('touchend', up);
    window.removeEventListener('touchcancel', cancel);
    window.removeEventListener('click', click);
  };
}

/** A bottom sheet follows a downward drag and closes when let go far enough or fast enough, else springs back. A sheet
 *  scrolled down scrolls first: only a drag that starts at its top moves it. Returns the clean-up. */
export function dragToClose(sheet: HTMLDialogElement): () => void {
  let start: { x: number; y: number } | null = null, last = { y: 0, time: 0 };
  let dragging = false, closing = false, offset = 0, speed = 0, timer = 0;
  const moveTo = (transform: string, transition: string) => { sheet.style.transition = motionOff() ? 'none' : transition; sheet.style.transform = transform; };
  const springBack = () => moveTo('', 'transform .2s ease-out');
  const down = (event: TouchEvent) => {
    const touch = event.touches[0];
    if (event.touches.length > 1) { if (dragging) springBack(); start = null; dragging = false; return; }
    if (closing || dimmedAt(event.target, touch)) return;
    start = { x: touch.clientX, y: touch.clientY }; dragging = false; offset = speed = 0;
    last = { y: touch.clientY, time: event.timeStamp };
  };
  const move = (event: TouchEvent) => {
    if (!start) return;
    const touch = event.touches[0], dx = touch.clientX - start.x, dy = touch.clientY - start.y;
    if (!dragging) {
      if (Math.hypot(dx, dy) < DRAG_SLOP) return;
      if (dy <= Math.abs(dx) || sheet.scrollTop > 0 || !event.cancelable) { start = null; return; }
      dragging = true;
    }
    event.preventDefault();
    offset = Math.max(0, dy);
    speed = (touch.clientY - last.y) / Math.max(1, event.timeStamp - last.time);
    last = { y: touch.clientY, time: event.timeStamp };
    moveTo(`translateY(${offset}px)`, 'none');
  };
  const up = (event: TouchEvent) => {
    if (!dragging) { start = null; return; }
    start = null; dragging = false;
    const flung = speed > .5 && event.timeStamp - last.time < 100 && offset > 24;
    if (!flung && offset < Math.min(120, sheet.offsetHeight / 3)) { springBack(); return; }
    closing = true;
    moveTo('translateY(100%)', `transform ${SLIDE_MS}ms ease-in`);
    timer = window.setTimeout(() => {
      requestClose(sheet);
      // Closed by now, so the next opening starts in place; or refused, and the sheet comes back.
      timer = window.setTimeout(() => { closing = false; springBack(); }, 150);
    }, motionOff() ? 0 : SLIDE_MS);
  };
  const cancel = () => { if (dragging) springBack(); start = null; dragging = false; };
  sheet.addEventListener('touchstart', down, { passive: true });
  sheet.addEventListener('touchmove', move, { passive: false });
  sheet.addEventListener('touchend', up);
  sheet.addEventListener('touchcancel', cancel);
  return () => {
    window.clearTimeout(timer);
    sheet.removeEventListener('touchstart', down);
    sheet.removeEventListener('touchmove', move);
    sheet.removeEventListener('touchend', up);
    sheet.removeEventListener('touchcancel', cancel);
  };
}
