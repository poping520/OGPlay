import { describe, expect, it } from 'vitest';
import { gameDataPlace, gameDataWarnings, takesGameData, type GameDataCandidate } from './game-data';

const candidate = (value: Partial<GameDataCandidate> = {}): GameDataCandidate => ({
  archive: '', root: 'data/data/org.game', package: 'org.game', files: 1, bytes: 1, entries: [], entry_count: 0, identity: false, version_code: null, ...value,
});
describe('game data to import', () => {
  const game = { package: 'org.game', version_code: 2 };
  it('asks for an explicit yes only over another package', () => {
    expect(gameDataWarnings(candidate(), game)).toEqual([]);
    expect(gameDataWarnings(candidate({ package: null }), game)).toEqual([]);
    expect(gameDataWarnings(candidate({ version_code: 2 }), game)).toEqual([]);
    expect(gameDataWarnings(candidate({ version_code: 1 }), game).map(item => item.confirm)).toEqual([false]);
    expect(gameDataWarnings(candidate({ package: 'org.other', version_code: 1 }), game).map(item => item.confirm)).toEqual([true, false]);
  });
  it('names the backup and the directory it was found in', () => {
    expect(gameDataPlace(candidate({ archive: 'TitaniumBackup/a.tar.gz' }))).toBe('TitaniumBackup/a.tar.gz › data/data/org.game');
    expect(gameDataPlace(candidate({ root: '' }))).toBe('');
  });
  it('is taken along with a game unless there is data it would replace', () => {
    expect(takesGameData({ saves_kept: false }, false)).toBe(true);
    expect(takesGameData({ saves_kept: true }, false)).toBe(false);
    expect(takesGameData({}, true)).toBe(false);
  });
});
