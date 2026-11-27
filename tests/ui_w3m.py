#!/usr/bin/env python3
"""Exercise w3m draw/clear and fallback over PTY with an instrumented helper."""
import json
import os
from pathlib import Path
import signal
import sys
import tempfile
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from ui_flow import Terminal, PNG

signal.alarm(45)
class Handler(BaseHTTPRequestHandler):
    def log_message(self, *_): pass
    def do_POST(self):
        self.rfile.read(int(self.headers['Content-Length']))
        self.send_response(200)
        self.send_header('Content-Type', 'image/png')
        self.send_header('Content-Length', str(len(PNG)))
        self.end_headers()
        self.wfile.write(PNG)

binary = str(Path(sys.argv[1]).resolve())
server = ThreadingHTTPServer(('127.0.0.1', 0), Handler)
threading.Thread(target=server.serve_forever, daemon=True).start()
terminal = None
try:
    with tempfile.TemporaryDirectory(prefix='nai-w3m-') as temporary:
        root = Path(temporary)
        log = root / 'commands'
        helper = root / 'helper'
        helper.write_text('#!/usr/bin/python3\nimport sys\nfor line in sys.stdin:\n'
                          f' with open({str(log)!r}, "a") as out: out.write(line)\n'
                          ' if line.strip() == "4;": print("", flush=True)\n')
        helper.chmod(0o755)
        os.environ['NAI_W3MIMGDISPLAY'] = str(helper)
        os.environ['DISPLAY'] = ':test'
        os.environ.pop('TMUX', None)
        os.environ.pop('STY', None)
        source=root/'source.png'
        source.write_bytes(PNG)
        config = root / 'config.json'
        config.write_text(json.dumps({'image_url': f'http://127.0.0.1:{server.server_port}/generate',
            'request_format': 'json', 'output_dir': str(root / 'outputs'),
            'generation': {'prompt': 'w3m test'},'seedvr2':{'input':str(source)}}))
        terminal = Terminal(binary, config, preview='w3m', pixels=True)
        terminal.until(lambda: b'POSITIVE TAGS' in terminal.output, 'editor startup')
        terminal.page(3)
        terminal.focus_field(11)
        terminal.send(b'mock-only-key')
        terminal.send(b'\x1b[24~')
        terminal.until(lambda: log.exists() and '0;1;' in log.read_text(), 'w3m original PNG draw')
        assert b'\x1b[?1003h' not in terminal.output, 'mouse tracking must remain disabled'
        terminal.drain(.2)
        before=log.read_text()
        mark=len(terminal.output)
        terminal.send(b'\t')
        terminal.until(lambda: b'\x1b[001C' in terminal.output[mark:],
                       'UI redraw skips retained image cells')
        assert log.read_text()==before, 'unchanged image must not be cleared or redrawn'
        draws=log.read_text().count('0;1;')
        terminal.page(4)
        terminal.until(lambda: log.read_text().count('0;1;')>draws,'SeedVR2 input native draw')
        terminal.drain(.2)
        before=log.read_text()
        mark=len(terminal.output)
        terminal.send(b'\t')
        terminal.until(lambda: b'\x1b[001C' in terminal.output[mark:],
                       'SeedVR2 UI redraw preserves input bitmap')
        assert log.read_text()==before,'SeedVR2 input bitmap redrawn unnecessarily'
        terminal.current_page = 0
        terminal.page(1)
        terminal.until(lambda: '6;' in log.read_text(), 'w3m clear when leaving image page')
        commands = log.read_text()
        assert 'image-1.png' in commands and '\n3;\n4;\n' in commands
        terminal.exit_cleanly()
        terminal.close()
        terminal = None
        dead = root / 'dead-helper'
        dead.write_text('#!/bin/sh\nexit 1\n')
        dead.chmod(0o755)
        for unavailable in [root / 'missing-helper', dead]:
            os.environ['NAI_W3MIMGDISPLAY'] = str(unavailable)
            terminal = Terminal(binary, config, preview='w3m', pixels=True)
            terminal.until(lambda: b'POSITIVE TAGS' in terminal.output, 'fallback startup')
            terminal.page(3)
            terminal.focus_field(11)
            terminal.send(b'\x1b[24~')
            terminal.until(lambda: '▀'.encode() in terminal.output and b'Completed' in terminal.output,
                           'missing w3m falls back to color blocks')
            terminal.exit_cleanly()
            assert json.loads(config.read_text())['token'] == 'mock-only-key'
            terminal.close()
            terminal = None
        print('PASS w3m draw, clear, missing-helper fallback, plaintext key restored')
finally:
    if terminal: terminal.close()
    server.shutdown()
    server.server_close()
