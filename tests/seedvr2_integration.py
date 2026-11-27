"""GPU-free validation of the native library, page and persistent worker protocol."""
import base64
import fcntl
import struct
import termios
import json
import os
from pathlib import Path
import shutil
import signal
import subprocess
import sys
import tempfile
from ui_flow import Terminal, PNG

signal.alarm(55)
binary = Path(sys.argv[1]).resolve()
cli = binary.with_name('nai-seedvr2')
terminal = None
with tempfile.TemporaryDirectory(prefix='nai-seedvr2-test-') as temporary:
    root = Path(temporary)
    system = root / '.Data/System'
    system.mkdir(parents=True)
    for module in (binary.parent.parent / '.Data/System').glob('*.so'):
        (system / module.name).symlink_to(module)
    launcher = root / 'nai-tui'
    command = root / 'nai-seedvr2'
    shutil.copy2(binary, launcher)
    shutil.copy2(cli, command)
    models = root / '.Data/Models/Seedvr2'
    models.mkdir(parents=True)
    (models / 'seedvr2_7b_int8_convrot.safetensors').write_bytes(b'fixture')
    (models / 'seedvr2_ema_vae_fp16.safetensors').write_bytes(b'fixture')
    python = system / 'Seedvr2/python/bin/python3.13'
    python.parent.mkdir(parents=True)
    python.symlink_to(sys.executable)
    script = system / 'Seedvr2/worker.py'
    script.write_text('''import sys,json,base64,os,time
from pathlib import Path
assert 'NAI_API_KEY' not in os.environ
count=0
for line in sys.stdin:
 job=json.loads(line)
 count+=1
 if job['seed']==99:
  time.sleep(30)
 if job['seed']==98:
  print(json.dumps({'ok':False,'error':'model execution failed'}),flush=True)
  continue
 Path(job['output']).write_bytes(base64.b64decode('''+repr(base64.b64encode(PNG).decode())+'''))
 print(json.dumps({'stage':'test inference'}),flush=True)
 print(json.dumps({'ok':True,'output':job['output'],'worker_jobs':count}),flush=True)
''')
    image = root / 'input.png'
    image.write_bytes(PNG)
    args = [str(command), '--input', str(image), '--output', str(root / 'result/output.png'),
            '--scale', '1']
    environment = dict(os.environ, NAI_API_KEY='never-send-this-key')
    result = subprocess.run(args, capture_output=True, text=True, env=environment)
    assert result.returncode == 0, result.stderr
    assert json.loads(result.stdout)['worker_jobs'] == 1
    assert json.loads((root/'result/seedvr2.json').read_text())['request']['scale'] == 1
    assert 'never-send-this-key' not in (root/'result/seedvr2.json').read_text()
    result = subprocess.run(args, capture_output=True, text=True)
    assert result.returncode != 0 and 'new file' in result.stderr
    invalid = args.copy(); invalid[invalid.index('--scale')+1] = '9'
    result = subprocess.run(invalid, capture_output=True, text=True)
    assert result.returncode != 0 and 'scale' in result.stderr
    config = root / 'config.json'
    config.write_text(json.dumps({'output_dir':str(root/'outputs'),
        'seedvr2':{'scale':'1'}}))
    try:
        terminal = Terminal(str(launcher),config)
        terminal.until(lambda: b'POSITIVE TAGS' in terminal.output,'startup')
        terminal.send(b'\x1b4')
        terminal.until(lambda: b'[4] SEEDVR2' in terminal.output,'SeedVR2 page')
        terminal.until(lambda: b'INPUT PREVIEW' in terminal.output,'input preview panel')
        mark=len(terminal.output)
        terminal.send(str(image).encode())
        terminal.until(lambda: '▀'.encode() in terminal.output[mark:],'input PNG preview renders')
        for rows,columns in [(30,120),(24,80)]:
            mark=len(terminal.output)
            fcntl.ioctl(terminal.master,termios.TIOCSWINSZ,struct.pack('HHHH',rows,columns,0,0))
            os.kill(terminal.pid,signal.SIGWINCH)
            terminal.until(lambda: b'INPUT PREVIEW' in terminal.output[mark:] and
                           b'Input PNG' in terminal.output[mark:],'preview and controls survive resize')
        terminal.send(b'\x1b[24~')
        terminal.until(lambda: b'Completed' in terminal.output,'SeedVR2 completion')
        terminal.current_page=0
        terminal.until(lambda: b'upscaled.png' in terminal.output,'upscaled preview')
        terminal.send(b'\t'*5 + b'\r')
        terminal.until(lambda: b'Image sent to SeedVR2' in terminal.output,'preview sends image')
        terminal.send(b'\x1b[24~')
        terminal.until(lambda: len(list((root/'outputs').rglob('seedvr2.json'))) == 2,'second request')
        jobs=[json.loads(p.read_text())['worker_jobs'] for p in (root/'outputs').rglob('seedvr2.json')]
        assert sorted(jobs)==[1,2], 'same worker must serve repeated requests'
        terminal.exit_cleanly()
        saved=json.loads(config.read_text())
        assert saved['seedvr2']['scale']=='1'
        assert saved['last_image'] and saved['seedvr2']['input']
        terminal.close()
        terminal=Terminal(str(launcher),config)
        terminal.until(lambda: b'POSITIVE TAGS' in terminal.output,'restored startup')
        terminal.send(b'\x1b4')
        terminal.until(lambda: b'INPUT PREVIEW' in terminal.output and '▀'.encode() in terminal.output,
                       'restore selected input and preview after restart')
        terminal.exit_cleanly()
        terminal.close()
        terminal=Terminal(str(launcher),config)
        terminal.until(lambda: b'POSITIVE TAGS' in terminal.output,'conflict-test startup')
        external=json.loads(config.read_text())
        external['generation']['prompt']='RESTORED_EXTERNAL_PROMPT'
        config.write_text(json.dumps(external))
        terminal.exit_cleanly()
        assert json.loads(config.read_text())['generation']['prompt']=='RESTORED_EXTERNAL_PROMPT', \
               'stale session must not overwrite an externally restored config'
    except Exception:
        print(bytes(terminal.output[-10000:]).decode('utf8', 'replace'))
        for log in (root/'outputs').rglob('seedvr2.log'):
            print(log.read_text())
        raise
    finally:
        if terminal: terminal.close()
    cancel_args=args.copy();cancel_args[cancel_args.index('--output')+1]=str(root/'cancel/output.png')
    process=subprocess.Popen(cancel_args+['--seed','99'],stdout=subprocess.PIPE,stderr=subprocess.PIPE,text=True)
    import time
    time.sleep(.3)
    process.send_signal(signal.SIGINT)
    _,error=process.communicate(timeout=5)
    assert process.returncode!=0 and 'cancelled' in error
    assert not (root/'cancel/output.png').exists()
print('PASS SeedVR2 page, send to page, cached worker, cancellation, validation and key isolation')
