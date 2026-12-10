import { useEffect } from 'react';
import { Text } from 'react-native';
import * as RNFS from '@dr.pogodin/react-native-fs';
import { BEST_SPEED, zip, unzip, subscribe, zipWithPassword } from 'react-native-zip-archive';

const state = { stage: 'running', passed: false, checks: [] as string[], error: '' };
(globalThis as any).__zipArchiveSmoke = state;

export default function Smoke() {
  useEffect(() => {
    void (async () => {
      const root = `${RNFS.CachesDirectoryPath}/zip-smoke-${Date.now()}-测试`;
      const events: { progress: number; filePath: string }[] = [];
      let listener: ReturnType<typeof subscribe> | undefined;
      try {
        await RNFS.mkdir(`${root}/input/nested/empty`);
        await RNFS.writeFile(`${root}/input/database.json`, '{"chats":[]}', 'utf8');
        await RNFS.writeFile(`${root}/input/nested/你好.txt`, 'Hello 世界', 'utf8');
        await RNFS.writeFile(`${root}/input/model.bin`, 'model-data-'.repeat(200000), 'utf8');
        listener = subscribe((event) => events.push(event));
        const first = `${root}/backup.zip`, second = `${root}/second.zip`;
        const results = await Promise.all([
          zip(`file://${root}/input`, `file://${first}`, BEST_SPEED),
          zip(`${root}/input`, second, 0),
        ]);
        if (results[0] !== first || results[1] !== second) throw Error('Wrong zip return path');
        state.checks.push('concurrent folder ZIPs, BEST_SPEED/store and file:// paths');
        const extracted = await unzip(`file://${first}`, `file://${root}/output`);
        if (extracted !== `${root}/output`) throw Error('Wrong unzip return path');
        if ((await RNFS.readFile(`${extracted}/database.json`, 'utf8')) !== '{"chats":[]}') throw Error('Wrong root layout');
        if ((await RNFS.readFile(`${extracted}/nested/你好.txt`, 'utf8')) !== 'Hello 世界') throw Error('Unicode mismatch');
        if (!(await RNFS.stat(`${extracted}/nested/empty`)).isDirectory()) throw Error('Missing empty directory');
        state.checks.push('backup layout, Unicode contents/paths and empty directories');
        await new Promise<void>((resolve) => setTimeout(resolve, 300));
        // first appears for both its zip and unzip operation; second for its zip.
        const firstEvents = events.filter((event) => event.filePath === first);
        const secondEvents = events.filter((event) => event.filePath === second);
        if (firstEvents.filter((event) => event.progress === 0).length !== 2 ||
            firstEvents.filter((event) => event.progress === 1).length !== 2 ||
            !secondEvents.some((event) => event.progress === 0) ||
            !secondEvents.some((event) => event.progress === 1) ||
            events.some((event) => event.progress < 0 || event.progress > 1 || ![first, second].includes(event.filePath)))
          throw Error(`Bad progress events: ${JSON.stringify(events)}`);
        state.checks.push('NativeEventEmitter start/completion events and exact archive paths');
        let missing = false;
        try { await unzip(`${root}/missing.zip`, `${root}/missing-out`); }
        catch (error: any) { missing = error.code === 'RNZipArchiveError'; }
        if (!missing) throw Error('Missing archive did not reject with RNZipArchiveError');
        let unsupported = false;
        try { await zipWithPassword(`${root}/input`, `${root}/encrypted.zip`, 'test'); }
        catch (error: any) { unsupported = error.code === 'ERR_UNSUPPORTED'; }
        if (!unsupported) throw Error('Password API did not reject with ERR_UNSUPPORTED');
        state.checks.push('native errors and unsupported API rejection');
        state.passed = true;
      } catch (error) {
        state.error = String(error);
      } finally {
        listener?.remove();
        await RNFS.unlink(root).catch(() => {});
        state.stage = 'complete';
      }
    })();
  }, []);
  return <Text>Windows ZIP archive smoke test</Text>;
}
