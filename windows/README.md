# ZIP archives on Windows

The Windows platform of this fork, beside `android/` and `ios/`: a React Native Windows module
(`ZipArchiveWindows/`) that registers as `RNZipArchive`, the name the package's JavaScript wrapper
looks up, so that wrapper and every import stay unchanged. Everything Windows-only lives in this
folder: the engine (`cpp/`), the vendored ZIP libraries (`thirdparty/`), the native tests
(`tests/`) and the in-app smoke runner (`smoke.mjs`, whose page is `src/WindowsSmoke.tsx` because
Metro only reads a linked package's `src/`).

An app lists the package in the `package.json` of its Windows project (Layla:
`"react-native-zip-archive": "file:../modules/react-native-zip-archive"` in `windows/package.json`).
After installing, run `npx react-native autolink-windows --no-telemetry` and rebuild. The package
provider must appear in `AutolinkedNativeModules.g.cpp`.

## Supported contract

- `zipFolder(source, target, compressionLevel)`: directory contents at ZIP root, including
  empty directories; -1 (default) or 0..9 compression; resolves with the supplied target path.
- `zipSources(sources, target, compressionLevel)`: Layla's addition to the shared JS API
  ([fork API and release notes](../../../patches/react-native-zip-archive.md)).
  Streams several files/directories into one archive without staging copies: implied, de-duplicated
  parent directories; duplicate or case-colliding files reject; per-source `recursive` and file-name
  `suffixes` filters. Unlike `zipFolder`, it follows symbolic links and junctions (as the RNFS copy
  it replaced did) and rejects a directory link back to one of its ancestors. Enumeration is one
  `FindFirstFileEx` pass per directory, opening only links, so `node_modules`-sized trees stay cheap.
- `unzip(source, target, charset)`: store/deflate and ZIP64, UTF-8 filenames, creates missing
  directories, merges into existing directories and replaces matching files. Resolves with target.
- `zipArchiveProgressEvent` on `RCTDeviceEventEmitter`:
  `{progress: 0..1, filePath, archive, entry, scanning, entries}`. `filePath` and `archive` are
  the original source archive for unzip and destination archive for zip, preserving the JS
  spelling for DownloadManagerService's exact matching. `entry` is the `/`-separated name being
  written or extracted; while `scanning` (walking the sources, or reading and checking the
  archive's directory) it is the entry just found and `entries` counts them. The engine reports
  every chunk and entry (`layla::archive::Update`); the bridge sends at most one event per
  100 ms, plus the first, the switch from scanning and completion. `addListener`/`removeListeners` support the upstream NativeEventEmitter.
- The upstream JS wrapper strips `file://` and exposes `zip`, `unzip`, `subscribe` and constants.
- Array-based zip, password operations, encryption detection, size queries, asset extraction,
  and non-UTF-8 charset requests reject with `ERR_UNSUPPORTED`. Shared Layla code does not use them.

## Implementation

The React-free `cpp/ArchiveEngine` streams 256 KiB chunks using pinned minizip-ng/zlib C sources
compiled directly into the RNW DLL. ZIP64 handles files/archives over 4 GiB. Memory scales with
entry metadata, not payload size. No subprocess or external ZIP executable is required.

The module serializes operations on one worker thread. Reload cancels pending work and the
current operation at its next chunk/enumeration check. Native promises and progress cross the
bridgeless `ReactContext.CallInvoker`; callbacks from an obsolete module instance are dropped.

Before extraction writes anything, it checks all names for traversal, absolute/drive paths,
alternate data streams, Windows reserved names, case collisions, duplicates and file/directory
conflicts. Archive symlinks and filesystem reparse points are rejected (`zipSources` inputs excepted, see above). UTF-8 is explicitly decoded;
Win32 extended paths support long names. A file that replaces an existing one is extracted to a
unique temporary sibling and renamed after CRC/length validation; a new file is written in place
with `CREATE_NEW` and deleted if validation fails. Link and conflict checks inspect each folder
once, and a new or empty destination skips the disk during planning: under an antivirus filter,
per-entry checks had made a 64k-entry `node_modules` backup take minutes to extract (now ~30 s). ZIP exports likewise replace the destination only when closed
successfully. Failure removes temporary files and preserves an existing destination file/archive.

Extraction as a whole is not transactional: files already completed can remain after a later entry
fails. Backup restore already extracts into an isolated workspace before importing sections. The
engine does not defend against another process concurrently changing the destination directory
tree, nor impose a small expanded-size cap (model archives can be many GiB).

## Validation

From the repository root:

```powershell
python modules/react-native-zip-archive/windows/tests/run.py
python modules/react-native-zip-archive/windows/tests/run.py --large
node modules/react-native-zip-archive/windows/smoke.mjs
```

Native tests build the same core and sources with VS 2026. Python's independent ZIP implementation
checks exports and supplies imports. The suite covers root layout, store/deflate/compression levels,
UTF-8, empty files/directories/archives, merge/overwrite, CRC/truncation, unsafe names, collisions,
symlinks/junctions, paths longer than MAX_PATH, cancellation and progress, plus zipSources layout,
filters, link following and loops, duplicates and a 10,000-file tree. `--large` adds a real file exceeding 4 GiB, requiring
about 9 GiB free disk space. The regular suite is also registered in `scripts/test-all.mjs`.

The smoke runner needs the rebuilt app connected to Metro on 8083. It temporarily swaps the
development entry and restores it in `finally`; do not run alongside edits to `index.windows.js`.
It checks the unchanged public JS API, file URI normalization, native event delivery, concurrent
requests, Unicode paths, output layout, and rejection codes in Hermes. It uses disposable cache
files and does not restore user data. Mobile-device backup interchange is a separate manual check.

Verified on Windows x64: native suite, the >4 GiB ZIP64 case, Debug app build/deployment, and
all four in-app smoke groups passed. The normal app entry was restored after the smoke test.
An app still running from the AppX layout can lock Layla.exe during deployment; close it and
rerun `run-windows --no-build`. After restarting Metro, relaunch the app if `/reload` reports
no connected apps even though the inspector lists a connection.
