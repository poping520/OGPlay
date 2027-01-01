import { expect, it } from 'vitest';
import { changeSetting, gameSettingsError, inheritAllSettings, inheritSetting } from './game-settings';
import { isDirty, type SettingField } from './settings';
const fields: SettingField[] = [
  { key: 'supersample', initial: 1, min: 1, max: 4 },
  { key: 'mcp_enabled', initial: false }, { key: 'mcp_manual_step', initial: false },
].map(field => ({ choices: [], directory: false, hidden: false, group: '', unit: '', reserved: '', scope: 'shared' as const, min: 0, max: 0, ...field }));
const saved = { fields, inherited: { supersample: 2, mcp_enabled: false, mcp_manual_step: false } };
it('uses inherited values for validation without persisting inherited keys', () => {
  expect(gameSettingsError(saved, {})).toBeNull();
  expect(gameSettingsError(saved, { supersample: 4 })).toBeNull();
  expect(gameSettingsError(saved, { supersample: 5 })).not.toBeNull();
  expect(gameSettingsError(saved, { unexpected: true })).not.toBeNull();
});
it('removes overrides while preserving false and zero for unrelated fields', () => {
  const draft = { supersample: 3, mute: false, volume: 0 };
  expect(inheritSetting(draft, 'supersample')).toEqual({ mute: false, volume: 0 });
  expect(draft.supersample).toBe(3);
  expect(isDirty({}, { mcp_enabled: false })).toBe(true);
  expect(isDirty({}, inheritSetting({ supersample: 3 }, 'supersample'))).toBe(false);
});
it('drops an override edited back to the inherited value, except for the data pack', () => {
  const inherited = { supersample: 2, mute: false, external_guest_dir: '/sdcard' };
  expect(changeSetting({ values: {}, inherited }, 'supersample', 3)).toEqual({ supersample: 3 });
  expect(changeSetting({ values: { supersample: 3, mute: true }, inherited }, 'supersample', 2)).toEqual({ mute: true });
  expect(changeSetting({ values: { mute: true }, inherited }, 'mute', false)).toEqual({});
  expect(changeSetting({ values: {}, inherited }, 'external_guest_dir', '/sdcard')).toEqual({ external_guest_dir: '/sdcard' });
});
it('keeps the data pack when inheriting everything else', () => {
  expect(inheritAllSettings({ supersample: 3, external_dir: '/pack', external_guest_dir: '/sdcard/g' }))
    .toEqual({ external_dir: '/pack', external_guest_dir: '/sdcard/g' });
});
it('requires MCP for manual stepping using merged effective values', () => {
  expect(gameSettingsError(saved, { mcp_manual_step: true })).not.toBeNull();
  expect(gameSettingsError(saved, { mcp_manual_step: true, mcp_enabled: true })).toBeNull();
});
