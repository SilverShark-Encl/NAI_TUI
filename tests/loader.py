"""Launcher failure boundaries, without modifying live application modules."""
from pathlib import Path
import os
import shutil
import subprocess
import sys
import tempfile

binary = Path(sys.argv[1]).resolve()
with tempfile.TemporaryDirectory(prefix='nai-loader-') as temporary:
    root = Path(temporary)
    launcher = root / 'nai-tui'
    shutil.copy2(binary, launcher)
    result = subprocess.run([launcher, '--version'], capture_output=True, text=True)
    assert result.returncode == 1 and 'Cannot load' in result.stderr
    system = root / '.Data/System'
    assert system.is_dir(), 'launcher creates module directory on first launch'
    (system / 'libnai_app.so').write_bytes(b'not a shared library')
    result = subprocess.run([launcher, '--version'], capture_output=True, text=True)
    assert result.returncode == 1 and 'Startup error' in result.stderr
    for module in (binary.parent.parent / '.Data/System').glob('*.so'):
        shutil.copy2(module, system / module.name)
    bundled = binary.parent.parent / '.Data/System/lib'
    if bundled.exists(): shutil.copytree(bundled, system / 'lib', symlinks=True)
    result = subprocess.run([launcher, '--version'], cwd='/', capture_output=True, text=True)
    assert result.returncode == 0 and 'nai-tui 1.0.0' in result.stdout, result.stderr
print('PASS missing, invalid and relocated shared modules')
