import { useLayoutEffect, useRef, useState } from 'preact/hooks';
import { hostPlatform } from '../shared/features';
import { motionOff } from '../shared/motion';

// Back by dragging from the left edge, as iOS apps do (Android's system gesture arrives as its back key instead). The
// top page follows the finger and uncovers the one below, which is only rendered meanwhile (`peek`).
const EDGE = 24, SLOP = 6, FLING = .3, SLIDE_MS = 240, REFUSED_MS = 400, PARALLAX = .3;

/** Whether letting go here goes back: a flick decides by its direction, a slow drag by the distance covered. */
export const goesBack = (offset: number, width: number, speed: number) => Math.abs(speed) > FLING ? speed > 0 : offset > width * .4;

// Set by the innermost page that answers a touch: a settings group goes back to the group list, not out of settings.
let claimed: TouchEvent | null = null;

export interface EdgeBack {
  depth: number;                                 // 0: nothing to go back to; any change means the page has changed
  ready?: boolean;                               // false: the back button is disabled too
  area?: () => HTMLElement | null;               // touches are read here, else on the window
  top: () => HTMLElement | null;
  under: () => HTMLElement | null;
  shared: boolean;                               // both pages are see-through on one backdrop: only the uncovered part of the lower one shows
  back: () => void;                              // may be refused or take a moment; the page returns until `depth` changes
}

/** True while the page below must be rendered under the top one. */
export function useEdgeBack(options: EdgeBack): boolean {
  const [peek, setPeek] = useState(false);
  const latest = useRef(options);
  latest.current = options;
  const offset = useRef(0), dragging = useRef(false), settling = useRef(false), timer = useRef(0);
  const moved = useRef(new Set<HTMLElement>());
  const place = (x: number, slide: boolean) => {
    offset.current = x;
    const { top, under, shared } = latest.current, upper = top(), lower = under(), width = window.innerWidth;
    const timing = `${SLIDE_MS}ms cubic-bezier(.2,.8,.2,1)`, transition = slide ? `transform ${timing}, clip-path ${timing}` : 'none';
    if (upper) { moved.current.add(upper); upper.style.transition = transition; upper.style.transform = `translate3d(${x}px,0,0)`; }
    if (lower) {
      const shift = (width - x) * PARALLAX;
      moved.current.add(lower); lower.style.transition = transition; lower.style.transform = `translate3d(${-shift}px,0,0)`;
      if (shared) lower.style.clipPath = `inset(0 ${width - x - shift}px 0 0)`;
    }
  };
  const reset = () => {
    window.clearTimeout(timer.current);
    for (const element of moved.current) element.style.transition = element.style.transform = element.style.clipPath = '';
    moved.current.clear(); dragging.current = settling.current = false; offset.current = 0; setPeek(false);
  };
  const after = (ms: number, action: () => void) => { timer.current = window.setTimeout(action, motionOff() ? 0 : ms); };
  const springBack = () => { dragging.current = false; settling.current = true; place(0, true); after(SLIDE_MS, reset); };
  useLayoutEffect(() => { if (peek) place(offset.current, false); }, [peek]);
  useLayoutEffect(() => reset, [options.depth]);
  // With the page itself, not after it is painted: until a new page listens, the one around it would take the drag.
  useLayoutEffect(() => {
    if (hostPlatform() !== 'iOS' || !options.depth) return;
    const area: HTMLElement | Window = latest.current.area?.() ?? window;
    let start: { x: number; y: number } | null = null, last = { x: 0, time: 0 }, speed = 0;
    const down = (event: TouchEvent) => {
      if (event.touches.length > 1) { if (dragging.current) springBack(); start = null; return; }
      const mine = claimed !== event, touch = event.touches[0];
      claimed = event;
      start = null;
      if (!mine || settling.current || latest.current.ready === false || touch.clientX > EDGE || document.querySelector('dialog[open]')) return;
      start = { x: touch.clientX, y: touch.clientY }; last = { x: touch.clientX, time: event.timeStamp }; speed = 0;
    };
    const move = (event: TouchEvent) => {
      if (!start) return;
      const touch = event.touches[0], dx = touch.clientX - start.x, dy = touch.clientY - start.y;
      if (!dragging.current) {
        if (Math.hypot(dx, dy) < SLOP) return;
        if (dx <= Math.abs(dy) || !event.cancelable) { start = null; return; }     // a scroll, not a drag to the side
        dragging.current = true;
        (document.activeElement as HTMLElement | null)?.blur?.();
        setPeek(true);
      }
      event.preventDefault();
      speed = (touch.clientX - last.x) / Math.max(1, event.timeStamp - last.time);
      last = { x: touch.clientX, time: event.timeStamp };
      place(Math.max(0, dx), false);
    };
    const up = (event: TouchEvent) => {
      start = null;
      if (!dragging.current) return;
      const width = window.innerWidth;
      if (!goesBack(offset.current, width, event.timeStamp - last.time < 100 ? speed : 0)) { springBack(); return; }
      dragging.current = false; settling.current = true;
      place(width, true);
      after(SLIDE_MS, () => { latest.current.back(); timer.current = window.setTimeout(springBack, REFUSED_MS); });
    };
    const cancel = () => { start = null; if (dragging.current) springBack(); };
    area.addEventListener('touchstart', down as EventListener, { passive: true });
    area.addEventListener('touchmove', move as EventListener, { passive: false });
    area.addEventListener('touchend', up as EventListener);
    area.addEventListener('touchcancel', cancel);
    return () => {
      area.removeEventListener('touchstart', down as EventListener);
      area.removeEventListener('touchmove', move as EventListener);
      area.removeEventListener('touchend', up as EventListener);
      area.removeEventListener('touchcancel', cancel);
    };
  }, [options.depth]);
  return peek;
}
