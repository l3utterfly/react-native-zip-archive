"""Build the production archive core and cross-check it against Python's ZIP implementation."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile
import zipfile

HERE = Path(__file__).resolve().parent
BUILD = HERE.parent / 'build' / 'tests'


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--large', action='store_true', help='Also stream a file larger than 4 GiB through ZIP64')
    args = parser.parse_args()
    vswhere = Path(os.environ['ProgramFiles(x86)']) / 'Microsoft Visual Studio/Installer/vswhere.exe'
    vs = subprocess.check_output([str(vswhere), '-latest', '-products', '*', '-requires',
                                  'Microsoft.VisualStudio.Component.VC.Tools.x86.x64', '-property', 'installationPath'], text=True).strip()
    cmake = Path(vs) / 'Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin/cmake.exe'
    subprocess.run([str(cmake), '-S', str(HERE), '-B', str(BUILD), '-G', 'Visual Studio 18 2026', '-A', 'x64'], check=True)
    subprocess.run([str(cmake), '--build', str(BUILD), '--config', 'Release', '--parallel', '4'], check=True)
    exe = BUILD / 'Release/zip-archive-test.exe'
    passed = 0

    def run(mode, source, target, *extra, fails=False):
        result = subprocess.run([str(exe), mode, str(source), str(target), *map(str, extra)], capture_output=True, text=True, encoding='utf-8')
        if fails:
            assert result.returncode != 0, 'Expected failure'
        else:
            assert result.returncode == 0, result.stderr
            assert 'OK progress_events=' in result.stdout
        return result

    def named(result):
        # Entry names the engine reported through progress (the driver prints each once).
        return {line[6:] for line in result.stdout.splitlines() if line.startswith('ENTRY ')}

    def ok(name):
        nonlocal passed
        passed += 1
        print(f'PASS {name}', flush=True)

    with tempfile.TemporaryDirectory(prefix='layla-zip-tests-', dir=BUILD) as temp:
        root = Path(temp)
        source = root / 'source-测试-é'
        (source / 'nested/empty').mkdir(parents=True)
        files = {'database.json': b'{"chats":[]}', 'nested/你好.txt': 'Hello 世界'.encode(),
                 'zero': b'', 'model.bin': os.urandom(2 * 1024 * 1024)}
        for name, data in files.items():
            (source / name).write_bytes(data)
        for level in (-1, 0, 1, 9):
            archive = root / f'backup-{level}.zip'
            zipped = run('zip', source, archive, level)
            assert set(files) <= named(zipped), named(zipped)
            with zipfile.ZipFile(archive) as z:
                assert z.testzip() is None
                assert set(z.namelist()) == set(files) | {'nested/', 'nested/empty/'}
                for name, data in files.items():
                    assert z.read(name) == data
                assert z.getinfo('model.bin').compress_type == (zipfile.ZIP_STORED if level == 0 else zipfile.ZIP_DEFLATED)
            destination = root / f'restored-{level}'
            unzipped = run('unzip', archive, destination)
            assert set(files) | {'nested/', 'nested/empty/'} <= named(unzipped), named(unzipped)
            for name, data in files.items():
                assert (destination / name).read_bytes() == data
            assert (destination / 'nested/empty').is_dir()
            ok(f'roundtrip, external reader, folder layout, UTF-8, progress and entry names (level {level})')

        external = root / 'external.zip'
        with zipfile.ZipFile(external, 'w', zipfile.ZIP_DEFLATED) as z:
            for name, data in files.items():
                z.writestr(name, data)
            z.writestr('empty/', b'')
        destination = root / 'external-out'
        destination.mkdir()
        (destination / 'database.json').write_text('old')
        (destination / 'unrelated').write_text('keep')
        run('unzip', external, destination)
        assert (destination / 'unrelated').read_text() == 'keep'
        for name, data in files.items():
            assert (destination / name).read_bytes() == data
        ok('external ZIP, overwrite and merge into existing directory')

        empty = root / 'empty-source'
        empty.mkdir()
        run('zip', empty, root / 'empty.zip')
        with zipfile.ZipFile(root / 'empty.zip') as z:
            assert not z.namelist()
        run('unzip', root / 'empty.zip', root / 'empty-out')
        ok('empty archive')

        long_source = root / 'long-source'
        long_name = '/'.join(['nested-' + 'a' * 45] * 6) + '/长文件.txt'
        (long_source / long_name).parent.mkdir(parents=True)
        (long_source / long_name).write_bytes(b'long path')
        run('zip', long_source, root / 'long.zip')
        run('unzip', root / 'long.zip', root / 'long-out')
        assert (root / 'long-out' / long_name).read_bytes() == b'long path'
        ok('paths longer than MAX_PATH')

        for name in ('../escape', '..\\escape', '/absolute', 'C:/drive', 'x:stream', 'CON.txt',
                     'LPT1', 'COM¹.txt', 'dir/../escape', 'trailing.', 'trailing ', 'a//b'):
            bad = root / 'bad.zip'
            with zipfile.ZipFile(bad, 'w') as z:
                z.writestr('safe.txt', b'must not be written before validation')
                z.writestr(name, b'bad')
            out = root / 'bad-out'
            run('unzip', bad, out, fails=True)
            assert not out.exists()
        ok('path traversal, absolute paths, ADS, reserved names and ambiguous names rejected before writes')

        for names in [('File', 'file'), ('same', 'same'), ('parent', 'parent/child')]:
            with zipfile.ZipFile(root / 'collision.zip', 'w') as z:
                for name in names:
                    z.writestr(name, b'data')
            run('unzip', root / 'collision.zip', root / 'collision-out', fails=True)
            assert not (root / 'collision-out').exists()
        ok('case collisions, duplicate entries and file/directory collisions')

        with zipfile.ZipFile(root / 'link.zip', 'w') as z:
            link = zipfile.ZipInfo('symlink')
            link.create_system = 3
            link.external_attr = 0o120777 << 16
            z.writestr(link, '../outside')
        run('unzip', root / 'link.zip', root / 'link-out', fails=True)
        ok('archive symlinks rejected')

        outside = root / 'outside'
        outside.mkdir()
        junction = source / 'junction'
        # Native Windows junction, no Developer Mode/admin symlink privilege needed.
        subprocess.run(['cmd.exe', '/c', 'mklink', '/J', str(junction), str(outside)], check=True, capture_output=True)
        try:
            run('zip', source, root / 'junction.zip', fails=True)
            run('unzip', external, junction, fails=True)
            assert not list(outside.iterdir())
        finally:
            os.rmdir(junction)
        ok('filesystem junctions rejected for input and output')

        # Merging into a populated folder checks the disk; a new or empty one skips it.
        populated = root / 'populated-out'
        (populated / 'keep').mkdir(parents=True)
        nested_link = populated / 'nested'
        subprocess.run(['cmd.exe', '/c', 'mklink', '/J', str(nested_link), str(outside)], check=True, capture_output=True)
        try:
            run('unzip', external, populated, fails=True)
            assert not list(outside.iterdir())
        finally:
            os.rmdir(nested_link)
        (populated / 'nested').write_bytes(b'a file where the archive has a folder')
        run('unzip', external, populated, fails=True)
        (populated / 'nested').unlink()
        (populated / 'zero').mkdir()
        run('unzip', external, populated, fails=True)
        (populated / 'zero').rmdir()
        assert not list(populated.rglob('.layla-zip-*'))
        run('unzip', external, populated)
        for name, data in files.items():
            assert (populated / name).read_bytes() == data
        run('unzip', external, str(root / 'slash-out') + '\\')
        assert (root / 'slash-out' / 'nested/你好.txt').read_bytes() == files['nested/你好.txt']
        ok('populated destination: nested junction, file/folder conflicts; trailing separator')

        corrupt = root / 'corrupt.zip'
        with zipfile.ZipFile(corrupt, 'w', zipfile.ZIP_STORED) as z:
            z.writestr('database.json', b'original')
        data = bytearray(corrupt.read_bytes())
        data[data.index(b'original')] ^= 1
        corrupt.write_bytes(data)
        before = (destination / 'database.json').read_bytes()
        run('unzip', corrupt, destination, fails=True)
        assert (destination / 'database.json').read_bytes() == before
        assert not list(destination.rglob('.layla-zip-*'))
        # A new file is written in place; a failed one must not stay behind under its real name.
        run('unzip', corrupt, root / 'crc-fresh-out', fails=True)
        assert not (root / 'crc-fresh-out' / 'database.json').exists()
        ok('CRC failure preserves existing file and cleans temporary or in-place output')

        corrupt.write_bytes(external.read_bytes()[:-30])
        run('unzip', corrupt, root / 'truncated-out', fails=True)
        run('unzip', root / 'missing.zip', root / 'missing-out', fails=True)
        run('zip', source, source / 'self.zip', fails=True)
        run('zip', source, root / 'invalid-level.zip', 10, fails=True)
        ok('truncated/missing archives, recursive output and invalid compression rejected')

        run('cancel', external, root / 'cancel-out', fails=True)
        assert not list((root / 'cancel-out').rglob('.layla-zip-*'))
        original_archive = root / 'existing.zip'
        original_archive.write_bytes(b'original archive')
        run('cancelzip', source, original_archive, fails=True)
        assert original_archive.read_bytes() == b'original archive'
        assert not list(root.glob('.layla-zip-*'))
        ok('cancellation cleans partial entry/archive and preserves existing archive')

        # zipSources: the backup layout streamed from several roots without staging copies.
        def manifest(path, rows):
            # rows: (source path | None, archive name, recursive, suffixes | None)
            path.write_text(''.join(
                f"{'-' if s is None else s}\t{n}\t{1 if r else 0}\t{'-' if x is None else ','.join(x)}\n"
                for s, n, r, x in rows), encoding='utf-8')
            return path

        tree = root / 'sources-测试'
        deep = '/'.join(['node_modules/pkg-' + 'b' * 40] * 5) + '/index.js'
        inputs = {
            'data/database.json': b'{"chats":[]}', 'data/user.json': b'{}',
            'agents/agent.json': b'{"a":1}', 'agents/model.bin': b'skip', 'agents/sub/state.json': b'skip',
            'refs/My%20book.pdf': b'pdf', 'refs/sub/state.json': b'skip',
            'workspaces/1/' + deep: b'module.exports = 1', 'workspaces/1/雪.txt': '雪'.encode(),
            'apps/my-app/index.html': b'<html>', 'single.txt': b'single',
        }
        for name, data in inputs.items():
            (tree / name).parent.mkdir(parents=True, exist_ok=True)
            (tree / name).write_bytes(data)
        (tree / 'workspaces/1/empty').mkdir()
        outside = root / 'sources-outside'
        (outside / 'inner').mkdir(parents=True)
        (outside / 'inner/linked.txt').write_bytes(b'through a junction')
        subprocess.run(['cmd.exe', '/c', 'mklink', '/J', str(tree / 'workspaces/1/linked'), str(outside)], check=True, capture_output=True)
        rows = [(tree / 'data', '', True, None),
                (tree / 'agents', 'app-data/agents', False, ['.json']),
                (tree / 'refs', 'app-data/references', False, None),
                (tree / 'workspaces', 'app-data/workspaces', True, None),
                (tree / 'apps/my-app', 'app-data/my-app', True, None),
                (None, 'models', True, None),
                (tree / 'single.txt', 'extra/one.txt', True, None)]
        expected = {
            'database.json': b'{"chats":[]}', 'user.json': b'{}', 'app-data/agents/agent.json': b'{"a":1}',
            'app-data/references/My%20book.pdf': b'pdf', 'app-data/workspaces/1/' + deep: b'module.exports = 1',
            'app-data/workspaces/1/雪.txt': '雪'.encode(), 'app-data/workspaces/1/linked/inner/linked.txt': b'through a junction',
            'app-data/my-app/index.html': b'<html>', 'extra/one.txt': b'single',
        }
        directories = {'models/', 'app-data/workspaces/1/empty/'}
        for name in expected:
            parts = name.split('/')
            directories |= {'/'.join(parts[:i]) + '/' for i in range(1, len(parts))}
        archive = root / 'sources.zip'
        run('sources', manifest(root / 'sources.txt', rows), archive)
        with zipfile.ZipFile(archive) as z:
            names = z.namelist()
            assert len(names) == len(set(names)), 'duplicate entries'
            assert set(names) == set(expected) | directories, set(names) ^ (set(expected) | directories)
            assert z.testzip() is None
            for name, data in expected.items():
                assert z.read(name) == data
            # Parents precede children, so streaming extractors can create them in order.
            for index, name in enumerate(names):
                parent = name.rstrip('/').rpartition('/')[0]
                assert not parent or names.index(parent + '/') < index, name
        run('unzip', archive, root / 'sources-out')
        assert (root / 'sources-out' / 'app-data/workspaces/1' / deep).read_bytes() == b'module.exports = 1'
        assert (root / 'sources-out/models').is_dir() and (root / 'sources-out/app-data/workspaces/1/empty').is_dir()
        ok('zipSources layout, filters, implied parents, junctions followed, paths longer than MAX_PATH')

        loop = tree / 'workspaces/1/loop'
        subprocess.run(['cmd.exe', '/c', 'mklink', '/J', str(loop), str(tree / 'workspaces')], check=True, capture_output=True)
        try:
            assert 'loop' in run('sources', manifest(root / 'loop.txt', rows), root / 'loop.zip', fails=True).stderr.lower()
        finally:
            os.rmdir(loop)
        for bad_rows in ([(tree / 'single.txt', 'a.txt', True, None), (tree / 'single.txt', 'A.TXT', True, None)],
                         [(tree / 'single.txt', 'models', True, None), (None, 'models', True, None)],
                         [(tree / 'missing', 'missing', True, None)],
                         [(tree / 'single.txt', '../escape', True, None)],
                         [(tree / 'single.txt', '/absolute', True, None)],
                         [(None, '', True, None)],
                         [(tree, 'all', True, None)]):
            target = tree / 'inside.zip' if bad_rows[0][0] == tree else root / 'bad-sources.zip'
            run('sources', manifest(root / 'bad.txt', bad_rows), target, fails=True)
            assert not target.exists()
        assert not list(root.glob('.layla-zip-*')) and not list(tree.glob('.layla-zip-*'))
        ok('zipSources rejects link loops, duplicates, file/directory clashes, missing sources, unsafe names, output inside a source')

        many = root / 'many'
        for i in range(10000):
            folder = many / f'node_modules/pkg-{i // 100:03}/lib'
            if i % 100 == 0:
                folder.mkdir(parents=True)
            (folder / f'module-{i % 100:02}.js').write_text(f'module.exports = {i};')
        import time
        started = time.perf_counter()
        run('sources', manifest(root / 'many.txt', [(many, 'app-data/workspaces/1', True, None)]), root / 'many.zip')
        elapsed = time.perf_counter() - started
        with zipfile.ZipFile(root / 'many.zip') as z:
            assert sum(1 for name in z.namelist() if not name.endswith('/')) == 10000
        ok(f'zipSources streams 10,000 small files ({elapsed:.2f} s)')

        if args.large:
            large = root / 'large'
            large.mkdir()
            size = 4 * 1024**3 + 123
            with (large / 'weights.bin').open('wb') as file:
                file.seek(size - 1)
                file.write(b'X')
            run('zip', large, root / 'large.zip', 1)
            with zipfile.ZipFile(root / 'large.zip') as z:
                assert z.getinfo('weights.bin').file_size == size
                assert z.testzip() is None
            run('unzip', root / 'large.zip', root / 'large-out')
            output = root / 'large-out/weights.bin'
            assert output.stat().st_size == size
            with output.open('rb') as file:
                file.seek(size - 1)
                assert file.read() == b'X'
            ok('ZIP64 >4 GiB file, native roundtrip and independent CRC validation')
    print(f'{passed} checks passed')


if __name__ == '__main__':
    main()
