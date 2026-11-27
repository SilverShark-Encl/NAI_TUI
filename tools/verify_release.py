#!/usr/bin/env python3
"""Extract a pristine archive and exercise actual basic/offline/native-preview flows."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import signal
import subprocess
import sys
import tarfile
import tempfile
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

sys.path.insert(0,str(Path(__file__).resolve().parent.parent/'tests'))
from ui_flow import Terminal, PNG

def main():
    parser=argparse.ArgumentParser()
    parser.add_argument('archive',type=Path)
    args=parser.parse_args()
    signal.alarm(90)
    archive=args.archive.resolve()
    with tempfile.TemporaryDirectory(prefix='nai release 测试 ') as directory:
        temporary=Path(directory)
        with tarfile.open(archive) as tar:
            names=tar.getnames()
            assert not any(Path(name).suffix.lower() in {'.json','.png','.safetensors','.gguf','.pt','.pth'} for name in names)
            assert not any('/outputs/' in name or '/backups/' in name or '/Models/' in name for name in names)
            tar.extractall(temporary,filter='data')
        root=next(p for p in temporary.iterdir() if p.is_dir())
        for record in (root/'SHA256SUMS').read_text().splitlines():
            digest,path=record.split('  ',1)
            assert hashlib.sha256((root/path).read_bytes()).hexdigest()==digest,path
        binary=root/'nai-tui'
        clean=dict(os.environ)
        for key in list(clean):
            if key.startswith('NAI_') or key in {'LD_LIBRARY_PATH','LD_PRELOAD'}:clean.pop(key,None)
        def run(*arguments):
            result=subprocess.run([str(binary),*arguments],env=clean,cwd='/',capture_output=True,text=True,timeout=20)
            assert result.returncode==0,result.stderr
            return result.stdout
        assert 'nai-tui 1.0.0' in run('--version')
        assert json.loads(run('data-info'))['all_databases_ready']
        assert any(x['tag']=='blue_hair' for x in json.loads(run('suggest','--prompt','蓝发','--limit','5')))
        assert json.loads(run('related','--prompt','blue_hair','--limit','5'))
        config=root/'.Data/config.json'
        created=json.loads(config.read_text())
        assert not created.get('token') and not created['generation']['prompt'] and not created['proxy']
        assert created['data_dir']==str(root/'.Data/data')
        # Test bundled Chafa without any system chafa on PATH.
        image=root/'fixture.png';image.write_bytes(PNG)
        chafa=subprocess.run([str(root/'.Data/System/bin/chafa'),'--format=kitty','--size=8x4','--probe=off',str(image)],
                              env=clean,capture_output=True,timeout=10)
        assert chafa.returncode==0 and b'\x1b_G' in chafa.stdout,chafa.stderr.decode(errors='replace')
        helper=subprocess.run([str(root/'.Data/System/bin/w3mimgdisplay'),'-size',str(image)],
                              env=clean,capture_output=True,timeout=10)
        # The X11 helper requires DISPLAY; its PNG loader is checked when X11 is available.
        if clean.get('DISPLAY'):
            assert helper.returncode==0 and b'16 12' in helper.stdout,repr((helper.stdout,helper.stderr))
        class Handler(BaseHTTPRequestHandler):
            def log_message(self,*_):pass
            def do_POST(self):
                self.rfile.read(int(self.headers['Content-Length']))
                self.send_response(200);self.send_header('Content-Type','image/png')
                self.send_header('Content-Length',str(len(PNG)));self.end_headers();self.wfile.write(PNG)
        server=ThreadingHTTPServer(('127.0.0.1',0),Handler)
        threading.Thread(target=server.serve_forever,daemon=True).start()
        terminal=None
        try:
            created.update(image_url=f'http://127.0.0.1:{server.server_port}/image',request_format='json')
            created['generation']['prompt']='release fixture'
            config.write_text(json.dumps(created))
            terminal=Terminal(str(binary),config,preview='kitty')
            terminal.until(lambda:b'POSITIVE TAGS' in terminal.output,'release UI startup')
            terminal.send(b'\x1b[24~')
            terminal.until(lambda:b'Completed' in terminal.output,'loopback generation')
            terminal.until(lambda:b'\x1b_G' in terminal.output,'actual bundled Chafa native preview')
            terminal.exit_cleanly()
            assert list((root/'.Data/outputs').rglob('image-1-clean.png'))
        finally:
            if terminal:terminal.close()
            server.shutdown();server.server_close()
        print('PASS: clean archive, checksums, relocated startup, fresh defaults, Chinese completion, related tags, bundled native preview, local HTTP generation and clean PNG')

if __name__=='__main__':main()
