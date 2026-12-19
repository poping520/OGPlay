import type { SettingField, SettingValue } from './settings';
import { t } from '../shared/i18n';

// The guest screen size the presets give, as the host computes it (src/frontend/library/screen_settings.cpp and
// SurfaceLongSide/SurfaceSizeForDisplay/AdaptSurfaceToDisplay in run_options.cpp): screen_resolution is the short side,
// "auto" (1080p where the display has it, else 720p), "native" (the display's pixels) or "custom" (the width/height rows as set), screen_aspect the long side or "screen" (the display's). The short side limits presets;
// the desktop host independently fits its decorated window without changing the guest resolution.
export interface Size { width: number; height: number }

const resolutions: Record<string, number> = { '480p': 480, '540p': 540, '720p': 720, '1080p': 1080, '1440p': 1440, '2160p': 2160 };
const aspects: Record<string, [number, number]> = {
  '4:3': [4, 3], '16:10': [16, 10], '16:9': [16, 9], '18:9': [18, 9], '19.5:9': [39, 18], '20:9': [20, 9],
};
const MAXIMUM = 4096;

// Nearest length, made even (rounded up), between the short side and 4096.
export function longSide(short: number, numerator: number, denominator: number): number {
  let long = Math.floor((2 * short * numerator + denominator) / (2 * denominator));
  long += long % 2;
  return Math.min(MAXIMUM, Math.max(short, long));
}

// This device's display in pixels, landscape; null when the page cannot tell.
export function deviceDisplay(): Size | null {
  if (typeof window === 'undefined' || !window.screen) return null;
  const ratio = window.devicePixelRatio || 1;
  const a = Math.round(window.screen.width * ratio), b = Math.round(window.screen.height * ratio);
  return a > 0 && b > 0 ? { width: Math.max(a, b), height: Math.min(a, b) } : null;
}

// The display's ratio as the aspect choices write it: a listed ratio when it is one, otherwise width per 9
// (2376 × 1080 is 19.8:9).
export function aspectName(display: Size): string {
  const ratio = display.width / display.height;
  const listed = Object.entries(aspects).find(([, [numerator, denominator]]) => Math.abs(ratio - numerator / denominator) < 0.01);
  return listed ? listed[0] : `${Math.round(ratio * 90) / 10}:9`;
}
// 'settings.screen.fit' with the ratio it stands for on this device.
export function followScreenLabel(display: Size | null = deviceDisplay()): string {
  return display ? t('settings.screen.fitRatio', { ratio: aspectName(display) }) : t('settings.screen.fit');
}

// 'settings.screen.native' with this device's size, when known.
export function nativeLabel(display: Size | null = deviceDisplay()): string {
  return display ? t('settings.screen.nativeSize', { width: display.width, height: display.height }) : t('settings.screen.native');
}

// The density a size gets while 屏幕密度 is automatic (AutoDensityDpi in run_options.cpp).
const densities = [120, 160, 240, 320, 480, 640, 960];
export function autoDensity(size: Size): number {
  const exact = Math.floor(Math.min(size.width, size.height) * 320 / 720);
  return densities.reduce((best, dpi) => Math.abs(dpi - exact) < Math.abs(best - exact) ? dpi : best);
}

export const isCustomScreen = (values: Record<string, SettingValue>) => values.screen_resolution === 'custom';

// The landscape size a launch gets on `display` (null: unknown), or null for a custom size.
export function presetSize(values: Record<string, SettingValue>, display: Size | null): Size | null {
  const aspect = String(values.screen_aspect);
  const [numerator, denominator] = aspect !== 'screen' ? aspects[aspect] ?? [16, 9] : display ? [display.width, display.height] : [16, 9];
  let short = resolutions[String(values.screen_resolution)];
  if (values.screen_resolution === 'auto') short = display && display.height >= 1080 ? 1080 : 720;
  if (values.screen_resolution === 'native') {
    short = display ? Math.min(display.height, 2160) : 720;
    // An aspect wider than the display is limited by its width.
    const room = display ? Math.floor(Math.min(display.width, MAXIMUM) * denominator / numerator) : short;
    if (room < short) short = Math.max(2, room - room % 2);
  }
  if (!short) return null;
  let long = longSide(short, numerator, denominator);
  if (display) {
    if (short > display.height) { long = longSide(display.height, long, short); short = display.height; }
    if (aspect === 'screen' && display.width !== display.height) long = longSide(short, display.width, display.height);
  }
  return { width: long, height: short };
}

// The rows a page shows: width/height only for a custom size, the aspect only for a preset, the density value only for
// a custom density; the resolution row lists presets up to
// the display's height (and keeps the current one, which may come from another device).
export function screenFields(fields: SettingField[], values: Record<string, SettingValue>, display: Size | null): SettingField[] {
  const custom = isCustomScreen(values);
  return fields.flatMap(field => {
    if (field.key === 'screen_width' || field.key === 'screen_height') return custom ? [field] : [];
    if (field.key === 'screen_aspect') return custom ? [] : [field];
    if (field.key === 'density_dpi') return values.screen_density === 'custom' ? [field] : [];
    if (field.key === 'screen_resolution' && display)
      return [{ ...field, choices: field.choices.filter(choice =>
        choice === values.screen_resolution || !(choice in resolutions) || resolutions[choice] <= display.height) }];
    return [field];
  });
}

// Under the resolution row: what a preset gives on this device (custom sizes show their own rows instead).
export function ScreenSizeNote({ values, display }: { values: Record<string, SettingValue>; display: Size | null }) {
  const size = presetSize(values, display);
  if (!size) return null;
  return <div class="row-extra screen-size">
    <p><b>{t('settings.screen.actual', { width: size.width, height: size.height })}{values.screen_density === 'auto' && ` · ${autoDensity(size)} dpi`}</b></p>
    {display && <p>{t('settings.screen.display', { width: display.width, height: display.height })}</p>}
  </div>;
}
