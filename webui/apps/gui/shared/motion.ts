import { recall, remember } from './prefs';

// Interface motion effects: the global ui_motion switch (on by default), and the system's reduce-motion request, which
// turns them off whatever the switch says. While off the root carries data-motion="off": CSS stops every animation and
// transition there (library.css), and code that moves things itself (smooth scrolling, the splash timer, the 3D
// cartridges in cart3d.js, which reads the same attribute) holds still. The last value is remembered, so the splash
// already follows it before the host's settings arrive.
let system: MediaQueryList | null = null;               // made by initMotion: modules load before a page exists in tests
let enabled = recall('ogplay.motion') !== 'false';
const apply = () => { document.documentElement.dataset.motion = enabled && !system?.matches ? 'on' : 'off'; };

export function initMotion() { system = matchMedia('(prefers-reduced-motion: reduce)'); system.addEventListener('change', apply); apply(); }
export function setMotion(on: boolean) { enabled = on; remember('ogplay.motion', on); apply(); }
export const motionOff = () => document.documentElement.dataset.motion === 'off';
export const scrollBehavior = (): ScrollBehavior => motionOff() ? 'auto' : 'smooth';
