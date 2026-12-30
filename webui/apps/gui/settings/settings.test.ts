import { describe, expect, it } from 'vitest';
import { changedKeys, displayValue, factRows, fieldMeta, globalOnlyInSharedGroup, groups, isDirty, isLauncherGroup, overlayFields, playFieldDisabled, settingsError, shownFields, shownGroups, stepValue, suggestedPreset, type SettingField } from './settings';
import { gameGroups } from './game-settings';
import { SETTING_ICONS, SHARED_ICONS } from './setting-icons';
import { creditSummary, creditTree, type CreditProject } from './credits';
import { reflow } from './license-text';
import { checkedTime, updateSummary } from './update-card';
import { setLanguage } from '../shared/i18n';
const [creditsData] = Object.values(import.meta.glob('../../../../data/credits.json', { query: '?raw', import: 'default', eager: true })) as string[];
const field = (key: string, initial: string | number | boolean, choices: string[] = []): SettingField =>
  ({ key, initial, choices, min: 1, max: 4, group: 'general', unit: '', reserved: '', scope: 'shared', directory: false, hidden: false });
describe('settings drafts', () => {
  it('labels the Windows graphics choices', () => {
    const gpu = { ...field('gpu_adapter', 'automatic', ['automatic', 'pnp/A']), choice_labels: { 'pnp/A': 'GPU A' } };
    expect(displayValue(gpu, 'automatic')).toBe('自动（优先高性能）');
    expect(displayValue(gpu, 'pnp/A')).toBe('GPU A');
    expect(displayValue(gpu, 'pnp/B')).toBe('不可用（自动选择）');
    expect(settingsError([gpu], { gpu_adapter: 'pnp/B' })).toBeNull();
    const backend = field('angle_backend', 'automatic', ['automatic', 'd3d11', 'vulkan']);
    expect(fieldMeta(backend).hint).toBe('自动模式根据游戏的贴图格式选择后端，通常使用 D3D11，仅声明 ASTC 的游戏优先使用 Vulkan。画面异常时可手动切换。');
    expect(backend.choices.map(value => displayValue(backend, value))).toEqual(['自动', 'D3D11', 'Vulkan']);
  });
  it('shows and validates the shared app-language choices', () => {
    const locale = field('locale', 'ui', ['ui', 'zh-CN', 'zh-TW', 'en-US', 'ja-JP']);
    expect(displayValue(locale, 'ui')).toBe('跟随界面语言');
    expect(displayValue(locale, 'zh-CN')).toBe('简体中文');
    expect(displayValue(locale, 'zh-TW')).toBe('繁體中文');
    expect(displayValue(locale, 'en-US')).toBe('English');
    expect(displayValue(locale, 'ja-JP')).toBe('日本語');
    expect(settingsError([locale], { locale: 'ui' })).toBeNull();
    expect(settingsError([locale], { locale: 'invalid' })).not.toBeNull();
  });
  const fields = [field('theme', 'dark', ['dark', 'light']), field('supersample', 1), field('enabled', false)];
  const values = { theme: 'dark', supersample: 1, enabled: false };
  it('rejects missing, unknown, wrong type, enum and non-finite numeric inputs', () => {
    expect(settingsError(fields, values)).toBeNull();
    for (const bad of [{ ...values, extra: true }, { ...values, theme: 'blue' }, { ...values, enabled: 'true' },
      { ...values, supersample: NaN }, { ...values, supersample: 1.5 }, { ...values, supersample: 5 }, {}])
      expect(settingsError(fields, bad)).not.toBeNull();
  });
  it('keeps edits dirty until the saved values match', () => {
    expect(isDirty(values, { ...values })).toBe(false);
    expect(isDirty(values, { ...values, enabled: true })).toBe(true);
    expect(isDirty(values, { ...values, supersample: NaN })).toBe(true);
    expect(isDirty(values, {})).toBe(true);
  });
  it('lists changed keys including ones present on one side only', () => {
    expect(changedKeys({ a: 1, b: true }, { a: 2, b: true, c: 'x' })).toEqual(['a', 'c']);
    expect(changedKeys({ a: 1 }, {})).toEqual(['a']);
  });
  it('words fields from their key with unit and reserved codes', () => {
    const jit = { ...field('jit_cache_mb', 64), unit: 'mb', reserved: 'runtimeConfig' };
    expect(fieldMeta(jit)).toEqual({ label: 'JIT 缓存', unit: 'MB', hint: '', reserved: '运行时配置入口尚未接入' });
    expect(fieldMeta(field('cpu_cores', 1))).toEqual({ label: '虚拟 CPU 核数', unit: '', hint: '游戏查询到的核数；不限制宿主线程', reserved: '' });
    expect(fieldMeta(field('ephemeral_sandbox', false))).toEqual({ label: '临时存档', unit: '', hint: '退出不保留本次存档', reserved: '' });
    expect(fieldMeta(field('max_fps', 'unlimited')).label).toBe('帧率上限');
    expect(displayValue({ ...jit }, 128)).toBe('128 MB');
    expect(displayValue({ ...field('dir', ''), directory: true }, '')).toBe('默认');
    const fps = { ...field('max_fps', 'unlimited'), choices: ['30', '60', 'unlimited'] };
    expect(displayValue(fps, '60')).toBe('60 FPS');
    expect(displayValue(fps, 'unlimited')).toBe('不限');
  });
  it('steps booleans, choices and clamped numbers', () => {
    expect(stepValue(fields[2], false, 0)).toBe(true);
    expect(stepValue(fields[0], 'light', 1)).toBe('dark');
    expect(stepValue(fields[0], 'dark', -1)).toBe('light');
    expect(stepValue(fields[1], 4, 1)).toBe(4);
    expect(stepValue(fields[1], NaN, 1)).toBe(2);
    expect(stepValue({ ...field('volume', 100), unit: 'percent', max: 100 }, 50, -1)).toBe(45);
  });
});

// Host field definitions: `{"key", "group", "label", ...}` rows (one line or one field per line, as clang-format
// leaves them).
const hostSettings = Object.values(import.meta.glob(['../../../../src/frontend/library/settings.cpp', '../../../../src/frontend/library/game_settings.cpp'],
  { query: '?raw', import: 'default', eager: true })) as string[];
describe('reserved settings in release builds', () => {
  it('drops reserved rows and the groups they leave empty, keeping groups that never had fields', () => {
    const reserved = { ...field('volume', 100), group: 'audio', reserved: 'runtime' };
    const live = { ...field('supersample', 1), group: 'display' };
    const all = [reserved, live];
    expect(shownFields(all, true)).toEqual(all);
    const shown = shownFields(all, false);
    expect(shown).toEqual([live]);
    const pageGroups = [['display', '显示', ''], ['audio', '音频', ''], ['about', '关于', '']] as const;
    expect(shownGroups(pageGroups, all, shown).map(([key]) => key)).toEqual(['display', 'about']);
    expect(shownGroups(pageGroups, all, all).map(([key]) => key)).toEqual(['display', 'audio', 'about']);
  });
  it('never shows rows the host hides, in any build', () => {
    const hidden = { ...field('cartridge', '3d'), hidden: true };
    const live = field('theme', 'dark');
    expect(shownFields([hidden, live], true)).toEqual([live]);
    expect(shownFields([hidden, live], false)).toEqual([live]);
  });
});

describe('setting row icons', () => {
  it('give every host setting its own glyph, repeated only for the same concept', () => {
    const groupKeys = new Set<string>([...groups, ...gameGroups].map(([key]) => key));
    const keys = new Set<string>();
    for (const text of hostSettings) {
      for (const [, key, group] of text.matchAll(/\{\s*"([a-z0-9_]+)",\s*"([a-z]+)",\s*"/g)) if (groupKeys.has(group)) keys.add(key);
    }
    expect(hostSettings.length).toBe(2);
    expect(keys.size).toBeGreaterThan(60);
    expect([...keys].filter(key => !SETTING_ICONS[key])).toEqual([]);
    const shared = new Set(SHARED_ICONS.map(pair => pair.join()));
    const repeats = Object.entries(SETTING_ICONS).flatMap(([key, glyph], index, all) =>
      all.slice(index + 1).filter(([, other]) => other === glyph).map(([other]) => [key, other].join()));
    expect(repeats.filter(pair => !shared.has(pair))).toEqual([]);
  });
});

describe('host facts', () => {
  it('labels stable ids, words coded values and keeps data as is', () => {
    expect(factRows({ android_manifest: null, profile_status: 'missing', custom: 'x', artifacts_error: 'boom' }))
      .toEqual([['Android / BootDex / guest JNI 制品清单', '文件不可用或超过读取上限'], ['制品信息不可用', 'boom'],
        ['Profile 状态', '记录的 Profile 在所选目录中不存在。'], ['custom', 'x']]);
  });
});
describe('open-source credits', () => {
  const project = (id: string, parent?: string): CreditProject => ({ id, name: id, version: '1.0', url: '', license: 'MIT', parent });
  const tree = creditTree([project('dynarmic'), project('oaknut', 'dynarmic'), project('zydis', 'dynarmic'), project('zycore', 'zydis'), project('boost'), project('three'), project('draco', 'three')]);
  it('keeps direct projects on top and folds the rest inside their parent, in list order', () => {
    expect(tree.map(node => node.project.id)).toEqual(['dynarmic', 'boost', 'three']);
    expect(tree[0].children.map(node => node.project.id)).toEqual(['oaknut', 'zydis']);
    expect(tree[0].children[1].children.map(node => node.project.id)).toEqual(['zycore']);
  });
  it('counts nested dependencies in the row summary', () => {
    expect(creditSummary(tree[0])).toBe('MIT · 3 个依赖');
    expect(creditSummary(tree[1])).toBe('MIT');
    expect(creditSummary(tree[2])).toBe('MIT · 1 个依赖');
  });
  it('joins wrapped license lines and keeps list items, headings, credits and tables apart', () => {
    const text = [
      '                    Sample License', '                 https://sample.example.org/license/', '',
      '  Copyright (c) 2011 First Author of the Sample Project <first@example.org>',
      '  Copyright (c) 2012 Second Author', '',
      '  Redistribution is allowed for any purpose, with or without changes, as',
      '  long as these conditions are met:',
      '  1. The origin of the sample must not be misrepresented; you must not say',
      '     that you wrote it.',
      '  2. This notice stays.', '',
      '  First Author          Second Author', '  =====================================',
    ].join('\n');
    expect(reflow(text).map(block => [block.kind, block.indent, block.gap, block.text])).toEqual([
      ['text', 18, false, 'Sample License'],
      ['text', 15, false, 'https://sample.example.org/license/'],
      ['text', 0, true, 'Copyright (c) 2011 First Author of the Sample Project <first@example.org>'],
      ['text', 0, false, 'Copyright (c) 2012 Second Author'],
      ['text', 0, true, 'Redistribution is allowed for any purpose, with or without changes, as long as these conditions are met:'],
      ['text', 0, false, '1. The origin of the sample must not be misrepresented; you must not say that you wrote it.'],
      ['text', 0, false, '2. This notice stays.'],
      ['table', 0, true, 'First Author          Second Author'],
      ['rule', 0, false, '====================================='],
    ]);
  });
  it('drops nothing but line breaks, indentation and comment marks from the shipped licenses', () => {
    const bare = (text: string) => text.replace(/^(?:[ \t]*(?:\/\/+|\*|#)(?=\s|$))+/gm, '').replace(/\s+/g, '');
    const { projects } = JSON.parse(creditsData) as { projects: { notices: { text?: string }[] }[] };
    const texts = projects.flatMap(item => item.notices).flatMap(notice => notice.text ?? []);
    expect(texts.length).toBeGreaterThan(30);
    for (const text of texts) expect(bare(reflow(text).map(block => block.text).join('\n'))).toBe(bare(text));
  });
});
describe('OGPlay card', () => {
  const status = { current: '0.7.0-dev.1', latest: '0.6.0', checked_at: 1, checking: false, failed: false, available: false };
  it('names the latest release only when it is an update', () => {
    expect(updateSummary(status)).toBe('已是最新版本。');
    expect(updateSummary({ ...status, latest: '0.8.0', available: true })).toContain('0.8.0');
  });
  it('writes the time of the last check in the interface language', () => {
    const time = new Date(2026, 11, 28, 19, 16).getTime();
    expect(checkedTime(time)).toBe('2026/12/28 19:16');
    setLanguage('en-US');
    expect(checkedTime(time)).toMatch(/^12\/28\/2026, 07:16\sPM$/);
    setLanguage('zh-CN');
  });
});
describe('fps overlay rows', () => {
  it('shows the corner only while the counter is on', () => {
    const fields = [field('fps_overlay', false), field('fps_overlay_position', 'top-left', ['top-left', 'top-right', 'bottom-left', 'bottom-right'])];
    expect(overlayFields(fields, { fps_overlay: false }).map(item => item.key)).toEqual(['fps_overlay']);
    expect(overlayFields(fields, { fps_overlay: true }).map(item => item.key)).toEqual(['fps_overlay', 'fps_overlay_position']);
    expect(displayValue(fields[1], 'bottom-right')).toBe('右下');
  });
});
describe('play license and billing rows', () => {
  it('keeps every Play row visible and disabled while Google Play is off', () => {
    const fields = [
      field('google_play', true),
      field('google_play_account', 'OGPlayer@example.com'),
      field('google_play_license', 'not-licensed', ['not-licensed', 'licensed', 'error-contacting-server']),
      field('google_play_billing', 'available', ['available', 'unavailable']),
    ];
    expect(overlayFields(fields, { google_play: false })).toEqual(fields);
    expect(overlayFields(fields, { google_play: true })).toEqual(fields);
    expect(fields.map(item => playFieldDisabled(item, { google_play: false }))).toEqual([false, true, true, true]);
    expect(fields.map(item => playFieldDisabled(item, { google_play: true }))).toEqual([false, false, false, false]);
    expect(displayValue(fields[2], 'error-contacting-server')).toBe('暂时无法验证');
    expect(displayValue(fields[3], 'unavailable')).toBe('不可用');
  });

  it('keeps the license helper row and preference while disabling it', () => {
    const license = field('google_play_license', 'licensed');
    const helper = field('google_play_license_compat', false);
    const fields = [license, helper];
    const values = { google_play: true, google_play_license: 'licensed', google_play_license_compat: true };
    expect(overlayFields(fields, values)).toEqual(fields);
    expect(playFieldDisabled(helper, values)).toBe(false);
    for (const result of ['not-licensed', 'error-contacting-server']) {
      expect(overlayFields(fields, { ...values, google_play_license: result })).toEqual(fields);
      expect(playFieldDisabled(helper, { ...values, google_play_license: result })).toBe(true);
    }
    const off = { ...values, google_play: false };
    expect(overlayFields(fields, off)).toEqual(fields);
    expect(playFieldDisabled(license, off)).toBe(true);
    expect(playFieldDisabled(helper, off)).toBe(true);
    expect(values.google_play_license_compat).toBe(true);
    expect(overlayFields(fields, values)).toEqual(fields);
    expect(fieldMeta(helper).label).toBe('强制游戏认可“已授权”');
    expect(fieldMeta(license).label).toBe('Play 授权结果');
  });
});
describe('device preset row', () => {
  it('shows the names the host sends, and the id for an unnamed preset', () => {
    const preset = { ...field('device_preset', 'gt-i9300', ['gt-i9300', 'nexus-7-2012']), choice_labels: { 'gt-i9300': 'Galaxy S3 (GT-I9300)' } };
    expect(displayValue(preset, 'gt-i9300')).toBe('Galaxy S3 (GT-I9300)');
    expect(displayValue(preset, 'nexus-7-2012')).toBe('nexus-7-2012');
  });
  it('suggests the first suitable preset unless a suitable one is in use', () => {
    const tegra = ['tegranote-p1640', 'nexus-7-2012'];
    expect(suggestedPreset(tegra, 'gt-i9300')).toBe('tegranote-p1640');
    expect(suggestedPreset(tegra, 'nexus-7-2012')).toBeNull();
    expect(suggestedPreset([], 'gt-i9300')).toBeNull();
  });
});
describe('setting sections', () => {
  it('gives game pages the global sections in the same order, without the launcher ones', () => {
    expect(gameGroups.map(([key]) => key)).toEqual(['display', 'data', 'input', 'audio', 'device', 'google', 'performance', 'network', 'developer']);
    expect(groups.map(([key]) => key).filter(key => !isLauncherGroup(key))).toEqual(gameGroups.map(([key]) => key));
  });
  it('marks launcher-only fields only where games share the section', () => {
    expect(globalOnlyInSharedGroup({ ...field('audio_device', ''), group: 'audio', scope: 'global' })).toBe(true);
    expect(globalOnlyInSharedGroup({ ...field('theme', 'dark'), group: 'general', scope: 'global' })).toBe(false);
    expect(globalOnlyInSharedGroup({ ...field('volume', 100), group: 'audio', scope: 'shared' })).toBe(false);
  });
});
