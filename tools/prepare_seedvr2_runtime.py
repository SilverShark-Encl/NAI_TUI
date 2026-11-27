#!/usr/bin/env python3
"""Copy an explicitly selected, working XPU stack into the application directory.

This is an offline installer: no pip install, no download, no links to the source.
"""
import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys


def copy_tree(source, target):
    target.mkdir(parents=True, exist_ok=True)
    subprocess.run(['cp', '-a', '--reflink=auto', str(source) + '/.', str(target)], check=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--from-comfy', type=Path, required=True)
    parser.add_argument('--destination', type=Path,
                        default=Path(__file__).resolve().parent.parent / '.Data/System/Seedvr2')
    args = parser.parse_args()
    source = args.from_comfy.resolve()
    target = args.destination.resolve()
    if source == target or source in target.parents:
        parser.error('Destination must be outside the original installation')
    python = source / '.venv/bin/python'
    base = Path(subprocess.check_output([python, '-c', 'import sys; print(sys.base_prefix)'],
                                       text=True).strip())
    print('Copying standalone Python', flush=True)
    copy_tree(base, target / 'python')
    print('Copying installed packages and XPU libraries', flush=True)
    copy_tree(source / '.venv/lib', target / 'packages/lib')
    print('Copying Intel runtime', flush=True)
    copy_tree(source / 'runtime', target / 'runtime')
    engine = target / 'engine'
    engine.mkdir(exist_ok=True)
    # Keep upstream inference modules intact and attributed; exclude models,
    # credentials, workflows, frontend, user files, queues and server startup.
    directories = ['comfy', 'comfy_api', 'comfy_api_nodes', 'comfy_config',
                   'comfy_execution', 'comfy_extras', 'app', 'utils']
    for name in directories:
        copy_tree(source / 'app' / name, engine / name)
    for name in ['nodes.py', 'folder_paths.py', 'latent_preview.py', 'node_helpers.py',
                 'comfyui_version.py', 'protocol.py', 'LICENSE', 'requirements.txt']:
        shutil.copy2(source / 'app' / name, engine / name)
    copy_tree(source / 'app/custom_nodes/ComfyUI-OmniXPU', engine / 'custom_nodes/ComfyUI-OmniXPU')
    # Discard bytecode compiled against the source paths.
    for parent in [engine, target / 'packages']:
        for cache in parent.rglob('__pycache__'):
            shutil.rmtree(cache)
        for git in parent.rglob('.git'):
            if git.is_dir():
                shutil.rmtree(git)
            else:
                git.unlink()
    # Replace absolute symlinks that pointed into the original installation.
    # External build-only headers may target the copied standalone interpreter.
    unresolved = []
    for parent in [target / 'python', target / 'packages', target / 'runtime', engine]:
        for item in parent.rglob('*'):
            if not item.is_symlink():
                continue
            link = os.readlink(item)
            if not os.path.isabs(link):
                continue
            original = Path(link)
            replacement = None
            for old, new in [(source / '.venv/lib', target / 'packages/lib'),
                             (source / 'runtime', target / 'runtime'), (base, target / 'python')]:
                if original == old or old in original.parents:
                    replacement = new / original.relative_to(old)
                    break
            if replacement is not None:
                item.unlink()
                item.symlink_to(os.path.relpath(replacement, item.parent))
            elif str(source) in link:
                unresolved.append(str(item))
    if unresolved:
        raise RuntimeError('External source links remain: ' + ', '.join(unresolved))
    # The driver path is generated at worker startup to remain relocatable.
    vendors = target / 'runtime/opencl-vendors'
    for icd in vendors.glob('*.icd'):
        icd.write_text(icd.read_text().replace(str(source / 'runtime'), str(target / 'runtime')))
    versions = subprocess.check_output([python, '-c',
        'import importlib.metadata,json; print(json.dumps({d.metadata["Name"]:d.version for d in importlib.metadata.distributions()}))'], text=True)
    manifest = {'python': base.name, 'packages': json.loads(versions),
                'runtime_layout': 'python + packages + runtime + vendored engine',
                'network_required': False, 'original_installation_required': False}
    (target / 'runtime-manifest.json').write_text(json.dumps(manifest, indent=2) + '\n')
    print('Independent runtime prepared: ' + str(target), flush=True)

if __name__ == '__main__':
    main()
