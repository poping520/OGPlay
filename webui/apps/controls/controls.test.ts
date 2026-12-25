import { setLanguage } from './i18n';
import { beforeEach, describe, expect, it, vi } from 'vitest';
import { captureHint, captureKey, captureMouse, captureWheel, joinStickSources, keyCaption, keyName, replaceStickSource, reservedKeys, sourceLabel, splitSources } from './keys';
import {
  addControl, baseBindings, buildLayer, chooseAnchor, clampBox, conflicts, crosshairTooLeft, dragSwipe, freeStickPreset, hasLook, keylessSwipes, loadDraft, lockBinding, lookRange, newLook,
  newStick, newSwipe, placeSwipe, resizeSwipe, setSwipe, setSwipeKey, setSwipeTwoWay, swipeAngle, swipePoints, swipeTo, placeZone, setLock, withLock,
  removeControl, resolveZone, setZoneBinding, toGuest, type Binding, type Session,
} from './model';
import { createRpc, takeToken, RpcError, Unauthorized } from './rpc';

beforeEach(() => setLanguage('zh-CN'));
const surface = { width: 1024, height: 600 };
const userBindings: Binding[] = [
  { source: 'keys:w,a,s,d', action: 'stick', zone: 'move', radius: 0.7, settle_frames: 2, ramp_frames: 4 },
  { source: 'key:j', action: 'button', zone: 'primary', press: 'hold' },
  { source: 'key:k', action: 'button', zone: 'primary', press: 'tap', mode: 'menu' },
];
const escape: Binding = { source: 'key:escape', action: 'key', mode: '*', key: 'back' };
function session(): Session {
  const zones = [{ name: 'move', anchor: 'bottom_left' as const, x: 30, y: -115, r: 85 },
                 { name: 'primary', anchor: 'bottom_right' as const, x: -40, y: -40, r: 50 }];
  return { language: 'zh-CN', fullscreen_shortcut: 'f11', surface, frozen: true, mode: 'default', config_path: '/tmp/input.toml', persistent: true,
           user: { zone: zones, binding: [] },
           effective: { zone: zones, binding: [escape, ...userBindings] } };
}

describe('key editor geometry', () => {
  it('maps client pixels to guest pixels through the displayed rectangle', () => {
    expect(toGuest(110, 60, { left: 10, top: 10, width: 512, height: 300 }, surface)).toEqual({ x: 200, y: 100 });
  });
  it('resolves zones with the same anchor rule as ControlMapper', () => {
    expect(resolveZone({ name: 'm', anchor: 'bottom_left', x: 30, y: -115, r: 85 }, surface))
      .toEqual({ cx: 115, cy: 400, hw: 85, hh: 85, circle: true });
    expect(resolveZone({ name: 'p', anchor: 'top_right', x: -10, y: 10, w: 60, h: 40 }, surface))
      .toEqual({ cx: 984, cy: 30, hw: 30, hh: 20, circle: false });
    expect(resolveZone({ name: 'c', anchor: 'center', x: 0, y: 0, r: 20 }, surface).cx).toBe(512);
  });
  it('chooses the anchor from the nearest edges and round-trips the box', () => {
    const anchorOf = (cx: number, cy: number) => chooseAnchor({ cx, cy, hw: 10, hh: 10, circle: true }, surface);
    expect(anchorOf(100, 500)).toBe('bottom_left');
    expect(anchorOf(900, 50)).toBe('top_right');
    expect(anchorOf(512, 300)).toBe('center');
    expect(anchorOf(512, 580)).toBe('bottom');
    expect(anchorOf(1000, 300)).toBe('right');
    for (const box of [{ cx: 115, cy: 400, hw: 85, hh: 85, circle: true }, { cx: 600, cy: 300, hw: 41, hh: 17, circle: false },
                       { cx: 950, cy: 520, hw: 60, hh: 60, circle: true }]) {
      const zone = placeZone('z', box, surface);
      expect(resolveZone(zone, surface)).toEqual(box);
    }
    expect(placeZone('z', { cx: 115, cy: 400, hw: 85, hh: 85, circle: true }, surface))
      .toEqual({ name: 'z', anchor: 'bottom_left', x: 30, y: -115, r: 85 });
  });
  it('keeps boxes whole-pixel, at least the minimum size and on the surface', () => {
    expect(clampBox({ cx: -50, cy: 700.4, hw: 30.6, hh: 2, circle: false }, surface)).toEqual({ cx: 31, cy: 594, hw: 31, hh: 6, circle: false });
    expect(clampBox({ cx: 500, cy: 300, hw: 40, hh: 900, circle: true }, surface)).toEqual({ cx: 500, cy: 300, hw: 40, hh: 40, circle: true });
  });
});

describe('key editor key mapping', () => {
  it('maps KeyboardEvent.code to physical key names', () => {
    expect(keyName('KeyW')).toBe('w');
    expect(keyName('Digit0')).toBe('0');
    expect(keyName('F12')).toBe('f12');
    expect(keyName('Space')).toBe('space');
    expect(keyName('Quote')).toBe('apostrophe');
    expect(keyName('ShiftRight')).toBe('right_shift');
    expect(keyName('ArrowUp')).toBe('up');
    expect(keyName('NumpadEnter')).toBeUndefined();
    expect(keyName('F13')).toBeUndefined();
  });
  it('refuses keys reserved for the host', () => {
    const reserved = reservedKeys(session().fullscreen_shortcut);
    const key = (code: string, modifiers: Partial<{ ctrlKey: boolean; metaKey: boolean }> = {}) =>
      captureKey({ code, ctrlKey: false, metaKey: false, ...modifiers }, reserved);
    expect(key('KeyJ')).toEqual({ source: 'key:j' });
    expect(key('ControlLeft', { ctrlKey: true })).toEqual({ source: 'key:left_ctrl' });
    expect(key('F1')).toHaveProperty('error');
    expect(key('F2')).toHaveProperty('error');
    expect(key('F11')).toHaveProperty('error');
    expect(captureHint(reserved)).toContain('F1、F2、F11');
    expect(key('F12')).toEqual({ source: 'key:f12' });
    expect(key('F3')).toEqual({ source: 'key:f3' });
    expect(key('KeyS', { ctrlKey: true })).toHaveProperty('error');
    expect(key('KeyS', { metaKey: true })).toHaveProperty('error');
    expect(key('MetaLeft', { metaKey: true })).toHaveProperty('error');
    expect(key('IntlRo')).toHaveProperty('error');
  });
  it('allows F11 and omits it from the capture hint for a macOS game', () => {
    const reserved = reservedKeys('control_command_f');
    const key = (code: string) => captureKey({ code, ctrlKey: false, metaKey: false }, reserved);
    expect(key('F11')).toEqual({ source: 'key:f11' });
    expect(key('F1')).toHaveProperty('error');
    expect(key('F2')).toHaveProperty('error');
    expect(captureHint(reserved)).toContain('F1、F2');
    expect(captureHint(reserved)).not.toContain('F11');
  });
  it('maps mouse buttons and stick groups', () => {
    expect(captureMouse(2)).toEqual({ source: 'mouse:right' });
    expect(captureMouse(7)).toHaveProperty('error');
    expect(splitSources('keys:up,left,down,right')).toEqual(['key:up', 'key:left', 'key:down', 'key:right']);
    expect(joinStickSources(['key:w', 'key:a', 'key:s', 'key:d'])).toBe('keys:w,a,s,d');
    expect(sourceLabel('key:space')).toBe('Space');
    expect(sourceLabel('key:j')).toBe('J');
    expect(sourceLabel('mouse:right')).toBe('鼠标右键');
    expect(sourceLabel('mouse:motion')).toBe('鼠标移动');
    expect(sourceLabel('key:grave')).toBe('~');
    expect(keyCaption('key:grave')).toBe('波浪键');
    expect(keyCaption('key:j')).toBeUndefined();
    expect(sourceLabel('wheel:down')).toBe('滚轮下');
    expect(captureWheel(-120)).toEqual({ source: 'wheel:up' });
    expect(captureWheel(3)).toEqual({ source: 'wheel:down' });
    expect(captureWheel(0)).toHaveProperty('error');
  });
  it('rebinds one stick direction and keeps the four keys distinct', () => {
    expect(replaceStickSource('keys:w,a,s,d', 0, 'key:i')).toBe('keys:i,a,s,d');
    expect(replaceStickSource('keys:w,a,s,d', 3, 'key:d')).toBe('keys:w,a,s,d');
    expect(replaceStickSource('keys:w,a,s,d', 0, 'key:a')).toBeUndefined();
  });
});

describe('key editor drafts', () => {
  it('flags sources shared in one mode or with the every-mode set', () => {
    const bindings: Binding[] = [
      { source: 'keys:w,a,s,d', action: 'stick', zone: 'move' },
      { source: 'key:a', action: 'button', zone: 'x' },
      { source: 'key:k', action: 'button', zone: 'y', mode: 'menu' },
      { source: 'key:k', action: 'button', zone: 'z' },
      { source: 'key:escape', action: 'key', mode: '*', key: 'back' },
      { source: 'key:escape', action: 'button', zone: 'w', mode: 'menu' },
    ];
    expect([...conflicts(bindings)].sort()).toEqual([0, 1, 4, 5]);
  });
  it('re-lists the draft and unbinds lower-layer keys the draft dropped', () => {
    const current = session();
    let draft = loadDraft(current);
    draft = { ...draft, bindings: draft.bindings.map(binding => binding.source === 'key:j' ? { ...binding, source: 'key:space' } : binding) };
    draft = removeControl(draft, 'move');
    const layer = buildLayer(draft, baseBindings(current));
    expect(layer.zone.map(zone => zone.name)).toEqual(['primary']);
    const unbinds = layer.binding.filter(binding => binding.action === 'none');
    expect(unbinds).toEqual([{ source: 'key:w', action: 'none' }, { source: 'key:a', action: 'none' }, { source: 'key:s', action: 'none' },
                             { source: 'key:d', action: 'none' }, { source: 'key:j', action: 'none' }]);
    expect(layer.binding.slice(unbinds.length)).toEqual(draft.bindings);
    expect(conflicts(layer.binding).size).toBe(0);
  });
  it('starts without official zones and places only user-created controls', () => {
    const fresh = { ...session(), user: { zone: [], binding: [] }, effective: { zone: [], binding: [escape] } };
    const empty = loadDraft(fresh);
    expect(empty.zones).toEqual([]);
    expect(empty.bindings).toEqual([escape]);
    const added = addControl(empty, 'button', surface);
    expect(added.zone).toBe('button_1');
    expect(addControl(added.draft, 'button', surface).zone).toBe('button_2');
    const box = resolveZone(added.draft.zones[0], surface);
    expect(box.cx - box.hw).toBeGreaterThanOrEqual(0);
    expect(box.cy + box.hh).toBeLessThanOrEqual(surface.height);
  });
});

describe('key editor stick defaults', () => {
  const empty = { zones: [], bindings: [escape] };
  it('gives the first stick WASD and the next one the arrows, without capturing keys', () => {
    expect(freeStickPreset(empty)).toBe('keys:w,a,s,d');
    const first = addControl(empty, 'stick', surface);
    const withFirst = setZoneBinding(first.draft, first.zone, newStick(first.zone, freeStickPreset(first.draft)!));
    expect(withFirst.bindings.at(-1)).toEqual({ source: 'keys:w,a,s,d', action: 'stick', zone: 'stick_1', radius: 0.6, settle_frames: 2, ramp_frames: 4 });
    // A roomy default stick: 22 % of the shorter side, so its 0.6 travel reaches about 13 %.
    expect(resolveZone(first.draft.zones[0], surface).hw).toBe(Math.round(600 * 0.22));
    expect(freeStickPreset(withFirst)).toBe('keys:up,left,down,right');
  });
  it('skips a preset any of whose keys is taken in the default or every mode', () => {
    expect(freeStickPreset({ zones: [], bindings: [{ source: 'key:s', action: 'button', zone: 'x' }] })).toBe('keys:up,left,down,right');
    expect(freeStickPreset({ zones: [], bindings: [{ source: 'key:w', action: 'button', zone: 'x', mode: 'menu' }] })).toBe('keys:w,a,s,d');
    expect(freeStickPreset({ zones: [], bindings: [{ source: 'key:d', action: 'key', mode: '*', key: 'back' },
                                                   { source: 'key:up', action: 'button', zone: 'x' }] })).toBeUndefined();
  });
});

describe('key editor crosshair', () => {
  it('adds one crosshair right of center with the core look defaults and a ` lock key', () => {
    const empty = { zones: [], bindings: [escape] };
    expect(hasLook(empty)).toBe(false);
    const added = addControl(empty, 'look', surface);
    expect(added.zone).toBe('aim_1');
    const box = resolveZone(added.draft.zones[0], surface);
    expect(box.circle).toBe(true);
    expect(box.cx).toBeGreaterThan(surface.width / 2);
    const draft = withLock(setZoneBinding(added.draft, added.zone, newLook(added.zone)));
    expect(hasLook(draft)).toBe(true);
    expect(draft.bindings).toContainEqual({ source: 'mouse:motion', action: 'look', zone: 'aim_1', sensitivity: 1, sensitivity_y: 1,
                                            invert_y: false, settle_frames: 0, max_offset_x: 0, max_offset_y: 0, regrip: 'single' });
    expect(lockBinding(draft)).toEqual({ source: 'key:grave', action: 'lock', mode: '*' });
    expect(buildLayer(draft, [escape]).binding).toContainEqual(lockBinding(draft));
    expect(lockBinding(setLock(draft, 'key:f4'))?.source).toBe('key:f4');
    // A second crosshair in the same mode would share mouse:motion.
    expect(conflicts([...draft.bindings, newLook('aim_2')]).size).toBe(2);
    // Removing the crosshair drops its lock key.
    expect(lockBinding(removeControl(draft, 'aim_1'))).toBeUndefined();
  });
  it('falls back to F3 and F4 when ` is taken, and to none when all are', () => {
    const button = (source: string) => ({ source, action: 'button', zone: 'x' } as Binding);
    expect(lockBinding(withLock({ zones: [], bindings: [button('key:grave')] }))?.source).toBe('key:f3');
    expect(lockBinding(withLock({ zones: [], bindings: [button('key:grave'), button('key:f3'), button('key:f4')] }))).toBeUndefined();
  });
  it('warns when the crosshair sits near the middle or on the left', () => {
    expect(crosshairTooLeft({ cx: 512, cy: 300, hw: 18, hh: 18, circle: true }, surface)).toBe(true);
    expect(crosshairTooLeft({ cx: 640, cy: 300, hw: 18, hh: 18, circle: true }, surface)).toBe(false);
  });
  it('spans the surface less the margin and cuts it to the max offsets', () => {
    const box = { cx: 600, cy: 300, hw: 18, hh: 18, circle: true };
    const look = newLook('aim_1');
    const margin = 600 * 0.03;
    expect(lookRange(box, look, surface)).toEqual({ x: margin, y: margin, width: 1024 - margin * 2, height: 600 - margin * 2 });
    expect(lookRange(box, { ...look, max_offset_x: 100, max_offset_y: 50 }, surface)).toEqual({ x: 500, y: 250, width: 200, height: 100 });
  });
});

describe('key editor transport', () => {
  it('moves the launch token out of the address bar', () => {
    const stored = new Map<string, string>();
    const storage = { getItem: (key: string) => stored.get(key) ?? null, setItem: (key: string, value: string) => void stored.set(key, value) };
    const replace = vi.fn();
    const location = { hash: '#token=0123456789abcdef0123', pathname: '/controls/', search: '' };
    expect(takeToken(location, storage, replace)).toBe('0123456789abcdef0123');
    expect(replace).toHaveBeenCalledWith('/controls/');
    expect(takeToken({ ...location, hash: '' }, storage, replace)).toBe('0123456789abcdef0123');
    expect(takeToken({ ...location, hash: '#token=short' }, undefined, replace)).toBeUndefined();
  });
  it('sends the bearer token and decodes results and errors', async () => {
    const replies: Array<{ status: number; body?: (id: number) => unknown }> = [
      { status: 200, body: id => ({ jsonrpc: '2.0', id, result: { frozen: true } }) },
      { status: 200, body: id => ({ jsonrpc: '2.0', id, error: { code: -32010, message: 'zone exceeds' } }) },
      { status: 401 },
    ];
    const fetcher = vi.fn(async (_url: string, init: RequestInit) => {
      const reply = replies.shift()!;
      const id = JSON.parse(String(init.body)).id as number;
      return new Response(reply.body ? JSON.stringify(reply.body(id)) : '', { status: reply.status });
    });
    const rpc = createRpc('0123456789abcdef', fetcher as unknown as typeof fetch);
    await expect(rpc('control.freeze')).resolves.toEqual({ frozen: true });
    expect((fetcher.mock.calls[0][1].headers as Record<string, string>).Authorization).toBe('Bearer 0123456789abcdef');
    await expect(rpc('control.apply', { layer: {} })).rejects.toBeInstanceOf(RpcError);
    await expect(rpc('control.get')).rejects.toBeInstanceOf(Unauthorized);
  });
});

describe('key editor swipes', () => {
  const button = (): ReturnType<typeof loadDraft> => ({
    zones: [placeZone('button_1', { cx: 850, cy: 97, hw: 38, hh: 38, circle: true }, surface)],
    bindings: [escape, { source: 'key:r', action: 'button', zone: 'button_1', press: 'tap' }],
  });
  const across = (draft: ReturnType<typeof loadDraft>) => {
    const swipe = newSwipe(draft, surface);
    return placeSwipe({ ...swipe, binding: { ...swipe.binding, source: 'key:q' } }, { x: 900, y: 97 }, { x: 800, y: 97 }, surface);
  };
  it('is a control of its own beside the button', () => {
    let draft = button();
    const swipe = across(draft);
    expect(swipe.binding).toEqual({ source: 'key:q', action: 'swipe', zone: 'swipe_1', dx: -100, dy: 0, duration_ms: 200 });
    draft = setSwipe(draft, swipe);
    draft = setSwipe(draft, { ...swipe, binding: { ...swipe.binding, duration_ms: 300 } });
    expect(draft.zones.map(zone => zone.name)).toEqual(['button_1', 'swipe_1']);
    expect(draft.bindings.map(binding => binding.source)).toEqual(['key:escape', 'key:r', 'key:q']);
    // Removing it takes its start point along.
    expect(removeControl(draft, 'swipe_1')).toEqual(button());
  });
  it('turns two-way with a second key of its own and back to one-way', () => {
    const swipe = across(button()), twoWay = setSwipeTwoWay(swipe.binding, true);
    let draft = setSwipe(button(), { ...swipe, binding: twoWay });
    // Without the second key it is saved as the one-way swipe it still is.
    expect(buildLayer(draft, []).binding.at(-1)).toEqual(swipe.binding);
    expect(setSwipeKey(twoWay, true, 'key:q')).toBeUndefined();
    const both = setSwipeKey(twoWay, true, 'key:r')!;
    draft = setSwipe(draft, { ...swipe, binding: both });
    expect(buildLayer(draft, []).binding.at(-1)).toEqual({ ...swipe.binding, reverse_source: 'key:r' });
    // The second key collides like any other, and once removed its saved binding is lifted.
    expect([...conflicts(draft.bindings)]).toEqual([1, 2]);
    expect(setSwipeTwoWay(both, false)).toEqual(swipe.binding);
    expect(buildLayer({ zones: [], bindings: [] }, [both]).binding.map(binding => binding.source)).toEqual(['key:q', 'key:r']);
  });
  it('stays in the editor without a key and is saved only once it has one', () => {
    let draft = setSwipe(button(), newSwipe(button(), surface));
    const swipe = newSwipe(draft, surface);
    draft = setSwipe(draft, swipe);
    expect(conflicts(draft.bindings).size).toBe(0);
    expect(keylessSwipes(draft).map(({ zone }) => zone.name)).toEqual(['swipe_1', 'swipe_2']);
    expect(buildLayer(draft, [])).toEqual({ zone: button().zones, binding: button().bindings });
    draft = setSwipe(draft, { ...swipe, binding: { ...swipe.binding, source: 'key:q' } });
    expect(buildLayer(draft, []).zone.map(zone => zone.name)).toEqual(['button_1', 'swipe_2']);
  });
  it('drags either end or the whole arrow, snaps near 45 degree steps and stays on the surface', () => {
    const swipe = across(button()), points = swipePoints(swipe, surface);
    expect(swipePoints(dragSwipe(swipe, 'end', points, { x: 790, y: 100 }, surface), surface)).toEqual({ start: { x: 900, y: 97 }, end: { x: 790, y: 97 } });
    expect(swipePoints(dragSwipe(swipe, 'start', points, { x: 950, y: 147 }, surface), surface)).toEqual({ start: { x: 950, y: 147 }, end: { x: 800, y: 97 } });
    const moved = dragSwipe(swipe, 'all', points, { x: 400, y: -400 }, surface);
    expect(moved.binding).toEqual(swipe.binding);
    const { start, end } = swipePoints(moved, surface);
    expect(start.x - end.x).toBe(100);
    expect(start.x).toBeLessThan(surface.width);
    expect(start.y).toBe(end.y);
    expect(end.y).toBeGreaterThanOrEqual(0);
    expect(swipePoints(dragSwipe(swipe, 'end', points, { x: 900, y: -300 }, surface), surface).end).toEqual({ x: 900, y: 0 });
  });
  it('reads a typed angle back and keeps the direction when only the distance changes', () => {
    for (const angle of [0, 37, 90, 180, 271, 359]) expect(swipeAngle(swipeTo(angle, 120))).toBe(angle);
    expect(resizeSwipe({ dx: -30, dy: 40 }, 100)).toEqual({ dx: -60, dy: 80 });
  });
});
