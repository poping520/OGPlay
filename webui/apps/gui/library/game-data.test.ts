import { describe, expect, it } from 'vitest';
import { fromTitanium, gameDataNames, gameDataPlace, gameDataSource, gameDataWarnings, takesGameData, type GameDataCandidate } from './game-data';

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
  it('sums up what it brings: the backup and the names that hold something', () => {
    const item = (name: string, directory: boolean, files: number) => ({ name, directory, files, bytes: files });
    const entries = [item('databases', true, 5), item('files', true, 0), item('pack.info', false, 1)];
    expect(gameDataSource(candidate({ archive: 'TitaniumBackup/a.tar.gz' }))).toBe('a.tar.gz');
    expect(gameDataSource(candidate())).toBe('data/data/org.game');
    expect(gameDataNames(candidate({ entries, entry_count: 3 }))).toEqual({ names: ['databases/', 'pack.info'], more: 0 });
    expect(gameDataNames(candidate({ entries, entry_count: 5 }), 1)).toEqual({ names: ['databases/'], more: 3 });
  });
  it('tells a Titanium Backup by its file name, packed or picked itself', () => {
    const name = 'org.game-20121230-161552.tar.gz';
    expect(fromTitanium(candidate({ archive: `TitaniumBackup/${name}` }))).toBe(true);
    expect(fromTitanium(candidate(), name)).toBe(true);
    expect(fromTitanium(candidate({ archive: 'backup/org.game.tar.gz' }))).toBe(false);
    expect(fromTitanium(candidate(), 'org.game-20121230-161552.zip')).toBe(false);
    expect(fromTitanium(candidate())).toBe(false);
  });
  it('is taken along with a game unless there is data it would replace', () => {
    expect(takesGameData({ saves_kept: false }, false)).toBe(true);
    expect(takesGameData({ saves_kept: true }, false)).toBe(false);
    expect(takesGameData({}, true)).toBe(false);
  });
});
