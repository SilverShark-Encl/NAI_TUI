#!/usr/bin/env python3
"""Make a source-only Linux test release with pristine, pinned FTXUI."""
import argparse
import hashlib
import io
from pathlib import Path
import subprocess
import tarfile
import tempfile

ROOT = Path(__file__).resolve().parent.parent
REV = '5cfed50702f52d51c1b189b5f97f8beaf5eaa2a6'
NAME = 'nai-tui-1.0.0-linux-source.tar.gz'
PROJECT_FILES = (
    '.clang-format', '.gitignore', 'CMakeLists.txt', 'cmake', 'include', 'src',
    'tests', 'tools', 'release', 'README.md', 'DEVELOPMENT.md', 'TERMINALS.md', 'BUILD_INFO.md',
    'config.official.example.json', 'config.third-party.example.json',
    'LICENSE', 'BUILDING.md', 'DISCLAIMER.md', 'THIRD_PARTY_NOTICES.md', 'licenses', '使用说明.md', 'SEEDVR2.md', '目录结构.md', '迁移部署.md',
)
SOURCE_EXTENSIONS = {'.cpp', '.hpp', '.py', '.cmake', '.md', '.txt', '.json', '.sh'}
PINNED_FILES = {
    'include/ftxui/component/screen_interactive.hpp': 'b4f015ec9afbf615627532d958a2f2b0853d4d0382a1ccdba5a9f8a52ae86371',
    'src/ftxui/component/screen_interactive.cpp': '346dff2f934a785ec6bd8fbeef453d0ef6598866a2d14dbd24102eebd1049b00',
}


def files(root):
    for path in sorted(root.rglob('*')):
        if path.is_file() and not path.is_symlink():
            yield path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--ftxui', type=Path, default=ROOT / 'build/_deps/ftxui-src',
                        help='FTXUI Git checkout from which to export the exact pinned revision')
    parser.add_argument('--output', type=Path, default=ROOT / 'dist' / NAME)
    args = parser.parse_args()
    output = args.output.resolve()
    output.parent.mkdir(parents=True, exist_ok=True)
    if args.ftxui.joinpath('.git').exists():
        dep_tar = subprocess.check_output(['git', '-C', str(args.ftxui), 'archive', REV])
        with tarfile.open(fileobj=io.BytesIO(dep_tar)) as source:
            vendor = {m.name: source.extractfile(m).read() for m in source.getmembers() if m.isfile()}
    else:
        source = ROOT / 'vendor/ftxui'
        vendor = {p.relative_to(source).as_posix(): p.read_bytes() for p in files(source)}
    for path, expected in PINNED_FILES.items():
        if hashlib.sha256(vendor.get(path, b'')).hexdigest() != expected:
            raise SystemExit(f'FTXUI is not pristine at {path}; use --ftxui with the pinned Git checkout.')
    for name in ('CMakeLists.txt', 'LICENSE'):
        if name not in vendor:
            raise SystemExit(f'FTXUI source is incomplete: missing {name}')

    def add(tar, path, payload):
        if Path(path).is_absolute() or '..' in Path(path).parts:
            raise ValueError(f'invalid archive member: {path}')
        info = tarfile.TarInfo('nai-tui/' + path)
        info.mode = 0o644
        info.size = len(payload)
        tar.addfile(info, io.BytesIO(payload))

    with tempfile.NamedTemporaryFile(dir=output.parent, delete=False) as temp:
        temporary = Path(temp.name)
    try:
        with tarfile.open(temporary, 'w:gz') as tar:
            for item in PROJECT_FILES:
                path = ROOT / item
                if path.is_symlink() or not path.exists():
                    raise ValueError(f'missing or linked project path: {path}')
                if path.is_file():
                    add(tar, item, path.read_bytes())
                else:
                    for source in files(path):
                        if source.suffix in SOURCE_EXTENSIONS:
                            add(tar, source.relative_to(ROOT).as_posix(), source.read_bytes())
            for name, data in sorted(vendor.items()):
                add(tar, 'vendor/ftxui/' + name, data)
        temporary.chmod(0o644)
        temporary.replace(output)
    finally:
        temporary.unlink(missing_ok=True)
    digest = hashlib.sha256(output.read_bytes()).hexdigest()
    check = output.with_name(output.name + '.sha256')
    check.write_text(f'{digest}  {output.name}\n', encoding='ascii')
    print(f'{output} ({output.stat().st_size:,} bytes)\nSHA-256: {digest}')


if __name__ == '__main__':
    main()
