import { splitSources, type FullscreenShortcut } from './keys';
import type { Language } from '../../packages/ui-kit/i18n';

// Wire shapes of control.get / control.apply (session::WriteControlLayerJson).
export type Anchor = 'top_left' | 'top' | 'top_right' | 'left' | 'center' | 'right' | 'bottom_left' | 'bottom' | 'bottom_right';
export interface Zone { name: string; anchor: Anchor; x: number; y: number; r?: number; w?: number; h?: number }
export interface Binding {
  source: string; action: 'button' | 'stick' | 'key' | 'mode' | 'look' | 'lock' | 'swipe' | 'none'; mode?: string; zone?: string;
  press?: 'tap' | 'hold' | 'repeat'; repeat_frames?: number;
  radius?: number; settle_frames?: number; ramp_frames?: number;
  sensitivity?: number; sensitivity_y?: number; invert_y?: boolean; max_offset_x?: number; max_offset_y?: number;
  regrip?: 'single' | 'handoff'; release_pointer?: boolean;
  // swipe: with reverse_source the swipe is two-way; '' is a second key still to be chosen.
  dx?: number; dy?: number; duration_ms?: number; reverse_source?: string;
  key?: string | number; target?: string; switch?: 'toggle' | 'hold';
}
export interface Layer { zone: Zone[]; binding: Binding[] }
export interface Surface { width: number; height: number }
export interface Session {
  language: Language;
  fullscreen_shortcut: FullscreenShortcut;
  surface: Surface; frozen: boolean; mode: string; config_path: string | null; persistent: boolean;
  user: Layer; effective: Layer;
}

// Guest-pixel box: center and half extents.
export interface Box { cx: number; cy: number; hw: number; hh: number; circle: boolean }

const fractions: Record<Anchor, [number, number]> = {
  top_left: [0, 0], top: [0.5, 0], top_right: [1, 0], left: [0, 0.5], center: [0.5, 0.5],
  right: [1, 0.5], bottom_left: [0, 1], bottom: [0.5, 1], bottom_right: [1, 1],
};
const anchors: Anchor[][] = [['top_left', 'top', 'top_right'], ['left', 'center', 'right'], ['bottom_left', 'bottom', 'bottom_right']];

// Same rule as input::ControlMapper::SetSurface: the zone's own anchor point sits at the surface
// anchor point plus (x, y).
export function resolveZone(zone: Zone, surface: Surface): Box {
  const circle = (zone.r ?? 0) > 0;
  const width = circle ? zone.r! * 2 : zone.w ?? 0, height = circle ? zone.r! * 2 : zone.h ?? 0;
  const [fx, fy] = fractions[zone.anchor];
  const left = fx * surface.width + zone.x - fx * width, top = fy * surface.height + zone.y - fy * height;
  return { cx: left + width / 2, cy: top + height / 2, hw: width / 2, hh: height / 2, circle };
}

// The nearest edges decide the anchor so the zone keeps its place when the surface size changes.
export function chooseAnchor(box: Box, surface: Surface): Anchor {
  // Share of the free space before the box: the closer edge wins unless the gaps are similar.
  const side = (center: number, half: number, extent: number) => {
    const before = center - half, free = extent - half * 2;
    if (free <= 0) return 1;
    return before / free < 1 / 3 ? 0 : before / free > 2 / 3 ? 2 : 1;
  };
  return anchors[side(box.cy, box.hh, surface.height)][side(box.cx, box.hw, surface.width)];
}

export function placeZone(name: string, box: Box, surface: Surface): Zone {
  const fitted = clampBox(box, surface);
  const anchor = chooseAnchor(fitted, surface);
  const [fx, fy] = fractions[anchor];
  const width = fitted.hw * 2, height = fitted.hh * 2;
  const x = fitted.cx - fitted.hw + fx * width - fx * surface.width;
  const y = fitted.cy - fitted.hh + fy * height - fy * surface.height;
  const zone: Zone = { name, anchor, x, y };
  if (fitted.circle) zone.r = fitted.hw; else { zone.w = width; zone.h = height; }
  return zone;
}

const kMinimumHalf = 6;
// Whole guest pixels keep the saved numbers exact; the box always stays on the surface.
export function clampBox(box: Box, surface: Surface): Box {
  const limit = (value: number, extent: number) => Math.max(kMinimumHalf, Math.min(Math.round(value), Math.floor(extent / 2)));
  let hw = limit(box.hw, surface.width), hh = limit(box.hh, surface.height);
  if (box.circle) hw = hh = Math.min(hw, hh);
  const cx = Math.min(Math.max(Math.round(box.cx), hw), surface.width - hw);
  const cy = Math.min(Math.max(Math.round(box.cy), hh), surface.height - hh);
  return { cx, cy, hw, hh, circle: box.circle };
}

export function toGuest(clientX: number, clientY: number, rect: { left: number; top: number; width: number; height: number }, surface: Surface) {
  return { x: (clientX - rect.left) / rect.width * surface.width, y: (clientY - rect.top) / rect.height * surface.height };
}

// Every key of a binding; a swipe or its second direction may still lack one.
function bindingSources(binding: Binding): string[] {
  return [...splitSources(binding.source), binding.reverse_source ?? ''].filter(Boolean);
}

// Same rule as session::BuildControlConfig: two bindings collide when they share a source in the
// same mode or either lives in every mode "*".
function collide(left: Binding, right: Binding): boolean {
  const lm = left.mode ?? 'default', rm = right.mode ?? 'default';
  if (lm !== rm && lm !== '*' && rm !== '*') return false;
  const sources = bindingSources(left);
  return bindingSources(right).some(source => sources.includes(source));
}
// Indexes of bindings that collide with another binding.
export function conflicts(bindings: Binding[]): Set<number> {
  const result = new Set<number>();
  bindings.forEach((left, i) => bindings.forEach((right, j) => {
    if (i < j && left.action !== 'none' && right.action !== 'none' && collide(left, right)) { result.add(i); result.add(j); }
  }));
  return result;
}

// The editor works on the whole effective layout; Draft is what the user sees.
export interface Draft { zones: Zone[]; bindings: Binding[] }

export function loadDraft(session: Session): Draft {
  return { zones: structuredClone(session.effective.zone),
           bindings: structuredClone(session.effective.binding.filter(binding => binding.action !== 'none')) };
}

// Track loaded bindings so deleting a built-in binding writes an explicit unbind.
export function baseBindings(session: Session): Binding[] {
  return [...session.effective.binding, ...session.user.binding];
}

// The saved layer re-lists the full draft after unbinding every lower-layer source the draft no
// longer covers, so removed built-in keys stay removed.
export function buildLayer(draft: Draft, base: Binding[]): Layer {
  const unbinds: Binding[] = [];
  const seen = new Set<string>();
  for (const binding of base) {
    for (const source of bindingSources(binding)) {
      const single: Binding = { source, action: 'none', ...(binding.mode && binding.mode !== 'default' ? { mode: binding.mode } : {}) };
      const key = `${single.mode ?? 'default'}|${source}`;
      if (seen.has(key) || draft.bindings.some(item => collide(item, single))) continue;
      seen.add(key); unbinds.push(single);
    }
  }
  const keyless = new Set(keylessSwipes(draft).map(({ zone }) => zone.name));
  return { zone: draft.zones.filter(zone => !keyless.has(zone.name)),
           binding: [...unbinds, ...draft.bindings.filter(binding => !keyless.has(binding.zone ?? '')).map(({ reverse_source, ...binding }) =>
             reverse_source ? { ...binding, reverse_source } : binding)] };
}

export function uniqueName(prefix: string, zones: Zone[]): string {
  for (let i = 1; ; ++i) if (!zones.some(zone => zone.name === `${prefix}_${i}`)) return `${prefix}_${i}`;
}

export type ControlKind = 'button' | 'stick' | 'look';

export function defaultBox(kind: ControlKind, surface: Surface, index = 0): Box {
  const unit = Math.min(surface.width, surface.height);
  // The crosshair is a point: a small circle right of center, clear of the left movement area.
  if (kind === 'look') {
    const r = Math.max(kMinimumHalf, Math.round(unit * 0.03));
    return clampBox({ cx: surface.width * 0.62, cy: surface.height * 0.45, hw: r, hh: r, circle: true }, surface);
  }
  // A roomy stick: its travel (0.6 of the radius) reaches far enough to push most games' sticks fully.
  if (kind === 'stick') return clampBox({ cx: unit * 0.32, cy: surface.height - unit * 0.32, hw: unit * 0.22, hh: unit * 0.22, circle: true }, surface);
  const r = unit * 0.08, step = r * 2.6;
  return clampBox({ cx: surface.width - r * 1.6 - (index % 4) * step, cy: surface.height - r * 1.6 - Math.floor(index / 4) * step, hw: r, hh: r, circle: true }, surface);
}

export function addControl(draft: Draft, kind: ControlKind, surface: Surface): { draft: Draft; zone: string } {
  const name = uniqueName(kind === 'look' ? 'aim' : kind, draft.zones);
  const index = draft.zones.length;
  const zone = placeZone(name, kind === 'button' ? { ...defaultBox('button', surface, 0), cx: surface.width / 2, cy: surface.height / 2 - index * 4 } : defaultBox(kind, surface), surface);
  return { draft: { ...draft, zones: [...draft.zones, zone] }, zone: name };
}

// Direction presets in the order a new stick tries them; WASD is what keyboard players expect first.
export const stickPresets = ['keys:w,a,s,d', 'keys:up,left,down,right'];
// The first preset whose keys no binding uses yet, so a new stick steers at once instead of asking for four keys.
export function freeStickPreset(draft: Draft): string | undefined {
  return stickPresets.find(source => !draft.bindings.some(binding => binding.action !== 'none' && collide(binding, { source, action: 'stick' })));
}
export function newStick(zone: string, source: string): Binding {
  return { source, action: 'stick', zone, radius: 0.6, settle_frames: 2, ramp_frames: 4 };
}

// The crosshair: mouse motion drags a finger pressed at this zone's center, at most one per mode.
// Defaults match input::Binding; max offsets of 0 let the finger travel the whole surface.
export const lookSource = 'mouse:motion';
export function newLook(zone: string): Binding {
  return { source: lookSource, action: 'look', zone, sensitivity: 1, sensitivity_y: 1, invert_y: false, settle_frames: 0, max_offset_x: 0, max_offset_y: 0, regrip: 'single' };
}
export function hasLook(draft: Draft): boolean {
  return draft.bindings.some(binding => binding.action === 'look' && (binding.mode ?? 'default') === 'default');
}

// The key that locks and frees the mouse for the crosshair, in every mode: ` like common
// emulators, else the first free fallback.
export const lockCandidates = ['key:grave', 'key:f3', 'key:f4'];
export function lockBinding(draft: Draft): Binding | undefined {
  return draft.bindings.find(binding => binding.action === 'lock');
}
export function setLock(draft: Draft, source: string): Draft {
  return { ...draft, bindings: [...draft.bindings.filter(binding => binding.action !== 'lock'), { source, action: 'lock', mode: '*' }] };
}
// Adds a lock key with a new crosshair unless one exists: the first candidate no binding uses.
export function withLock(draft: Draft): Draft {
  if (lockBinding(draft)) return draft;
  const free = lockCandidates.find(source =>
    !draft.bindings.some(binding => binding.action !== 'none' && collide(binding, { source, action: 'lock', mode: '*' })));
  return free ? setLock(draft, free) : draft;
}

// The Back key binding (Escape by default) and whether it also frees the mouse.
export function backBinding(draft: Draft): Binding | undefined {
  return draft.bindings.find(binding => binding.action === 'key' && binding.source === 'key:escape');
}

// Where the crosshair finger may travel, as input::ControlMapper computes it: the surface less a
// margin of 3 % of its shorter side, cut to the max offsets around the center.
export function lookRange(box: Box, binding: Binding, surface: Surface) {
  const margin = Math.min(surface.width, surface.height) * 0.03;
  const axis = (center: number, extent: number, offset: number) => {
    let low = margin, high = extent - margin;
    if (offset > 0) { low = Math.max(low, center - offset); high = Math.min(high, center + offset); }
    return [Math.min(low, center), Math.max(high, center)];
  };
  const [x0, x1] = axis(box.cx, surface.width, binding.max_offset_x ?? 0);
  const [y0, y1] = axis(box.cy, surface.height, binding.max_offset_y ?? 0);
  return { x: x0, y: y0, width: x1 - x0, height: y1 - y0 };
}

// Mobile shooters put the movement stick on the left; a crosshair near the middle or left of the
// screen risks every regrip press landing in it.
export function crosshairTooLeft(box: Box, surface: Surface): boolean {
  return box.cx < surface.width * 0.55;
}

// A swipe is a control of its own: its zone is a small circle around the point where the finger
// presses, and the binding's (dx, dy) guest pixels lead to where it lifts.
export interface Point { x: number; y: number }
export interface Vector { dx: number; dy: number }
export const minSwipe = 10, defaultSwipeMs = 200;
const cents = (value: number) => Math.round(value * 100) / 100 || 0;
const round = ({ x, y }: Point): Point => ({ x: Math.round(x), y: Math.round(y) });
export function swipeVector(binding: Binding): Vector { return { dx: binding.dx ?? 0, dy: binding.dy ?? 0 }; }
export function swipeLength({ dx, dy }: Vector): number { return Math.hypot(dx, dy); }
// Whole degrees, 0 right and 90 up.
export function swipeAngle({ dx, dy }: Vector): number { return (Math.round(Math.atan2(-dy, dx) * 180 / Math.PI) + 360) % 360; }
// Two decimals, as input.toml stores them, so a typed angle reads back unchanged.
export function swipeTo(angle: number, length: number): Vector {
  const radians = angle * Math.PI / 180;
  return { dx: cents(Math.cos(radians) * length), dy: cents(-Math.sin(radians) * length) };
}
// A new length in the exact old direction.
export function resizeSwipe({ dx, dy }: Vector, length: number): Vector {
  const scale = length / (Math.hypot(dx, dy) || 1);
  return { dx: cents(dx * scale), dy: cents(dy * scale) };
}
const swipeRadius = (surface: Surface) => Math.max(kMinimumHalf, Math.round(Math.min(surface.width, surface.height) * 0.025));
// The part of the travel that stays on the surface, keeping its direction (ControlMapper does the same).
export function fitSwipe(start: Point, { dx, dy }: Vector, surface: Surface): Vector {
  const share = (from: number, offset: number, extent: number) =>
    offset === 0 ? 1 : Math.min(1, ((offset > 0 ? extent - 1 : 0) - from) / offset);
  const fit = Math.max(0, Math.min(share(start.x, dx, surface.width), share(start.y, dy, surface.height)));
  return fit === 1 ? { dx, dy } : { dx: cents(dx * fit), dy: cents(dy * fit) };
}
// The start circle fits the surface whole; the end may touch the edge.
function startZone(name: string, start: Point, surface: Surface): { zone: Zone; start: Point } {
  const r = swipeRadius(surface);
  const zone = placeZone(name, { cx: start.x, cy: start.y, hw: r, hh: r, circle: true }, surface);
  const box = resolveZone(zone, surface);
  return { zone, start: { x: box.cx, y: box.cy } };
}
export interface Swipe { zone: Zone; binding: Binding }
export function placeSwipe(swipe: Swipe, from: Point, to: Point, surface: Surface): Swipe {
  const { zone, start } = startZone(swipe.zone.name, from, surface);
  const vector = fitSwipe(start, { dx: cents(to.x - start.x), dy: cents(to.y - start.y) }, surface);
  return swipeLength(vector) < 1 ? swipe : { zone, binding: { ...swipe.binding, ...vector } };
}
export function swipePoints({ zone, binding }: Swipe, surface: Surface): { start: Point; end: Point } {
  const box = resolveZone(zone, surface), start = { x: box.cx, y: box.cy };
  const { dx, dy } = fitSwipe(start, swipeVector(binding), surface);
  return { start, end: { x: start.x + dx, y: start.y + dy } };
}
// Near a multiple of 45 degrees around the fixed point the dragged one snaps to it.
function snap(fixed: Point, moved: Point): Point {
  const dx = moved.x - fixed.x, dy = moved.y - fixed.y;
  const degrees = dx === 0 && dy === 0 ? 0 : Math.atan2(-dy, dx) * 180 / Math.PI, nearest = Math.round(degrees / 45) * 45;
  const vector = swipeTo(Math.abs(degrees - nearest) <= 6 ? nearest : degrees, Math.max(minSwipe, Math.hypot(dx, dy)));
  return round({ x: fixed.x + vector.dx, y: fixed.y + vector.dy });
}
// Drags one end, or the whole arrow by (dx, dy) from where it was; length and direction then stay.
export function dragSwipe(swipe: Swipe, part: 'start' | 'end' | 'all', origin: { start: Point; end: Point }, to: Point, surface: Surface): Swipe {
  const { start, end } = origin;
  if (part === 'start') return placeSwipe(swipe, snap(end, to), end, surface);
  if (part === 'end') return placeSwipe(swipe, start, snap(start, to), surface);
  const r = swipeRadius(surface);
  const shift = (offset: number, a: number, b: number, extent: number) =>
    Math.round(Math.min(Math.max(offset, r - a, -b), extent - r - a, extent - 1 - b));
  const dx = shift(to.x, start.x, end.x, surface.width), dy = shift(to.y, start.y, end.y, surface.height);
  return { zone: startZone(swipe.zone.name, { x: start.x + dx, y: start.y + dy }, surface).zone, binding: swipe.binding };
}
// Swipes still waiting for a key. input.toml cannot hold them, so saving leaves them out and the
// editor keeps them until it closes.
export function keylessSwipes(draft: Draft): Swipe[] {
  return draft.bindings.filter(binding => binding.action === 'swipe' && !binding.source)
    .flatMap(binding => draft.zones.filter(zone => zone.name === binding.zone).map(zone => ({ zone, binding })));
}
// A new arrow points left across the middle of the picture, without a key yet.
export function newSwipe(draft: Draft, surface: Surface): Swipe {
  const name = uniqueName('swipe', draft.zones), half = Math.round(Math.min(surface.width, surface.height) * 0.085);
  const x = Math.round(surface.width / 2), y = Math.round(surface.height / 2) - draft.zones.length * 4;
  return placeSwipe({ zone: { name, anchor: 'center', x: 0, y: 0 }, binding: { source: '', action: 'swipe', zone: name, duration_ms: defaultSwipeMs } },
                    { x: x + half, y }, { x: x - half, y }, surface);
}
// Gives one direction of a swipe its key; undefined when the other direction already has it.
export function setSwipeKey(binding: Binding, back: boolean, source: string): Binding | undefined {
  if (source === (back ? binding.source : binding.reverse_source)) return undefined;
  return back ? { ...binding, reverse_source: source } : { ...binding, source };
}
// Two-way starts without a second key; back to one-way keeps the first key and its direction.
export function setSwipeTwoWay({ reverse_source, ...binding }: Binding, twoWay: boolean): Binding {
  return twoWay ? { ...binding, reverse_source: reverse_source ?? '' } : binding;
}
export function setSwipe(draft: Draft, swipe: Swipe): Draft {
  const known = draft.zones.some(zone => zone.name === swipe.zone.name);
  const zones = known ? draft.zones.map(zone => zone.name === swipe.zone.name ? swipe.zone : zone) : [...draft.zones, swipe.zone];
  return setZoneBinding({ ...draft, zones }, swipe.zone.name, swipe.binding);
}

export function removeControl(draft: Draft, name: string): Draft {
  const next = { ...draft, zones: draft.zones.filter(zone => zone.name !== name), bindings: draft.bindings.filter(binding => binding.zone !== name) };
  // The lock key only serves a crosshair.
  return next.bindings.some(binding => binding.action === 'look') ? next : { ...next, bindings: next.bindings.filter(binding => binding.action !== 'lock') };
}

// Replaces the zone's default-mode binding of the given action, or adds one.
export function setZoneBinding(draft: Draft, zone: string, binding: Binding): Draft {
  const index = draft.bindings.findIndex(item => item.zone === zone && (item.mode ?? 'default') === (binding.mode ?? 'default'));
  const bindings = [...draft.bindings];
  if (index >= 0) bindings[index] = binding; else bindings.push(binding);
  return { ...draft, bindings };
}
