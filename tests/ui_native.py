#!/usr/bin/env python3
"""Real WSL PTY, synthetic terminal answers, loopback-only mock generation."""
import errno
import fcntl
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import pty
import re
import select
import signal
import struct
import sys
import tempfile
import termios
import threading
import time

from ui_flow import Terminal, make_png

PNG = make_png()
TOKEN = 'native-preview-test-invalid-api-key'
PROMPT = 'native preview fixture'
KITTY = re.compile(rb'\x1b_Ga=T,[^\x1b]*\bi=(\d+),m=[01][^\x1b]*\x1b\\')
SIXEL = b'\x1bP0;1;0q"1;1;1;6#0;2;100;0;0#0~\x1b\\'
SIXEL_START = re.compile(rb'\x1bP[\d;]*q')
BLOCK = '▀'.encode()
BAD = b'\x1b]777;fixture-control-not-allowed\x07'
QUERY = re.compile(rb'\x1b\[(6n|0?c|1[46]t)')


class NativeTerminal(Terminal):
    def __init__(self, exe, config, encoder, cli_mode, term='xterm-256color',
                 wt=False, sixel=False, pixels=True, multiplexer=False):
        root = str(config.parent)
        # No host app config, proxy, terminal state, or account token inherited.
        env = dict(PATH='/usr/bin:/bin', LC_ALL='C.UTF-8', HOME=root, XDG_CONFIG_HOME=root,
                   XDG_DATA_HOME=root, TERM=term, COLORTERM='truecolor', NAI_API_KEY=TOKEN,
                   NAI_CHAFA_PATH=str(encoder))
        if wt:
            env['WT_SESSION'] = 'fixture-wt'
        if multiplexer:
            env['TMUX'] = '/fixture/tmux,1,0'
        self.sixel, self.pixels = sixel, pixels
        self.rows, self.cols = 24, 80
        self.pending, self.queries = b'', []
        self.pid, self.master = pty.fork()
        if self.pid == 0:
            try:
                self.set_size(0)
                argv = [exe, 'ui', '--config', str(config)]
                if cli_mode:
                    argv += ['--preview', cli_mode]
                os.execve(exe, argv, env)
            finally:
                os._exit(127)
        self.output = bytearray()
        self.reaped = False

    def set_size(self, fd):
        xp, yp = (self.cols * 10, self.rows * 20) if self.pixels else (0, 0)
        fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack('HHHH', self.rows, self.cols, xp, yp))

    def resize(self, rows, cols):
        self.rows, self.cols = rows, cols
        self.set_size(self.master)  # Kernel delivers SIGWINCH to PTY foreground group.

    def drain(self, duration=.08):
        end = time.monotonic() + duration
        while time.monotonic() < end:
            ready, _, _ = select.select([self.master], [], [], max(0, end - time.monotonic()))
            if not ready:
                break
            try:
                chunk = os.read(self.master, 65536)
            except OSError as error:
                if error.errno == errno.EIO:
                    break
                raise
            if not chunk:
                break
            self.output.extend(chunk)
            incoming = self.pending + chunk
            used = 0
            for match in QUERY.finditer(incoming):
                name = match[1]
                used = match.end()
                self.queries.append(name)
                if name == b'6n':
                    reply = b'\x1b[1;1R'
                elif name.endswith(b'c'):
                    reply = b'\x1b[?62;4c' if self.sixel else b'\x1b[?62c'
                elif not self.pixels:
                    continue
                elif name == b'16t':
                    reply = b'\x1b[6;20;10t'
                else:
                    reply = f'\x1b[4;{self.rows * 20};{self.cols * 10}t'.encode()
                os.write(self.master, reply)
            self.pending = incoming[used:][-8:]


def fake_chafa(path, log, bad):
    # Valid Chafa-style multipart Kitty frame and square pixel Sixel frame.
    kitty = (b'\x1b_Ga=T,f=32,s=1,v=1,c=1,r=1,m=1,q=2\x1b\\'
             b'\x1b_Gm=1;AAAAAA==\x1b\\\x1b_Gm=0\x1b\\\n')
    path.write_text(
        f'#!{sys.executable}\nimport os, json, sys\n'
        f'with open({str(log)!r}, "a", encoding="utf-8") as out:\n'
        '    out.write(json.dumps(sys.argv[1:]) + "\\n")\n'
        'if any(k in os.environ for k in ("NAI_API_KEY", "WT_SESSION", "HTTP_PROXY")):\n'
        '    sys.exit(13)\n'
        f'if {bad!r}:\n    sys.stdout.buffer.write({BAD!r})\n'
        f'elif "--format=kitty" in sys.argv:\n    sys.stdout.buffer.write({kitty!r})\n'
        f'elif "--format=sixels" in sys.argv:\n    sys.stdout.buffer.write({(SIXEL + bytes([10]))!r})\n'
        'else:\n    sys.exit(17)\n', encoding='utf-8')
    path.chmod(0o700)


def calls(log):
    return [json.loads(line) for line in log.read_text().splitlines() if line] if log.exists() else []


def dimensions(args):
    size = next((arg for arg in args if arg.startswith('--size=')), '')
    assert re.fullmatch(r'--size=[1-9]\d*x[1-9]\d*', size), args
    return size


def blocks(data):
    assert BLOCK in data and b'\x1b[38;2;' in data, 'expected truecolor block rendering'
    assert not KITTY.search(data) and not SIXEL_START.search(data), 'unexpected native raster'
    assert BAD not in data, 'encoder controls escaped validation'


def test_case(exe, root, endpoint, config_mode='auto', cli_mode=None, expected='blocks',
              bad=False, **term):
    root.mkdir()
    config, output = root / 'config.json', root / 'images'
    # Non-loopback libcurl traffic would go to a rejecting loopback proxy as well.
    config.write_text(json.dumps(dict(image_url=endpoint, proxy=endpoint.rsplit('/', 1)[0],
                                      request_format='json', model='nai-diffusion-5-full',
                                      output_dir=str(output), timeout_seconds=4,
                                      preview=config_mode)), encoding='utf-8')
    log, encoder = root / 'encoder.jsonl', root / 'fake-chafa'
    fake_chafa(encoder, log, bad)
    tty = NativeTerminal(exe, config, encoder, cli_mode, **term)
    try:
        tty.until(lambda: b'POSITIVE TAGS' in tty.output, 'initial workspace')
        tty.send(PROMPT.encode('ascii'))
        mark = len(tty.output)
        tty.send(b'\x1b[13;4u')
        tty.until(lambda: b'Completed' in tty.output[mark:] and b'image-1.png' in tty.output[mark:],
                  'mock image generated and visible')
        images = list(output.rglob('image-1.png'))
        assert len(images) == 1 and images[0].read_bytes() == PNG, 'mock PNG was not saved'
        if expected == 'kitty':
            tty.until(lambda: KITTY.search(tty.output[mark:]), 'Kitty draw')
            image_id = KITTY.search(tty.output[mark:])[1]
            clear = b'\x1b_Ga=d,d=I,i=' + image_id + b',q=2\x1b\\'
            raster = KITTY.search
        elif expected == 'sixels':
            tty.until(lambda: SIXEL in tty.output[mark:], 'Sixel draw')
            if term.get('wt') and cli_mode is None and config_mode == 'auto':
                assert any(q.endswith(b'c') for q in tty.queries), 'WT auto did not probe DA1'
            clear = b'\x1b[2J'
            raster = lambda data: SIXEL in data
        else:
            tty.until(lambda: BLOCK in tty.output[mark:], 'blocks fallback')
            blocks(tty.output[mark:])
            assert bool(calls(log)) == bad, 'unexpected encoder dispatch'
            tty.exit_cleanly()
            return
        # Blocks may render while the asynchronous native encoder is pending.
        invoked = calls(log)
        assert invoked and all(f'--format={expected}' in args for args in invoked), invoked
        tty.drain(.2)
        mark = len(tty.output)
        tty.send(b'\t')
        tty.until(lambda: b'\x1b[001C' in tty.output[mark:], 'retain bitmap on UI redraw')
        assert clear not in tty.output[mark:] and not raster(tty.output[mark:]), \
               'unchanged native image was erased/retransmitted'
        mark = len(tty.output)
        tty.send(b'\x1b1')
        tty.until(lambda: b'POSITIVE TAGS' in tty.output[mark:] and clear in tty.output[mark:],
                  'clear image leaving page 0')
        tty.drain(.15)
        assert not raster(tty.output[mark:]), 'image drawn over tag workspace'
        mark = len(tty.output)
        tty.send(b'\x1b0')
        tty.until(lambda: raster(tty.output[mark:]), 'restore image returning to page 0')
        old_size = dimensions(calls(log)[-1])
        mark = len(tty.output)
        tty.resize(19, 62)
        tty.until(lambda: raster(tty.output[mark:]) or BLOCK in tty.output[mark:],
                  'native resize redraw or blocks fallback')
        tty.drain(.2)
        after = tty.output[mark:]
        assert clear in after, 'resize left old placement behind'
        if raster(after):
            assert dimensions(calls(log)[-1]) != old_size, 'resize reused old raster geometry'
        else:
            blocks(after)
        tty.exit_cleanly()
    except Exception:
        # repr keeps control bytes inert in a real terminal.
        tail = bytes(tty.output[-3200:]).replace(TOKEN.encode(), b'<redacted>')
        print(f'{root.name} PTY: {tail!r}\nencoder args: {calls(log)!r}', file=sys.stderr)
        raise
    finally:
        tty.close()


def run(exe):
    posts, rejected = [], []

    class Handler(BaseHTTPRequestHandler):
        def log_message(self, *args):
            pass

        def reject(self):
            rejected.append(f'{self.command} {self.path}')
            self.send_error(403)

        do_GET = do_CONNECT = reject

        def do_POST(self):
            if self.path != '/generate' or self.headers.get('Authorization') != 'Bearer ' + TOKEN:
                self.reject()
                return
            try:
                count = int(self.headers['Content-Length'])
                assert 0 < count < 8192
                request = json.loads(self.rfile.read(count))
                assert request['input'] == PROMPT and request['action'] == 'generate'
            except (ValueError, KeyError, TypeError, AssertionError):
                self.reject()
                return
            posts.append(request)
            self.send_response(200)
            self.send_header('Content-Type', 'image/png')
            self.send_header('Content-Length', str(len(PNG)))
            self.end_headers()
            self.wfile.write(PNG)

    cases = {
        'kitty-auto': dict(term='xterm-kitty', expected='kitty'),
        'wt-sixel-auto': dict(wt=True, sixel=True, expected='sixels'),
        'wt-no-sixel': dict(wt=True),
        'wt-no-pixels': dict(wt=True, sixel=True, pixels=False),
        'explicit-sixel': dict(cli_mode='sixel', expected='sixels'),
        'multiplexer-blocks': dict(term='xterm-kitty', multiplexer=True),
        'explicit-blocks': dict(term='xterm-kitty', config_mode='kitty', cli_mode='blocks'),
        'invalid-kitty-output': dict(cli_mode='kitty', bad=True),
    }
    server = ThreadingHTTPServer(('127.0.0.1', 0), Handler)
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    try:
        with tempfile.TemporaryDirectory(prefix='nai-native-') as temp:
            endpoint = f'http://127.0.0.1:{server.server_port}/generate'
            for name, case in cases.items():
                test_case(exe, Path(temp) / name, endpoint, **case)
                print(f'PASS native preview: {name}', flush=True)
        assert len(posts) == len(cases), f'expected one mock POST per case, got {len(posts)}'
        assert not rejected, rejected
        print('PASS native PTY: redraw, page clear, resize and blocks fallback; loopback mock only')
    finally:
        server.shutdown()
        server.server_close()
        thread.join(timeout=2)


def watchdog(_signum, _frame):
    raise TimeoutError('Native preview PTY test exceeded 55 seconds')


if __name__ == '__main__':
    signal.signal(signal.SIGALRM, watchdog)
    signal.alarm(55)
    try:
        run(str(Path(sys.argv[1] if len(sys.argv) > 1 else 'build/nai-tui').resolve()))
    finally:
        signal.alarm(0)
