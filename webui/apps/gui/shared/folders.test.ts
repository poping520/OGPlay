import { describe, expect, it } from 'vitest';
import { relativePath, shortPath } from './folders';

describe('folder rows', () => {
  it('shortens a home path and keeps any other path whole', () => {
    expect(shortPath('/Users/someone/Library/Application Support/OGPlay/library/x')).toBe('~/Library/Application Support/OGPlay/library/x');
    expect(shortPath('/home/someone/.local/share/OGPlay')).toBe('~/.local/share/OGPlay');
    expect(shortPath('C:\\Users\\someone\\AppData\\Roaming\\OGPlay')).toBe('~\\AppData\\Roaming\\OGPlay');
    expect(shortPath('/Volumes/Games/OGPlay')).toBe('/Volumes/Games/OGPlay');
  });
  it('names a place inside the game folder relative to it', () => {
    expect(relativePath('/a/library/game', '/a/library/game/storage')).toBe('storage');
    expect(relativePath('C:\\x\\game', 'C:\\x\\game\\settings.toml')).toBe('settings.toml');
    expect(relativePath('/a/library/game', '/a/library/game-2/storage')).toBe('/a/library/game-2/storage');
  });
});
