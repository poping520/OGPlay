import { t, tj, setLanguage, useLanguage, updateDocumentLanguage } from './i18n';
import { render } from 'preact';
import { useEffect, useMemo, useRef, useState } from 'preact/hooks';
import '../../packages/ui-kit/theme.css';
import './style.css';
import { captureHint, captureKey, captureMouse, captureWheel, joinStickSources, keyCaption, replaceStickSource, reservedKeys, sourceLabel, splitSources } from './keys';
import {
  addControl, backBinding, baseBindings, buildLayer, clampBox, conflicts, crosshairTooLeft, defaultSwipeMs, dragSwipe, freeStickPreset, hasLook, keylessSwipes, loadDraft, lockBinding, lookRange, minSwipe, newLook, newStick, newSwipe,
  placeZone, removeControl, resizeSwipe, resolveZone, setLock, setSwipe, setSwipeKey, setSwipeTwoWay, setZoneBinding, swipeAngle, swipeLength, swipePoints, swipeTo, swipeVector, toGuest, withLock,
  type Binding, type Box, type Draft, type Point, type Session, type Swipe, type Zone,
} from './model';
import { createRpc, rememberToken, resumeOnUnload, RpcError, takeToken, Unauthorized, type Rpc } from './rpc';

interface Frame { url: string; sequence: number }
interface Status { kind: 'info' | 'ok' | 'error'; text: string }
// direction: rebind only that stick direction instead of collecting all four, or 1 for the way back
// of a two-way swipe.
interface Capture { zone: string; kind: 'button' | 'stick' | 'lock' | 'swipe'; collected: string[]; template: Binding; direction?: number }
type SwipePart = 'start' | 'end' | 'all';
type Drag = { kind: 'move' | 'size' | 'travel' | 'swipe'; part?: SwipePart; points?: { start: Point; end: Point }; zone: string; start: { x: number; y: number }; box: Box; pointer: number };

const stickSteps = () => [t('controls.direction.up'), t('controls.direction.left'), t('controls.direction.down'), t('controls.direction.right')];
const pressNames = () => ({ tap: t('controls.action.tap'), hold: t('controls.action.hold'), repeat: t('controls.action.repeat') } as const);

function message(error: unknown): string {
  if (error instanceof RpcError && error.code === -32010) return t('controls.invalidConfig', { reason: error.message });
  if (error instanceof RpcError && error.code === -32011) return t('controls.noFrameYet');
  return error instanceof Error ? error.message : String(error);
}

function TokenForm({ onToken }: { onToken: (token: string) => void }) {
  const [value, setValue] = useState('');
  return <form class="token" onSubmit={event => { event.preventDefault(); if (value.trim()) onToken(value.trim()); }}>
    <h1>{t('controls.windowTitle')}</h1>
    <p>{t('controls.connect.prompt')}</p>
    <input value={value} onInput={event => setValue((event.target as HTMLInputElement).value)} placeholder={t('controls.connect.token')} autoFocus />
    <button class="pill main" type="submit">{t('controls.connect.button')}</button>
  </form>;
}

function zoneBindings(draft: Draft, zone: string) { return draft.bindings.filter(binding => binding.zone === zone); }

function bindingText(binding: Binding): string {
  if (binding.action === 'stick') return splitSources(binding.source).map(sourceLabel).join(' ');
  if (binding.action === 'look') return t('controls.crosshair.name');
  return sourceLabel(binding.source);
}
// The keys of a swipe: toward its end and, when two-way, back.
function swipeKeys(binding: Binding): string[] {
  return [binding.source, ...(binding.reverse_source === undefined ? [] : [binding.reverse_source])];
}
const swipeKeyText = (source: string) => source ? sourceLabel(source) : t('controls.unbound');

// A key drawn as a keycap, with a spoken caption when the cap is only a symbol ("~ 波浪键").
function Keycap({ source, text }: { source?: string; text?: string }) {
  const caption = source ? keyCaption(source) : undefined;
  return <span class="keycap-group"><kbd class="keycap">{text ?? (source ? sourceLabel(source) : '')}</kbd>{caption && <small>{caption}</small>}</span>;
}

// The shortcuts that work inside the game window; the mouse lock ones appear once there is a crosshair.
function ShortcutBar({ draft, fullscreen }: { draft: Draft; fullscreen: Session['fullscreen_shortcut'] }) {
  const lock = lockBinding(draft), back = backBinding(draft), look = hasLook(draft);
  return <div class="shortcuts" role="note">
    <b>{t('controls.shortcuts.title')}</b>
    {look && (lock
      ? <span class="shortcut primary"><Keycap source={lock.source} /><span>{t('controls.shortcuts.lockMouse')}</span></span>
      : <span class="shortcut warning-chip">{t('controls.lock.unsetHint')}</span>)}
    {back && <span class="shortcut"><Keycap text="Esc" />
      <span>{look && back.release_pointer ? t('controls.androidBackFree') : t('controls.androidBack')}</span></span>}
    <span class="shortcut"><Keycap text="F1" /><span>{t('controls.shortcuts.keyHints')}</span></span>
    <span class="shortcut"><Keycap text="F2" /><span>{t('controls.shortcuts.keySettings')}</span></span>
    {fullscreen && <span class="shortcut"><Keycap text={fullscreen === 'f11' ? 'F11' : '⌃⌘F'} />
      <span>{t('controls.shortcuts.fullscreen')}</span></span>}
  </div>;
}

function zoneSwipe(draft: Draft, zone: Zone): Swipe | undefined {
  const binding = draft.bindings.find(item => item.zone === zone.name && item.action === 'swipe');
  return binding && { zone, binding };
}

// The arrow's line with a head where a key swipes to (both ends when two-way) and the spot for each
// key just past its head, or beside it at the picture's edge. Keys are as large as on a new button.
function arrowShape({ start, end }: { start: Point; end: Point }, texts: string[], surface: { width: number; height: number }) {
  const font = Math.max(12, Math.min(28, Math.min(surface.width, surface.height) * 0.036));
  const length = Math.hypot(end.x - start.x, end.y - start.y) || 1;
  const head = Math.min(18, length * 0.4), wing = head * 0.6;
  const tip = (at: Point, ux: number, uy: number, text: string) => {
    const back = { x: at.x - ux * head, y: at.y - uy * head };
    // Half the label's box, plus room for the end handle.
    const halfWidth = [...text].reduce((sum, letter) => sum + (letter > '\u2e80' ? 1 : 0.65), 0) * font / 2, halfHeight = font * 0.6, gap = 14;
    const past = { x: at.x + ux * (halfWidth + gap), y: at.y + uy * (halfHeight + gap) };
    const inside = past.x >= halfWidth && past.x <= surface.width - halfWidth && past.y >= halfHeight && past.y <= surface.height - halfHeight;
    const side = halfHeight + gap;
    return { path: `M${back.x - uy * wing} ${back.y + ux * wing}L${at.x} ${at.y}L${back.x + uy * wing} ${back.y - ux * wing}`,
             label: { text, ...(inside ? past : { x: Math.min(Math.max(at.x, halfWidth), surface.width - halfWidth), y: at.y + (at.y > surface.height / 2 ? -side : side) }) } };
  };
  const ux = (end.x - start.x) / length, uy = (end.y - start.y) / length;
  const tips = texts.map((text, index) => index === 0 ? tip(end, ux, uy, text) : tip(start, -ux, -uy, text));
  return { path: `M${start.x} ${start.y}L${end.x} ${end.y}${tips.map(item => item.path).join('')}`, font, labels: tips.map(item => item.label) };
}

function Stage({ session, draft, frame, selected, conflicted, onSelect, onZone, onBinding, onSwipe, onMenu }: {
  session: Session; draft: Draft; frame: Frame | null; selected: string | null; conflicted: Set<string>;
  onSelect: (zone: string | null) => void; onZone: (zone: Zone) => void; onBinding: (zone: string, binding: Binding) => void;
  onSwipe: (swipe: Swipe) => void; onMenu: (zone: string, x: number, y: number) => void;
}) {
  const { width, height } = session.surface;
  const svg = useRef<SVGSVGElement>(null);
  const drag = useRef<Drag | null>(null);
  const point = (event: PointerEvent) => toGuest(event.clientX, event.clientY, svg.current!.getBoundingClientRect(), session.surface);
  const begin = (event: PointerEvent, kind: Drag['kind'], zone: Zone, part?: SwipePart) => {
    event.stopPropagation(); event.preventDefault();
    if (event.button !== 0) { onSelect(zone.name); return; }  // right click opens the menu, never drags
    svg.current!.setPointerCapture(event.pointerId);
    const swipe = part && zoneSwipe(draft, zone);
    drag.current = { kind, part, points: swipe && swipePoints(swipe, session.surface), zone: zone.name, start: point(event), box: resolveZone(zone, session.surface), pointer: event.pointerId };
    onSelect(zone.name);
  };
  const move = (event: PointerEvent) => {
    const active = drag.current;
    if (!active || active.pointer !== event.pointerId) return;
    const now = point(event), { box } = active;
    if (active.kind === 'move') {
      onZone(placeZone(active.zone, { ...box, cx: box.cx + now.x - active.start.x, cy: box.cy + now.y - active.start.y }, session.surface));
    } else if (active.kind === 'size') {
      const hw = Math.abs(now.x - box.cx), hh = Math.abs(now.y - box.cy);
      const next = box.circle ? { ...box, hw: Math.hypot(hw, hh), hh: Math.hypot(hw, hh) } : { ...box, hw, hh };
      onZone(placeZone(active.zone, clampBox(next, session.surface), session.surface));
    } else if (active.kind === 'swipe') {
      const zone = draft.zones.find(item => item.name === active.zone), swipe = zone && zoneSwipe(draft, zone);
      if (!swipe || !active.points) return;
      // An end follows the pointer from where it was grabbed; the whole arrow moves by the same distance.
      const moved = { x: now.x - active.start.x, y: now.y - active.start.y };
      const origin = active.part === 'start' ? active.points.start : active.part === 'end' ? active.points.end : { x: 0, y: 0 };
      onSwipe(dragSwipe(swipe, active.part!, active.points, { x: origin.x + moved.x, y: origin.y + moved.y }, session.surface));
    } else {
      const stick = zoneBindings(draft, active.zone).find(binding => binding.action === 'stick');
      // The handle sits on the diagonal, so the travel is the pointer's distance from the centre.
      const travel = Math.hypot(now.x - box.cx, now.y - box.cy) / box.hw;
      if (stick) onBinding(active.zone, { ...stick, radius: Math.round(Math.min(1, Math.max(0.1, travel)) * 100) / 100 });
    }
  };
  const end = (event: PointerEvent) => { if (drag.current?.pointer === event.pointerId) drag.current = null; };
  const menu = (event: MouseEvent, zone: Zone) => { event.preventDefault(); event.stopPropagation(); onSelect(zone.name); onMenu(zone.name, event.clientX, event.clientY); };
  const swipes = draft.zones.flatMap(zone => { const swipe = zoneSwipe(draft, zone); return swipe ? [{ swipe, points: swipePoints(swipe, session.surface) }] : []; });
  const handles = swipes.find(({ swipe }) => swipe.zone.name === selected);
  return <svg ref={svg} class="stage" viewBox={`0 0 ${width} ${height}`} style={{ aspectRatio: `${width} / ${height}` }}
              onPointerDown={() => onSelect(null)} onPointerMove={move} onPointerUp={end} onPointerCancel={end}
              onContextMenu={event => event.preventDefault()}>
    {frame ? <image href={frame.url} x="0" y="0" width={width} height={height} preserveAspectRatio="none" />
           : <rect class="placeholder" width={width} height={height} />}
    {/* Swipes lie under the buttons they cross; the selected one's two ends are drawn last, on top. */}
    {swipes.map(({ swipe: { zone, binding }, points }) => {
      const arrow = arrowShape(points, swipeKeys(binding).map(swipeKeyText), session.surface);
      return <g key={zone.name} class={`zone swipe ${zone.name === selected ? 'selected' : ''} ${conflicted.has(zone.name) ? 'conflict' : ''} ${binding.source ? '' : 'unbound'}`}
                onPointerDown={event => begin(event as PointerEvent, 'swipe', zone, 'all')} onContextMenu={event => menu(event as MouseEvent, zone)}>
        <line class="grab" x1={points.start.x} y1={points.start.y} x2={points.end.x} y2={points.end.y} />
        <path d={arrow.path} />
        {binding.reverse_source === undefined && <circle cx={points.start.x} cy={points.start.y} r="8" />}
        {arrow.labels.map((label, index) => <text key={index} x={label.x} y={label.y} font-size={arrow.font}>{label.text}</text>)}
      </g>;
    })}
    {draft.zones.filter(zone => !zoneSwipe(draft, zone)).map(zone => {
      const box = resolveZone(zone, session.surface);
      const bindings = zoneBindings(draft, zone.name);
      const stick = bindings.find(binding => binding.action === 'stick');
      const look = bindings.find(binding => binding.action === 'look');
      const classes = ['zone', zone.name === selected ? 'selected' : '', conflicted.has(zone.name) ? 'conflict' : '', bindings.length ? '' : 'unbound'].join(' ');
      const font = Math.max(12, Math.min(28, box.hh * 0.45));
      if (look) {
        // The crosshair: where the finger presses; when selected, the dashed box is where it may travel.
        const range = lookRange(box, look, session.surface), arm = box.hw * 1.8;
        return <g key={zone.name} class={`${classes} crosshair ${crosshairTooLeft(box, session.surface) ? 'warn' : ''}`} onPointerDown={event => begin(event as PointerEvent, 'move', zone)}
                  onContextMenu={event => menu(event as MouseEvent, zone)}>
          {zone.name === selected && <rect class="range" x={range.x} y={range.y} width={range.width} height={range.height} />}
          <circle cx={box.cx} cy={box.cy} r={box.hw} />
          <line x1={box.cx - arm} y1={box.cy} x2={box.cx + arm} y2={box.cy} />
          <line x1={box.cx} y1={box.cy - arm} x2={box.cx} y2={box.cy + arm} />
          <text x={box.cx} y={box.cy - arm - 12} font-size="16">{t('controls.crosshair.name')}</text>
          <text class="name" x={box.cx} y={box.cy + arm + 12} font-size="11">{zone.name}</text>
        </g>;
      }
      return <g key={zone.name} class={classes} onPointerDown={event => begin(event as PointerEvent, 'move', zone)}
                onContextMenu={event => menu(event as MouseEvent, zone)}>
        {box.circle ? <circle cx={box.cx} cy={box.cy} r={box.hw} /> : <rect x={box.cx - box.hw} y={box.cy - box.hh} width={box.hw * 2} height={box.hh * 2} rx="6" />}
        {stick ? <>
          <circle class="travel" cx={box.cx} cy={box.cy} r={box.hw * (stick.radius ?? 0.7)} />
          {splitSources(stick.source).map((source, index) => {
            const [dx, dy] = [[0, -1], [-1, 0], [0, 1], [1, 0]][index] ?? [0, 0];
            return <text x={box.cx + dx * box.hw * 0.6} y={box.cy + dy * box.hh * 0.6} font-size={font * 0.8}>{sourceLabel(source)}</text>;
          })}
        </> : <text x={box.cx} y={box.cy} font-size={font}>{bindings.length ? bindings.map(bindingText).join(' / ') : t('controls.unbound')}</text>}
        <text class="name" x={box.cx} y={box.cy + box.hh + 12} font-size="11">{zone.name}</text>
        {zone.name === selected && <>
          <circle class="handle" cx={box.cx + box.hw * (box.circle ? Math.SQRT1_2 : 1)} cy={box.cy + box.hh * (box.circle ? Math.SQRT1_2 : 1)} r="7"
                  onPointerDown={event => begin(event as PointerEvent, 'size', zone)} />
          {/* Travel handle on the same bottom-right diagonal as the size handle, clear of the four direction labels. */}
          {stick && (() => {
            const offset = box.hw * (stick.radius ?? 0.7) * Math.SQRT1_2, x = box.cx + offset, y = box.cy + offset;
            return <rect class="handle travel-handle" x={x - 6} y={y - 6} width="12" height="12" transform={`rotate(45 ${x} ${y})`}
                         onPointerDown={event => begin(event as PointerEvent, 'travel', zone)} />;
          })()}
        </>}
      </g>;
    })}
    {handles && <g class="zone swipe selected">
      {(['start', 'end'] as const).map(part => <circle key={part} class={`handle swipe-${handles.swipe.binding.reverse_source === undefined ? part : 'end'}`} cx={handles.points[part].x} cy={handles.points[part].y} r="9"
        onPointerDown={event => begin(event as PointerEvent, 'swipe', handles.swipe.zone, part)}
        onContextMenu={event => menu(event as MouseEvent, handles.swipe.zone)} />)}
    </g>}
  </svg>;
}

function NumberField({ label, value, min, max, step = 1, onChange }: { label: string; value: number; min: number; max: number; step?: number; onChange: (value: number) => void }) {
  return <label class="field">{label}
    <input type="number" value={value} min={min} max={max} step={step}
           onChange={event => { const next = Number((event.target as HTMLInputElement).value); if (Number.isFinite(next)) onChange(Math.min(max, Math.max(min, next))); }} />
  </label>;
}

function Inspector({ session, draft, zone, conflictedBindings, capturing, onZone, onBinding, onCapture, onStick, onLook, onSwipe, onRemove }: {
  session: Session; draft: Draft; zone: Zone; conflictedBindings: Set<number>; capturing?: number;
  onZone: (zone: Zone) => void; onBinding: (zone: string, binding: Binding) => void;
  onCapture: (zone: string, kind: Capture['kind'], direction?: number) => void; onStick: (zone: string) => void;
  onLook: (zone: string) => void; onSwipe: (swipe: Swipe) => void; onRemove: (zone: string) => void;
}) {
  const box = resolveZone(zone, session.surface);
  const bindings = zoneBindings(draft, zone.name);
  const binding = bindings.find(item => (item.mode ?? 'default') === 'default') ?? bindings[0];
  const reshape = (circle: boolean) => {
    const half = Math.min(box.hw, box.hh);
    onZone(placeZone(zone.name, { ...box, circle, hw: circle ? half : box.hw, hh: circle ? half : box.hh }, session.surface));
  };
  return <section class="inspector">
    <h2>{zone.name}</h2>
    {binding?.action !== 'look' && binding?.action !== 'swipe' && <div class="seg">
      <button class={box.circle ? 'on' : ''} aria-pressed={box.circle} onClick={() => reshape(true)}>{t('controls.shape.circle')}</button>
      <button class={box.circle ? '' : 'on'} aria-pressed={!box.circle} onClick={() => reshape(false)}>{t('controls.shape.rectangle')}</button>
    </div>}
    {!binding && <div class="row">
      <button class="pill main" onClick={() => onCapture(zone.name, 'button')}>{t('controls.makeButton')}</button>
      <button class="pill" onClick={() => onStick(zone.name)}>{t('controls.makeStick')}</button>
      {!hasLook(draft) && <button class="pill" onClick={() => onLook(zone.name)}>{t('controls.crosshair.make')}</button>}
    </div>}
    {binding?.action === 'button' && <>
      <p class={conflictedBindings.has(draft.bindings.indexOf(binding)) ? 'conflict-text' : ''}>{tj('controls.binding.key', { key: <b>{bindingText(binding)}</b> })}</p>
      <div class="row"><button class="pill" onClick={() => onCapture(zone.name, 'button')}>{t('controls.rebind')}</button></div>
      <div class="seg">{(['tap', 'hold', 'repeat'] as const).map(press =>
        <button class={(binding.press ?? 'hold') === press ? 'on' : ''} aria-pressed={(binding.press ?? 'hold') === press}
                onClick={() => onBinding(zone.name, { ...binding, press, repeat_frames: press === 'repeat' ? binding.repeat_frames ?? 2 : undefined })}>{pressNames()[press]}</button>)}
      </div>
      {binding.press === 'repeat' && <NumberField label={t('controls.repeatInterval')} value={binding.repeat_frames ?? 2} min={2} max={120}
        onChange={value => onBinding(zone.name, { ...binding, repeat_frames: value })} />}
      {hasLook(draft) && <label class="check">
        <input type="checkbox" checked={!!binding.release_pointer}
               onChange={event => onBinding(zone.name, { ...binding, release_pointer: (event.target as HTMLInputElement).checked || undefined })} />
        <span>{t('controls.lock.freeOnPress')}<small>{t('controls.lock.freeOnPressHint')}</small></span>
      </label>}
    </>}
    {binding?.action === 'swipe' && (() => {
      const vector = swipeVector(binding);
      const change = (next: Partial<Binding>) => onSwipe({ zone, binding: { ...binding, ...next } });
      const twoWay = binding.reverse_source !== undefined;
      const setTwoWay = (next: boolean) => {
        if (next === twoWay) return;
        onSwipe({ zone, binding: setSwipeTwoWay(binding, next) });
        if (next) onCapture(zone.name, 'swipe', 1);
      };
      return <>
        <div class="seg">
          <button class={twoWay ? '' : 'on'} onClick={() => setTwoWay(false)}>{t('controls.swipe.oneWay')}</button>
          {/* The second key follows the first. */}
          <button class={twoWay ? 'on' : ''} disabled={!binding.source} onClick={() => setTwoWay(true)}>{t('controls.swipe.twoWay')}</button>
        </div>
        {/* The small arrows turn with the direction while it is dragged or typed. */}
        {swipeKeys(binding).map((source, index) => <div key={index} class={`swipe-row ${conflictedBindings.has(draft.bindings.indexOf(binding)) ? 'conflict-text' : ''}`}>
          <span class="swipe-key">
            <svg viewBox="-10 -10 20 20" width="20" height="20" aria-hidden="true"><path transform={`rotate(${index * 180 - swipeAngle(vector)})`} d="M-7 0H7M2 -5L7 0L2 5" /></svg>
            <b>{swipeKeyText(source)}</b>
          </span>
          <button class="pill" onClick={() => onCapture(zone.name, 'swipe', index)}>{t(source ? 'controls.rebind' : 'controls.setKey')}</button>
        </div>)}
        <NumberField label={t('controls.swipe.angle')} value={swipeAngle(vector)} min={0} max={360} onChange={value => change(swipeTo(value, swipeLength(vector)))} />
        <NumberField label={t('controls.swipe.distance')} value={Math.round(swipeLength(vector))} min={minSwipe} max={Math.ceil(Math.hypot(session.surface.width, session.surface.height))}
          onChange={value => change(resizeSwipe(vector, value))} />
        <NumberField label={t('controls.swipe.duration')} value={binding.duration_ms ?? defaultSwipeMs} min={20} max={2000} step={10} onChange={value => change({ duration_ms: Math.round(value) })} />
        <small>{t(twoWay ? 'controls.swipe.twoWayHint' : 'controls.swipe.hint')}</small>
      </>;
    })()}
    {binding?.action === 'stick' && <>
      <div class={`directions ${conflictedBindings.has(draft.bindings.indexOf(binding)) ? 'conflict-text' : ''}`}>
        {splitSources(binding.source).map((source, index) =>
          <button key={index} class={capturing === index ? 'on' : ''} aria-label={t('controls.stick.directionKey', { direction: stickSteps()[index], key: sourceLabel(source) })}
                  onClick={() => onCapture(zone.name, 'stick', index)}><span>{stickSteps()[index]}</span><b>{capturing === index ? '…' : sourceLabel(source)}</b></button>)}
      </div>
      <small>{t('controls.stick.changeHint')}</small>
      <div class="row">
        <button class="pill" onClick={() => onCapture(zone.name, 'stick')}>{t('controls.stick.bindEach')}</button>
        <button class="pill" onClick={() => onBinding(zone.name, { ...binding, source: 'keys:w,a,s,d' })}>WASD</button>
        <button class="pill" onClick={() => onBinding(zone.name, { ...binding, source: 'keys:up,left,down,right' })}>{t('controls.stick.arrowKeys')}</button>
      </div>
      <NumberField label={t('controls.stick.travel')} value={binding.radius ?? 0.7} min={0.1} max={1} step={0.05}
        onChange={value => onBinding(zone.name, { ...binding, radius: Math.round(value * 100) / 100 })} />
      <NumberField label={t('controls.stick.holdFrames')} value={binding.settle_frames ?? 2} min={0} max={30}
        onChange={value => onBinding(zone.name, { ...binding, settle_frames: value })} />
      <NumberField label={t('controls.stick.moveFrames')} value={binding.ramp_frames ?? 4} min={1} max={30}
        onChange={value => onBinding(zone.name, { ...binding, ramp_frames: value })} />
      <small>{t('controls.stick.travelHint')}</small>
    </>}
    {binding?.action === 'look' && (() => {
      const lock = lockBinding(draft);
      return <>
        <p class={conflictedBindings.has(draft.bindings.indexOf(binding)) ? 'conflict-text' : ''}>{t('controls.crosshair.motionHint')}</p>
        {crosshairTooLeft(box, session.surface) && <p class="warning">{t('controls.crosshair.leftWarning')}</p>}
        <div class={`lock-row ${lock && conflictedBindings.has(draft.bindings.indexOf(lock)) ? 'conflict-text' : ''}`}>
          <span class="lock-title">{t('controls.lock.title')}</span>
          <span class="lock-keys">{lock ? <Keycap source={lock.source} /> : <em class="warning-chip">{t('controls.notSet')}</em>}</span>
          <button class="pill" onClick={() => onCapture(zone.name, 'lock')}>{lock ? t('controls.changeKey') : t('controls.setKey')}</button>
          <small>{t('controls.lock.explain')}</small>
        </div>
        <NumberField label={t('controls.look.horizontalSensitivity')} value={binding.sensitivity ?? 1} min={0.05} max={20} step={0.05}
          onChange={value => onBinding(zone.name, { ...binding, sensitivity: Math.round(value * 100) / 100 })} />
        <NumberField label={t('controls.look.verticalSensitivity')} value={binding.sensitivity_y ?? binding.sensitivity ?? 1} min={0.05} max={20} step={0.05}
          onChange={value => onBinding(zone.name, { ...binding, sensitivity_y: Math.round(value * 100) / 100 })} />
        <div class="seg">
          <button class={binding.invert_y ? '' : 'on'} aria-pressed={!binding.invert_y} onClick={() => onBinding(zone.name, { ...binding, invert_y: false })}>{t('controls.look.verticalNormal')}</button>
          <button class={binding.invert_y ? 'on' : ''} aria-pressed={!!binding.invert_y} onClick={() => onBinding(zone.name, { ...binding, invert_y: true })}>{t('controls.look.verticalInverted')}</button>
        </div>
        <div class="option-group">
          <span class="field-title">{t('controls.handoff.edge')}</span>
          <small>{t('controls.handoff.liftNote')}</small>
          <div class="seg">
            <button class={binding.regrip === 'handoff' ? '' : 'on'} aria-pressed={binding.regrip !== 'handoff'} onClick={() => onBinding(zone.name, { ...binding, regrip: 'single' })}>{t('controls.handoff.lift')}</button>
            <button class={binding.regrip === 'handoff' ? 'on' : ''} aria-pressed={binding.regrip === 'handoff'} onClick={() => onBinding(zone.name, { ...binding, regrip: 'handoff' })}>{t('controls.handoff.title')}</button>
          </div>
          {binding.regrip === 'handoff'
            ? <small class="option-note">{t('controls.handoff.overlapNote')}</small>
            : <small class="option-note">{t('controls.handoff.liftHint')}</small>}
        </div>
        <NumberField label={t('controls.look.maxHorizontal')} value={binding.max_offset_x ?? 0} min={0} max={session.surface.width}
          onChange={value => onBinding(zone.name, { ...binding, max_offset_x: value })} />
        <NumberField label={t('controls.look.maxVertical')} value={binding.max_offset_y ?? 0} min={0} max={session.surface.height}
          onChange={value => onBinding(zone.name, { ...binding, max_offset_y: value })} />
        <NumberField label={t('controls.stick.holdFrames')} value={binding.settle_frames ?? 0} min={0} max={30}
          onChange={value => onBinding(zone.name, { ...binding, settle_frames: value })} />
        <small>{t('controls.crosshair.placeHint')}</small>
      </>;
    })()}
    <div class="row"><button class="pill danger" onClick={() => onRemove(zone.name)}>{t('controls.deleteControl')}</button></div>
  </section>;
}

function OtherBindings({ draft, conflictedBindings, onRemove, onChange }: {
  draft: Draft; conflictedBindings: Set<number>; onRemove: (index: number) => void; onChange: (index: number, binding: Binding) => void;
}) {
  const others = draft.bindings.map((binding, index) => ({ binding, index })).filter(({ binding }) => !binding.zone);
  if (!others.length) return null;
  const look = hasLook(draft);
  return <section class="others">
    <h3>{t('controls.otherBindings')}</h3>
    {others.map(({ binding, index }) => <div class={`other ${conflictedBindings.has(index) ? 'conflict-text' : ''}`} key={index}>
      <span>{bindingText(binding)} → {binding.action === 'key' ? t('controls.androidKey', { key: binding.key ?? '' }) : binding.action === 'lock' ? t('controls.lock.short') : t('controls.switchMode', { mode: binding.target ?? '' })}
        {binding.mode && binding.mode !== 'default' ? <small>{t('controls.binding.mode', { mode: binding.mode === '*' ? t('controls.mode.all') : binding.mode })}</small> : null}
        {look && binding.action === 'key' && <label class="check inline">
          <input type="checkbox" checked={!!binding.release_pointer}
                 onChange={event => onChange(index, { ...binding, release_pointer: (event.target as HTMLInputElement).checked || undefined })} />
          <span>{t('controls.lock.alsoFree')}</span>
        </label>}</span>
      <button class="pill danger" onClick={() => onRemove(index)}>{t('controls.delete')}</button>
    </div>)}
  </section>;
}

function CaptureBanner({ capture, reserved, onMouse, onWheel, onCancel }: {
  reserved: readonly string[];
  capture: Capture; onMouse: (button: number) => void; onWheel: (deltaY: number) => void; onCancel: () => void;
}) {
  const prompt = capture.kind === 'lock' ? t('controls.capture.lockKey')
    : capture.kind === 'swipe' ? t('controls.capture.swipe')
    : capture.kind === 'button' ? t('controls.capture.zone', { zone: capture.zone })
    : capture.direction !== undefined ? t('controls.capture.stickNew', { direction: stickSteps()[capture.direction] })
    : t('controls.capture.stickStep', { direction: stickSteps()[capture.collected.length], step: capture.collected.length + 1 });
  return <div class="capture" role="dialog" aria-live="polite">
    <b>{prompt}</b><span>{captureHint(reserved)}</span>
    {(capture.kind === 'button' || capture.kind === 'swipe') && <div class="mouse-pad" onMouseDown={event => { event.preventDefault(); onMouse(event.button); }}
                                       onWheel={event => { event.preventDefault(); onWheel(event.deltaY); }}
                                       onContextMenu={event => event.preventDefault()}>{t('controls.mouse.capturePrompt')}</div>}
    <button class="pill" onClick={onCancel}>{t('controls.cancel')}</button>
  </div>;
}

function Editor({ rpc, onUnauthorized }: { rpc: Rpc; onUnauthorized: () => void }) {
  const [session, setSession] = useState<Session | null>(null);
  const [draft, setDraft] = useState<Draft | null>(null);
  const [base, setBase] = useState<Binding[]>([]);
  const [frame, setFrame] = useState<Frame | null>(null);
  const [selected, setSelected] = useState<string | null>(null);
  const [capture, setCapture] = useState<Capture | null>(null);
  const [menu, setMenu] = useState<{ zone: string; x: number; y: number } | null>(null);
  // The control menu closes on any other click, Escape, scrolling or resizing.
  useEffect(() => {
    if (!menu) return;
    const close = () => setMenu(null);
    const key = (event: KeyboardEvent) => { if (event.key === 'Escape') close(); };
    window.addEventListener('pointerdown', close); window.addEventListener('keydown', key);
    window.addEventListener('scroll', close, true); window.addEventListener('resize', close);
    return () => {
      window.removeEventListener('pointerdown', close); window.removeEventListener('keydown', key);
      window.removeEventListener('scroll', close, true); window.removeEventListener('resize', close);
    };
  }, [menu]);
  const [status, setStatus] = useState<Status>({ kind: 'info', text: t('controls.status.connecting') });
  const [dirty, setDirty] = useState(false);
  const [busy, setBusy] = useState(false);
  const [done, setDone] = useState(false);
  const captureRef = useRef<Capture | null>(null), draftRef = useRef<Draft | null>(null), capturedAt = useRef(-Infinity);
  const changeCapture = (next: Capture | null) => {
    if (!next && captureRef.current) capturedAt.current = performance.now();
    captureRef.current = next; setCapture(next);
  };
  const replaceDraft = (next: Draft | null) => { draftRef.current = next; setDraft(next); };

  const run = async (work: () => Promise<void>) => {
    setBusy(true);
    try { await work(); } catch (error) {
      if (error instanceof Unauthorized) onUnauthorized();
      setStatus({ kind: 'error', text: message(error) });
    } finally { setBusy(false); }
  };
  const load = async () => {
    const next = await rpc<Session>('control.get');
    setLanguage(next.language);
    setSession(next); replaceDraft(loadDraft(next)); setBase(baseBindings(next)); setDirty(false);
    return next;
  };
  const refreshFrame = async () => {
    const result = await rpc<{ data: string; mime_type: string; sequence: number }>('control.frame');
    setFrame({ url: `data:${result.mime_type};base64,${result.data}`, sequence: result.sequence });
  };
  const freeze = () => run(async () => {
    await rpc('control.freeze'); const next = await load(); await refreshFrame();
    setStatus({ kind: 'info', text: next.persistent ? t('controls.status.paused') : t('controls.status.pausedEphemeral') });
  });
  useEffect(() => { void freeze(); }, []);
  // The game resumes by itself when this heartbeat stops (window closed without pagehide).
  useEffect(() => {
    const timer = window.setInterval(() => { void rpc('control.status', { client: 'editor' }).catch(() => undefined); }, 2000);
    return () => window.clearInterval(timer);
  }, [rpc]);

  const update = (next: Draft) => { replaceDraft(next); setDirty(true); };
  const onZone = (zone: Zone) => { const current = draftRef.current; if (current) update({ ...current, zones: current.zones.map(item => item.name === zone.name ? zone : item) }); };
  const onBinding = (zone: string, binding: Binding) => { const current = draftRef.current; if (current) update(setZoneBinding(current, zone, binding)); };
  const startCapture = (zone: string, kind: Capture['kind'], direction?: number) => {
    const existing = draftRef.current && (kind === 'lock' ? lockBinding(draftRef.current) : zoneBindings(draftRef.current, zone).find(binding => binding.action === kind));
    const template: Binding = existing ?? (kind === 'stick' ? newStick(zone, '') : kind === 'lock' ? { source: '', action: 'lock', mode: '*' } : { source: '', action: 'button', zone, press: 'tap' });
    // A focused button would be activated again by the key's keyup (Space/Enter).
    (document.activeElement as HTMLElement | null)?.blur?.();
    setSelected(zone); changeCapture({ zone, kind, collected: [], template, direction });
  };
  const onSwipe = (swipe: Swipe) => { const current = draftRef.current; if (current) update(setSwipe(current, swipe)); };
  // The arrow appears at once, like a new button, and then asks for its key.
  const addSwipe = (swipe: Swipe) => { onSwipe(swipe); startCapture(swipe.zone.name, 'swipe'); };
  // A new stick takes the first free preset (WASD, then the arrows); only when both are taken does it ask for four keys.
  const makeStick = (current: Draft, zone: string) => {
    const preset = freeStickPreset(current);
    if (!preset) { update(current); startCapture(zone, 'stick'); return; }
    update(setZoneBinding(current, zone, newStick(zone, preset))); setSelected(zone);
    setStatus({ kind: 'info', text: t('controls.status.stickBound', { zone, keys: splitSources(preset).map(sourceLabel).join(' ') }) });
  };
  const makeLook = (current: Draft, zone: string) => {
    const next = withLock(setZoneBinding(current, zone, newLook(zone)));
    update(next); setSelected(zone);
    const lock = lockBinding(next);
    if (!lock) { setStatus({ kind: 'error', text: t('controls.status.crosshairNoKey', { zone }) }); return; }
    const key = [sourceLabel(lock.source), keyCaption(lock.source)].filter(Boolean).join(' ');
    setStatus({ kind: 'info', text: t('controls.status.crosshair', { zone, key }) });
  };
  // Key events can arrive before the next paint; capture state lives in refs so the listener
  // registered once always sees the latest capture and draft.
  const finishSource = (source: string) => {
    const active = captureRef.current, current = draftRef.current;
    if (!active || !current) return;
    if (active.kind === 'lock') {
      if (!source.startsWith('key:')) { setStatus({ kind: 'error', text: t('controls.lock.needsKeyboard') }); return; }
      update(setLock(current, source)); changeCapture(null); return;
    }
    if (active.kind === 'swipe') {
      // The arrow may have been dragged meanwhile, so take it from the draft.
      const zone = current.zones.find(item => item.name === active.zone), swipe = zone && zoneSwipe(current, zone);
      const binding = swipe && setSwipeKey(swipe.binding, active.direction === 1, source);
      if (swipe && !binding) { setStatus({ kind: 'error', text: t('controls.swipe.distinct') }); return; }
      if (swipe && binding) onSwipe({ zone: swipe.zone, binding });
      changeCapture(null); return;
    }
    if (active.kind === 'button') {
      // A new mouse button usually fires or aims, which games read as held; keys stay taps.
      const press = !active.template.source && source.startsWith('mouse:') ? 'hold' : active.template.press;
      update(setZoneBinding(current, active.zone, { ...active.template, source, press })); changeCapture(null); return;
    }
    if (active.direction !== undefined) {
      const group = replaceStickSource(active.template.source, active.direction, source);
      if (!group) { setStatus({ kind: 'error', text: t('controls.status.stickDistinct') }); return; }
      update(setZoneBinding(current, active.zone, { ...active.template, source: group })); changeCapture(null);
      setStatus({ kind: 'info', text: t('controls.status.stickChanged', { zone: active.zone, direction: stickSteps()[active.direction], key: sourceLabel(source) }) }); return;
    }
    if (active.collected.includes(source)) { setStatus({ kind: 'error', text: t('controls.status.stickDistinct') }); return; }
    const collected = [...active.collected, source];
    if (collected.length < 4) { changeCapture({ ...active, collected }); return; }
    update(setZoneBinding(current, active.zone, { ...active.template, source: joinStickSources(collected) })); changeCapture(null);
  };
  const finishRef = useRef(finishSource);
  finishRef.current = finishSource;
  const reserved = reservedKeys(session?.fullscreen_shortcut ?? null);
  useEffect(() => {
    const listener = (event: KeyboardEvent) => {
      if (!captureRef.current) return;
      event.preventDefault(); event.stopPropagation();
      if (event.repeat) return;
      if (event.code === 'Escape') { changeCapture(null); return; }
      const result = captureKey(event, reserved);
      if ('error' in result) setStatus({ kind: 'error', text: result.error }); else finishRef.current(result.source);
    };
    // A key that finished a capture must not activate a focused button on keyup.
    const swallow = (event: KeyboardEvent) => { if (captureRef.current || event.timeStamp - capturedAt.current < 1000) { event.preventDefault(); event.stopPropagation(); } };
    window.addEventListener('keydown', listener, true);
    window.addEventListener('keyup', swallow, true);
    return () => { window.removeEventListener('keydown', listener, true); window.removeEventListener('keyup', swallow, true); };
  }, [reserved]);

  const conflictedBindings = useMemo(() => draft ? conflicts(draft.bindings) : new Set<number>(), [draft]);
  const conflictedZones = useMemo(() => new Set([...conflictedBindings].map(index => draft?.bindings[index]?.zone).filter((zone): zone is string => !!zone)), [conflictedBindings]);

  if (!session || !draft) {
    return <div class="loading"><p class={status.kind}>{status.text}</p><button class="pill" onClick={() => void freeze()} disabled={busy}>{t('controls.retry')}</button></div>;
  }
  if (!session.surface.width || !session.surface.height) {
    return <div class="loading"><p>{t('controls.status.displayNotReady')}</p><button class="pill" onClick={() => void freeze()} disabled={busy}>{t('controls.retry')}</button></div>;
  }
  if (done) {
    return <div class="loading"><h1>{t('controls.applied.title')}</h1><p>{t('controls.applied.body')}</p></div>;
  }
  // Editing happens only while the game is paused; 试玩 and 完成 apply the draft first, so what runs is what was edited.
  const editing = session.frozen;
  const applyDraft = async () => {
    if (!dirty) return '';
    if (conflictedBindings.size) throw new Error(t('controls.status.conflicts'));
    const result = await rpc<{ saved: boolean; config_path: string | null }>('control.apply', { layer: buildLayer(draft, base) });
    const keyless = keylessSwipes(draft);
    await load();
    replaceDraft(keyless.reduce(setSwipe, draftRef.current!));
    return result.saved ? t('controls.saved') : t('controls.ephemeralNotSaved');
  };
  const tryOut = () => run(async () => {
    const saved = await applyDraft();
    await rpc('control.resume'); setSession({ ...session, frozen: false }); changeCapture(null);
    setStatus({ kind: 'info', text: t('controls.status.trying', { saved: saved ? ` (${saved})` : '' }) });
  });
  // The launcher closes this window once the game reports the finished edit; a browser tab stays on the done page.
  const finish = () => run(async () => {
    await applyDraft();
    changeCapture(null);
    await rpc('control.resume', { close: true });
    setDone(true);
  });
  const selectedZone = draft.zones.find(zone => zone.name === selected);
  return <div class="editor">
    <header>
      <h1>{t('controls.title')}</h1>
      <span class="state"><span class={`led ${editing ? 'warning' : 'running'}`} />{editing ? t('controls.state.editing') : t('controls.state.trying')}</span>
      {editing && <>
        <button class="pill" onClick={() => { const added = addControl(draft, 'button', session.surface); update(added.draft); startCapture(added.zone, 'button'); }}>{t('controls.addButton')}</button>
        <button class="pill" onClick={() => { const added = addControl(draft, 'stick', session.surface); makeStick(added.draft, added.zone); }}>{t('controls.addStick')}</button>
        <button class="pill" onClick={() => addSwipe(newSwipe(draft, session.surface))}>{t('controls.addSwipe')}</button>
        <button class="pill" disabled={hasLook(draft)} title={hasLook(draft) ? t('controls.crosshair.exists') : t('controls.crosshair.addHint')}
                onClick={() => { const added = addControl(draft, 'look', session.surface); makeLook(added.draft, added.zone); }}>{t('controls.crosshair.add')}</button>
      </>}
      <span class="spacer" />
      {dirty && <span class="unsaved">{t('controls.unapplied')}</span>}
      {editing ? <>
        <button class="pill" disabled={busy || !dirty} title={t('controls.discard.hint')} onClick={() => void run(async () => { await load(); setStatus({ kind: 'info', text: t('controls.discard.done') }); })}>{t('controls.discard.button')}</button>
        <button class="pill" disabled={busy || conflictedBindings.size > 0} title={t('controls.try.hint')} onClick={() => void tryOut()}>{t('controls.try.button')}</button>
      </> : <button class="pill" disabled={busy} title={t('controls.edit.hint')} onClick={() => void freeze()}>{t('controls.edit.button')}</button>}
      <button class="pill main" disabled={busy || conflictedBindings.size > 0} title={t('controls.done.hint')} onClick={() => void finish()}>{t('controls.done.button')}</button>
    </header>
    <ShortcutBar draft={draft} fullscreen={session.fullscreen_shortcut} />
    {menu && editing && <div class="context-menu" role="menu" style={{ left: `${menu.x}px`, top: `${menu.y}px` }}
                              onPointerDown={event => event.stopPropagation()}>
      <span class="context-title">{menu.zone}</span>
      <button class="danger" role="menuitem" onClick={() => { update(removeControl(draft, menu.zone)); setSelected(null); setMenu(null); }}>{t('controls.deleteControl')}</button>
      <button role="menuitem" onClick={() => setMenu(null)}>{t('controls.cancel')}</button>
    </div>}
    <p class={`status ${status.kind}`} role="status">{status.text}</p>
    {capture && <CaptureBanner capture={capture} reserved={reserved} onCancel={() => changeCapture(null)}
      onMouse={button => { const result = captureMouse(button); if ('error' in result) setStatus({ kind: 'error', text: result.error }); else finishSource(result.source); }}
      onWheel={deltaY => { const result = captureWheel(deltaY); if ('error' in result) setStatus({ kind: 'error', text: result.error }); else finishSource(result.source); }} />}
    <div class={`workspace ${editing ? '' : 'locked'}`} inert={!editing}>
      <div class="canvas"><Stage session={session} draft={draft} frame={frame} selected={selected} conflicted={conflictedZones}
        onSelect={setSelected} onZone={onZone} onBinding={onBinding} onSwipe={onSwipe} onMenu={(zone, x, y) => setMenu({ zone, x, y })} />
        {!editing && <p class="canvas-note">{t('controls.frame.tryingCaption')}</p>}
        {editing && !frame && <div class="canvas-note">{t('controls.frame.none')}<button class="pill" disabled={busy} onClick={() => void run(refreshFrame)}>{t('controls.frame.refresh')}</button></div>}
      </div>
      <aside>
        {selectedZone ? <Inspector session={session} draft={draft} zone={selectedZone} conflictedBindings={conflictedBindings}
            capturing={capture?.zone === selectedZone.name ? capture.direction : undefined}
            onZone={onZone} onBinding={onBinding} onCapture={startCapture} onStick={zone => { if (draftRef.current) makeStick(draftRef.current, zone); }}
            onLook={zone => { if (draftRef.current) makeLook(draftRef.current, zone); }}
            onSwipe={onSwipe}
            onRemove={zone => { update(removeControl(draft, zone)); setSelected(null); }} />
          : <section class="inspector"><p>{t('controls.canvasHint')}</p></section>}
        <OtherBindings draft={draft} conflictedBindings={conflictedBindings}
          onRemove={index => update({ ...draft, bindings: draft.bindings.filter((_, i) => i !== index) })}
          onChange={(index, binding) => update({ ...draft, bindings: draft.bindings.map((item, i) => i === index ? binding : item) })} />
        <p class="path"><small>{session.config_path ? t('controls.saveLocation', { path: session.config_path }) : t('controls.ephemeralNote')}</small></p>
      </aside>
    </div>
  </div>;
}

function App() {
  const currentLanguage = useLanguage();
  useEffect(updateDocumentLanguage, [currentLanguage]);
  const [token, setToken] = useState(() => takeToken(location, sessionStorageOrUndefined(), url => history.replaceState(null, '', url)));
  const rpc = useMemo(() => token ? createRpc(token) : null, [token]);
  useEffect(() => {
    if (!token) return;
    const listener = () => resumeOnUnload(token);
    window.addEventListener('pagehide', listener);
    return () => window.removeEventListener('pagehide', listener);
  }, [token]);
  if (!rpc) return <TokenForm onToken={value => { rememberToken(value, sessionStorageOrUndefined()); setToken(value); }} />;
  return <Editor rpc={rpc} onUnauthorized={() => setToken(undefined)} />;
}

function sessionStorageOrUndefined(): Storage | undefined {
  try { return window.sessionStorage; } catch { return undefined; }
}

updateDocumentLanguage();
render(<App />, document.getElementById('app')!);
