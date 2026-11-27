#!/usr/bin/env python3
"""Build a clean binary release using a strict allowlist, never the user .Data tree."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tarfile

ROOT = Path(__file__).resolve().parent.parent
NAME = 'nai-tui-1.0.0-linux-x86_64-basic-20261127'

def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build',type=Path,default=ROOT/'build-release')
    parser.add_argument('--tools',type=Path,default=ROOT.parent/'.build-tools/root/usr')
    parser.add_argument('--output',type=Path,default=ROOT.parent/'dist')
    args=parser.parse_args()
    stage=args.build/'stage'/NAME
    if stage.exists():shutil.rmtree(stage)
    system=stage/'.Data/System'; libraries=system/'lib'; binaries=system/'bin'
    for p in [stage/'bin',libraries,binaries,stage/'.Data/data',stage/'licenses']:
        p.mkdir(parents=True,exist_ok=True)
    def copy(source,target):
        shutil.copy2(source,target);target.chmod(0o755 if os.access(source,os.X_OK) else 0o644)
    copy(args.build/'nai-tui',stage/'bin/nai-tui')
    for name in ['libnai_app.so','libnai_core.so','libnai_preview.so','libnai_seedvr2.so']:
        copy(args.build/'modules'/name,system/name)
    copy(args.tools/'bin/chafa',binaries/'chafa.bin')
    copy(args.tools/'lib/w3m/w3mimgdisplay',binaries/'w3mimgdisplay.bin')
    loader=Path('/lib64/ld-linux-x86-64.so.2')
    copy(loader,libraries/loader.name)
    env=dict(os.environ,LD_LIBRARY_PATH=f'{args.build.resolve()}/modules:{args.tools.resolve()}/lib')
    env.pop('LD_PRELOAD',None)
    dependencies={}
    for binary in [stage/'bin/nai-tui',*system.glob('*.so'),*binaries.glob('*.bin'),Path('/usr/lib/imlib2/loaders/png.so')]:
        report=subprocess.check_output(['ldd',str(binary)],env=env,text=True)
        if 'not found' in report:raise RuntimeError(report)
        for line in report.splitlines():
            match=re.search(r'^\s*(\S+)\s+=>\s+(/\S+)',line)
            if match:
                name,path=match.groups()
                if name.startswith('libnai_'):continue
                name=Path(name).name
                dependencies[name]=Path(path)
    for name,path in dependencies.items():copy(path,libraries/name)
    for path in [Path('/usr/lib/libnss_files.so.2'),Path('/usr/lib/libnss_dns.so.2')]:
        if path.exists():copy(path,libraries/path.name)
    plugins=libraries/'imlib2/loaders';plugins.mkdir(parents=True)
    copy(Path('/usr/lib/imlib2/loaders/png.so'),plugins/'png.so')
    patch=args.tools/'bin/patchelf'
    for path in [stage/'bin/nai-tui',*system.glob('*.so'),*binaries.glob('*.bin'),*libraries.glob('*.so*'),plugins/'png.so']:
        if path.name==loader.name:continue
        rpath='$ORIGIN' if path.parent==libraries else '$ORIGIN/lib' if path.parent==system else '$ORIGIN/../lib'
        if path.parent==system:rpath='$ORIGIN:$ORIGIN/lib'
        if path==plugins/'png.so':rpath='$ORIGIN/../..'
        subprocess.run([patch,'--set-rpath',rpath,str(path)],check=True)
        subprocess.run(['strip','--strip-unneeded',str(path)],check=True)
    launcher='''#!/bin/sh
set -eu
APPROOT=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd -P)
unset LD_PRELOAD LD_LIBRARY_PATH
export NAI_APP_ROOT="$APPROOT"
export NAI_CHAFA_PATH="$APPROOT/.Data/System/bin/chafa"
export NAI_W3MIMGDISPLAY="$APPROOT/.Data/System/bin/w3mimgdisplay"
export NAI_CA_BUNDLE="$APPROOT/.Data/System/certs/ca-bundle.crt"
exec "$APPROOT/.Data/System/lib/ld-linux-x86-64.so.2" --library-path "$APPROOT/.Data/System/lib" "$APPROOT/bin/nai-tui" "$@"
'''
    (stage/'nai-tui').write_text(launcher);(stage/'nai-tui').chmod(0o755)
    for name in ['chafa','w3mimgdisplay']:
        text='''#!/bin/sh
set -eu
HELPERDIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd -P)
export IMLIB2_LOADER_PATH="$HELPERDIR/../lib/imlib2/loaders"
exec "$HELPERDIR/../lib/ld-linux-x86-64.so.2" --library-path "$HELPERDIR/../lib" "$HELPERDIR/NAME.bin" "$@"
'''.replace('NAME',name)
        (binaries/name).write_text(text);(binaries/name).chmod(0o755)
    certs=system/'certs';certs.mkdir()
    copy(Path('/etc/ssl/certs/ca-certificates.crt'),certs/'ca-bundle.crt')
    datasets=['tag_catalog.db','zh_dictionary.sqlite','cooccurrence.db']
    for name in datasets:copy(ROOT/'.Data/data'/name,stage/'.Data/data'/name)
    manifest=json.loads((ROOT/'.Data/data/manifest.json').read_text())
    notices='# 离线数据来源\n\n数据库来自固定的公开上游版本，保留原始内容。其许可独立于本程序许可；部分词库的上游许可未明确声明。\n\n'
    for spec in manifest['datasets']:
        notices+=f"- {spec['file']}\n  - SHA-256: `{spec['sha256']}`\n  - 来源: {spec.get('url',spec.get('archive',{}).get('url',''))}\n  - 许可状态: {spec.get('license',{}).get('status','unknown')}\n"
    (stage/'.Data/data/DATA-NOTICES.md').write_text(notices)
    copy(ROOT/'LICENSE',stage/'LICENSE')
    for path in (ROOT/'licenses').glob('*'):
        if path.is_file():copy(path,stage/'licenses'/path.name)
    # Include the installed runtime package notices; no runtime configs are copied.
    owners=set()
    for path in dependencies.values():
        owner=subprocess.run(['pacman','-Qoq',str(path.resolve())],capture_output=True,text=True)
        if owner.returncode==0:owners.update(owner.stdout.split())
    for owner in owners:
        source=Path('/usr/share/licenses')/owner
        if source.is_dir():shutil.copytree(source,stage/'licenses'/owner,symlinks=False,dirs_exist_ok=True)
    for source in (args.tools/'share/licenses').iterdir():
        if source.is_dir() and source.name in {'chafa','w3m','libzip','libavif','libheif','libyuv'}:
            shutil.copytree(source,stage/'licenses'/source.name,dirs_exist_ok=True)
    for name in ['LGPL-2.1-or-later.txt','LGPL-3.0-only.txt','GPL-2.0-only.txt','GPL-3.0-only.txt']:
        path=Path('/usr/share/licenses/qt6-base')/name
        if path.exists():copy(path,stage/'licenses'/name)
    (stage/'licenses/RUNTIME-NOTICES.md').write_text('# Runtime notices\n\nThe release bundles glibc and its ELF loader, libstdc++, OpenSSL, curl, SQLite, PNG/X11 libraries, Chafa and w3mimgdisplay plus their shared dependencies. Original library licenses apply. This package does not replace host system libraries.\n\nLibrary inventory:\n\n'+''.join('- '+name+'\n' for name in sorted(dependencies)))
    shutil.copy2(ROOT/'release/使用说明.md',stage/'使用说明.md')
    (stage/'VERSION').write_text('nai-tui 1.0.0 basic release 2026-11-27\nLinux x86-64-v3 / AVX2; bundled ELF loader and shared runtimes\n')
    # Reject accidental data leakage before producing the archive.
    private=[str(Path.home()).encode(),str(ROOT).encode(),b'.build-tools']
    config=ROOT/'.Data/config.json'
    if config.exists():
        value=json.loads(config.read_text())
        for text in [value.get('token',''),value.get('generation',{}).get('prompt','')]:
            if len(text)>20:private.append(text.encode())
    for path in stage.rglob('*'):
        if not path.is_file():continue
        if path.suffix.lower() in {'.png','.safetensors','.gguf','.pt','.pth','.json'}:
            raise RuntimeError('Disallowed release file: '+str(path.relative_to(stage)))
        data=path.read_bytes()
        if any(secret in data for secret in private):
            raise RuntimeError('Private path/content found: '+str(path.relative_to(stage)))
    hashes=''.join(hashlib.sha256(p.read_bytes()).hexdigest()+'  '+p.relative_to(stage).as_posix()+'\n' for p in sorted(stage.rglob('*')) if p.is_file())
    (stage/'SHA256SUMS').write_text(hashes)
    args.output.mkdir(parents=True,exist_ok=True)
    archive=args.output/(NAME+'.tar.gz')
    def normalize(info):
        info.uid=info.gid=0;info.uname=info.gname='root';info.mtime=0
        return info
    with tarfile.open(archive,'w:gz',compresslevel=6) as tar:
        tar.add(stage,arcname=NAME,filter=normalize)
    digest=hashlib.sha256(archive.read_bytes()).hexdigest()
    archive.with_name(archive.name+'.sha256').write_text(digest+'  '+archive.name+'\n')
    print(str(archive.resolve()),archive.stat().st_size,flush=True)

if __name__=='__main__':main()
