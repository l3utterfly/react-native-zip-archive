// Run from a Layla checkout (this fork is its modules/react-native-zip-archive submodule).
// Requires the installed Windows app connected to Metro on port 8083.
// Always restore the real entry, including on failure; do not run alongside edits
// to index.windows.js. This only swaps the development bundle, not the native app.
import fs from 'node:fs/promises';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
const directory = path.dirname(fileURLToPath(import.meta.url));
const entry = path.resolve(directory, '../../../windows/index.windows.js');
const original = await fs.readFile(entry);
const replacement =
  "import './installExpoGlobal';\nimport {AppRegistry} from 'react-native';\nimport Smoke from 'react-native-zip-archive/src/WindowsSmoke';\nAppRegistry.registerComponent('Layla', () => Smoke);\n";
const delay = (ms) => new Promise((resolve) => setTimeout(resolve, ms));
let socket;
let succeeded = false;
try {
  if (!(await (await fetch('http://localhost:8083/json/list')).json()).length)
    throw Error('Launch the Windows app first');
  await fs.writeFile(entry, replacement);
  // Give Metro's file watcher time to invalidate the entry before requesting a
  // reload; otherwise a failed app can receive its cached production entry.
  let bundled = false;
  for (let attempt = 0; attempt < 10; attempt++) {
    await delay(1000);
    const response = await fetch(
      'http://localhost:8083/index.windows.bundle?platform=windows&dev=true&minify=false',
    );
    const bundle = await response.text();
    if (!response.ok) throw Error(bundle.slice(0, 1000));
    if (bundle.includes('react-native-zip-archive/src/WindowsSmoke.tsx')) {
      bundled = true;
      break;
    }
  }
  if (!bundled) throw Error('Metro did not pick up the smoke entry');
  await fetch('http://localhost:8083/reload', { method: 'POST' });
  const deadline = Date.now() + 45000;
  while (Date.now() < deadline) {
    await delay(1000);
    const pages = await (await fetch('http://localhost:8083/json/list')).json();
    if (!pages.length) continue;
    socket = new WebSocket(pages[0].webSocketDebuggerUrl);
    await new Promise((resolve, reject) => {
      socket.onopen = resolve;
      socket.onerror = reject;
    });
    const result = await new Promise((resolve, reject) => {
      const timer = setTimeout(() => reject(Error('Inspector timed out')), 5000);
      socket.onmessage = ({ data }) => {
        const message = JSON.parse(data);
        if (message.id === 1) {
          clearTimeout(timer);
          resolve(message.result?.result?.value);
        }
      };
      socket.send(
        JSON.stringify({
          id: 1,
          method: 'Runtime.evaluate',
          params: {
            expression: 'JSON.stringify(globalThis.__zipArchiveSmoke)',
            returnByValue: true,
          },
        }),
      );
    });
    socket.close();
    socket = undefined;
    if (!result) continue;
    const state = JSON.parse(result);
    if (state.stage !== 'complete') continue;
    console.log(JSON.stringify(state, null, 2));
    if (!state.passed) throw Error('ZIP archive smoke failed');
    succeeded = true;
    break;
  }
  if (!succeeded) throw Error('Timed out waiting for ZIP archive smoke');
} finally {
  socket?.close();
  await fs.writeFile(entry, original);
  await delay(1000);
  await fetch('http://localhost:8083/reload', { method: 'POST' });
}
