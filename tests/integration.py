"""Local-only protocol tests. No external accounts, credits or secrets."""
from email import policy
from email.parser import BytesParser
import base64
import io
import struct
import zlib
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import urlsplit, parse_qs
import zipfile

PNG = base64.b64decode('iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAwMCAO+jRZkAAAAASUVORK5CYII=')
def chunk(kind, body):
    return struct.pack('!I', len(body)) + kind + body + struct.pack('!I', zlib.crc32(kind + body) & 0xffffffff)
CLEAN_PNG = PNG
PNG = PNG[:33] + chunk(b'tEXt', b'Comment\0private prompt') + PNG[33:]
seen = []
class Handler(BaseHTTPRequestHandler):
    def log_message(self, *args): pass
    def send(self, body, content_type='application/json', status=200):
        self.send_response(status)
        self.send_header('Content-Type', content_type)
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        self.wfile.write(body)
    def do_GET(self):
        seen.append(('UNEXPECTED_GET', self.path, None, {}))
        self.send(b'Offline completion must never call HTTP', status=500)
    def do_POST(self):
        raw = self.rfile.read(int(self.headers['Content-Length']))
        ct = self.headers.get('Content-Type', '')
        if ct.startswith('multipart/form-data'):
            message = BytesParser(policy=policy.default).parsebytes(('Content-Type: '+ct+'\r\nMIME-Version: 1.0\r\n\r\n').encode()+raw)
            parts = list(message.iter_parts())
            assert len(parts) == 1 and parts[0].get_param('name', header='content-disposition') == 'request'
            assert parts[0].get_filename() == 'blob' and parts[0].get_content_type() == 'application/json'
            payload = json.loads(parts[0].get_payload(decode=True))
        else:
            assert ct == 'application/json'
            payload = json.loads(raw)
        seen.append(('POST', self.path, self.headers.get('Authorization'), payload))
        if self.path == '/error': return self.send(b'{"message":"secret-server-error"}', status=401)
        if self.path == '/redirect':
            self.send_response(307)
            self.send_header('Location', '/png')
            self.end_headers()
            return
        if self.path == '/invalid': return self.send(b'not an image')
        if self.path == '/empty': return self.send(b'{"images":[]}')
        if self.path == '/json': return self.send(json.dumps({'images': [base64.b64encode(PNG).decode()]}).encode())
        if self.path == '/openai': return self.send(json.dumps({'data': [{'b64_json': base64.b64encode(PNG).decode()}]}).encode())
        if self.path == '/badbase64': return self.send(b'{"images":["!invalid!"]}')
        if self.path == '/png': return self.send(PNG, 'image/png')
        b = io.BytesIO()
        with zipfile.ZipFile(b, 'w', zipfile.ZIP_DEFLATED) as z:
            if self.path == '/zipbomb':
                z.writestr('image.png', b'x' * (64*1024*1024+1))
            else:
                z.writestr('../../escaped.png', PNG)
                z.writestr('nested/another.png', PNG)
                z.writestr('readme.txt', 'ignored')
        return self.send(b.getvalue(), 'application/zip')

server = ThreadingHTTPServer(('127.0.0.1', 0), Handler)
thread = threading.Thread(target=server.serve_forever, daemon=True)
thread.start()
exe = str(Path(sys.argv[1]).resolve())
env = dict(os.environ, NAI_API_KEY='mock-test-token', HTTP_PROXY='http://127.0.0.1:1', HTTPS_PROXY='http://127.0.0.1:1')
try:
    with tempfile.TemporaryDirectory(prefix='nai-integration-') as tmp:
        root = Path(tmp)
        base = f'http://127.0.0.1:{server.server_port}'
        common = ['--config', str(root/'absent.json'), '--no-proxy', '--request-format', 'json', '--output', str(root/'outputs')]
        def run(mode, *args, ok=True):
            result = subprocess.run([exe, mode, *common, *args], env=env, text=True, capture_output=True, timeout=15)
            assert (result.returncode == 0) == ok, (result.args, result.stdout, result.stderr)
            assert 'mock-test-token' not in result.stdout + result.stderr
            return result
        for endpoint, count in [('/zip', 2), ('/png', 1), ('/json', 1), ('/openai', 1)]:
            result = run('generate', '--image-url', base+endpoint, '--prompt', '1girl, blue hair', '--negative', 'lowres', '--seed', '42')
            paths = [Path(s) for s in result.stdout.splitlines()]
            assert len(paths) == count
            for p in paths:
                assert p.is_relative_to(root/'outputs')
                assert p.read_bytes() == PNG
            saved = json.loads((paths[0].parent/'request.json').read_text())
            payload = seen[-1][3]
            assert saved == payload
            assert payload['parameters']['seed'] == 42
            assert payload['model'] == 'nai-diffusion-5-full'
            assert payload['parameters']['params_version'] == 4
            assert payload['parameters']['v4_prompt']['caption']['base_caption'] == payload['input']
            assert payload['parameters']['v4_negative_prompt']['caption']['base_caption'] == 'lowres'
            assert payload['parameters']['n_samples'] == 1
            assert 'mock-test-token' not in json.dumps(saved)
            for image in paths:
                clean = Path(image).with_name(Path(image).stem + '-clean.png')
                assert clean.read_bytes() == CLEAN_PNG, 'clean PNG removes metadata without altering pixels'
            assert not (root/'escaped.png').exists()
        result = run('generate', '--request-format', 'multipart', '--image-url', base+'/png', '--prompt', 'test')
        seed = seen[-1][3]['parameters']['seed']
        assert 0 <= seed <= 0xffffffff
        for endpoint in ['/error', '/redirect', '/invalid', '/empty', '/zipbomb', '/badbase64']:
            before = len(list((root/'outputs').iterdir()))
            result = run('generate', '--image-url', base+endpoint, '--prompt', 'test', ok=False)
            assert len(list((root/'outputs').iterdir())) == before
            if endpoint == '/error': assert 'HTTP 401' in result.stderr
            if endpoint == '/redirect': assert 'HTTP 307' in result.stderr
        n = len(seen)
        run('generate', '--image-url', base+'/png', '--prompt', 'test', '--width', '99', ok=False)
        run('generate', '--image-url', base+'/png', '--prompt', 'test', '--scale', 'nan', ok=False)
        run('generate', '--image-url', 'file:///tmp/x', '--prompt', 'test', ok=False)
        assert len(seen) == n
        payload = json.loads(run('dump-request', '--prompt', 'offline', '--model', 'nai-diffusion-3', '--seed', '7').stdout)
        assert payload['parameters']['seed'] == 7 and 'v4_prompt' not in payload['parameters']
        assert len(seen) == n
        for text in ['--version', '--help', '--config']:
            payload = json.loads(run('dump-request', '--prompt', text).stdout)
            assert payload['input'] == text
        assert '1.0.0' in run('--version').stdout
        assert all(row[0]=='POST' for row in seen)
        print('HTTP generation: JSON/multipart, v3/v4/v5, ZIP/PNG/base64, safe paths, errors: PASS')
finally:
    server.shutdown()
    server.server_close()
