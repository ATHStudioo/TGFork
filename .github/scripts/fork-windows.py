import hashlib
import os
from pathlib import Path
import subprocess
import sys


WORKSPACE = Path.cwd()
REPO = WORKSPACE / 'tdesktop'
LIBS = WORKSPACE / 'Libraries' / 'win64'
TOOLS = WORKSPACE / 'ThirdParty'
LOCAL = LIBS / 'local'
TEMP = Path(os.environ['RUNNER_TEMP'])
BUILD = REPO / 'Telegram' / 'build'
FILE_TYPES = {'.lib', '.a', '.exe', '.dll', '.h', '.hpp', '.inc', '.cmake', '.pc'}


def files(directory, include_empty=False):
    for parent, folders, names in os.walk(directory):
        if '.git' in folders:
            folders.remove('.git')
        if include_empty and not folders and not names:
            yield Path(parent)
        for name in names:
            if name != '.git':
                yield Path(parent) / name


def digest(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').digest()


def library_file(path):
    parts = path.relative_to(LIBS).parts
    return (
        path.suffix.lower() in FILE_TYPES
        or 'include' in parts
        or any(part.startswith('objects-') for part in parts)
        or parts[-3:-1] == ('src', 'wallet_engine')
    )


def main():
    sys.path.insert(0, str(BUILD))
    import qt_version

    if not qt_version.resolve('x64'):
        raise RuntimeError('No Qt recipe for Windows x64')
    qt = os.environ['QT']
    group = os.environ['DEPENDENCY_GROUP']
    stages = os.environ['PREPARE_STAGES'].format(qt=qt).split()
    if not stages:
        raise RuntimeError(f'No dependency stages in {group}')

    local_before = {path: digest(path) for path in files(LOCAL)}
    subprocess.run(['git', 'config', '--global', 'core.longpaths', 'true'], check=True)
    subprocess.run([
        sys.executable, str(BUILD / 'prepare' / 'prepare.py'),
        'skip-release', 'silent', *stages,
    ], check=True)

    if 'msys64' in stages:
        for relative in ('tmp', 'dev/shm', 'dev/mqueue'):
            (TOOLS / 'msys64' / relative).mkdir(parents=True, exist_ok=True)

    paths = []
    for stage in stages:
        if stage == 'rust':
            continue
        if (TOOLS / stage).is_dir():
            paths.extend(files(TOOLS / stage, include_empty=True))
        elif (LIBS / stage).is_dir():
            outputs = files(LIBS / stage)
            if stage in {'gas-preprocessor', 'nv-codec-headers', 'patches', 'qt6_windows7'}:
                paths.extend(outputs)
            else:
                paths.extend(path for path in outputs if library_file(path))
        else:
            raise RuntimeError(f'Missing output directory for {stage}')

    if f'qt_{qt}' in stages:
        qt_install = LIBS / f'Qt-{qt}'
        if not (qt_install / 'lib' / 'cmake' / 'Qt6' / 'Qt6Config.cmake').is_file():
            raise RuntimeError('Qt installation is incomplete')
        paths.extend(path for path in files(qt_install) if path.suffix.lower() != '.pdb')

    paths.extend(path for path in files(LOCAL) if local_before.get(path) != digest(path))
    if not paths:
        raise RuntimeError(f'No outputs to pack for {group}')
    manifest = TEMP / f'deps-{group}.txt'
    manifest.write_text(
        ''.join(f'{path.relative_to(WORKSPACE).as_posix()}\n' for path in sorted(set(paths))),
        encoding='utf-8',
        newline='\n',
    )
    subprocess.run([
        'tar.exe', '-czf', str(TEMP / f'deps-{group}.tar.gz'),
        '-T', str(manifest),
    ], check=True)


if __name__ == '__main__':
    main()
