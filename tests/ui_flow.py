#!/usr/bin/env python3
"""Offline UI flow over a real Linux/WSL PTY; no external API calls.
Usage: python3 tests/ui_flow.py build/nai-tui
A 55-second process-wide watchdog bounds all stages and cleanup kills children.
"""
import zlib
import errno
import fcntl
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import re
import os
from pathlib import Path
import pty
import select
import signal
import struct
import sqlite3
import sys
import tempfile
import termios
import threading
import time

def make_png():
    def chunk(kind, data):
        return struct.pack('!I', len(data)) + kind + data + struct.pack('!I', zlib.crc32(kind + data) & 0xffffffff)
    width, height = 16, 12
    rows = b''.join(b'\0' + bytes(channel for x in range(width) for channel in (x * 16, y * 20, 160)) for y in range(height))
    return b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('!IIBBBBB', width, height, 8, 2, 0, 0, 0)) + chunk(b'IDAT', zlib.compress(rows)) + chunk(b'IEND', b'')

PNG = make_png()
TOKEN = 'local-ui-flow-fake-token'
LEFT = b'\x1b[D'
RIGHT = b'\x1b[C'
DOWN = b'\x1b[B'
UP = b'\x1b[A'
HOME = b'\x1b[H'
CTRL_SPACE = b'\x1b[32;5u'  # Enhanced keyboard mode
LEGACY_CTRL_SPACE = b'\x00'  # Traditional terminals
CTRL_N = b'\x0e'
CTRL_P = b'\x10'
CTRL_R = b'\x12'
ESC = b'\x1b'


class Terminal:
    def __init__(self, binary, config, preview="blocks", pixels=False):
        self.pid, self.master = pty.fork()
        if self.pid == 0:
            fcntl.ioctl(0, termios.TIOCSWINSZ, struct.pack('HHHH', 24, 80, 800 if pixels else 0, 480 if pixels else 0))
            # Never inherit real credentials or proxy settings into the test UI.
            for key in list(os.environ):
                if key.lower().endswith('_proxy') or key == 'NAI_API_KEY':
                    os.environ.pop(key, None)
            os.environ.update(TERM='xterm-256color', COLORTERM='truecolor')
            os.execv(binary, [binary, 'ui', '--config', str(config), '--no-proxy', '--preview', preview])
        self.output = bytearray()
        self.reaped = False
        self.current_page = 1
        self.focus = {0: 0, 1: 0, 2: 0, 3: 0}

    def drain(self, duration=.08):
        deadline = time.monotonic() + duration
        while time.monotonic() < deadline:
            ready, _, _ = select.select([self.master], [], [], max(0, deadline-time.monotonic()))
            if not ready:
                return
            try:
                chunk = os.read(self.master, 65536)
            except OSError as error:
                if error.errno == errno.EIO:
                    return
                raise
            if not chunk:
                return
            self.output.extend(chunk)
            if b'\x1b[6n' in chunk:
                os.write(self.master, b'\x1b[1;1R')

    def send(self, data):
        os.write(self.master, data)
        self.drain()

    def expect_after(self, action, *needles, label):
        mark = len(self.output)
        self.send(action)
        self.until(lambda: all(value in self.output[mark:] for value in needles), label)

    def tabs(self, count, backwards=False):
        for _ in range(count):
            self.send(b'\x1b[Z' if backwards else b'\t')
            self.focus[self.current_page] += -1 if backwards else 1

    def focus_field(self, index):
        current = self.focus[self.current_page]
        self.tabs(abs(index-current), backwards=index < current)

    def page(self, index):
        self.send(b"\x1b" + str(index).encode())
        self.current_page = index

    def replace_text(self, previous, value):
        self.send(b'\x1b[H' + b'\x1b[3~' * len(previous) + value.encode())

    def until(self, condition, label, timeout=7):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            self.drain(.08)
            if condition():
                return
            got, status = os.waitpid(self.pid, os.WNOHANG)
            if got:
                self.reaped = True
                raise AssertionError(f'UI exited during {label}: status {status}')
        raise AssertionError('Timed out: ' + label)

    def exit_cleanly(self):
        self.send(b'\x11')
        deadline = time.monotonic() + 7
        while time.monotonic() < deadline:
            self.drain(.08)
            got, status = os.waitpid(self.pid, os.WNOHANG)
            if got:
                self.reaped = True
                assert os.waitstatus_to_exitcode(status) == 0, f'UI exit status {status}'
                return
        raise AssertionError('Busy Ctrl-Q failed to exit safely')

    def close(self):
        if not self.reaped:
            try:
                os.kill(self.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
            os.waitpid(self.pid, 0)
            self.reaped = True
        os.close(self.master)


def create_fixtures(directory):
    """Tiny copies of the three production schemas; no downloaded/user DB used."""
    directory.mkdir()
    with sqlite3.connect(directory / 'tag_catalog.db') as db:
        db.executescript("""
          PRAGMA user_version=3;
          CREATE TABLE tags(id INTEGER PRIMARY KEY,name TEXT COLLATE NOCASE UNIQUE,category INTEGER,post_count INTEGER);
          CREATE TABLE aliases(id INTEGER PRIMARY KEY,tag_id INTEGER,alias TEXT COLLATE NOCASE,UNIQUE(tag_id,alias));
          CREATE VIRTUAL TABLE tag_search USING fts5(term,search_key,tag_id UNINDEXED,kind UNINDEXED,tokenize='unicode61 remove_diacritics 2');
          CREATE TABLE zh_translations(tag TEXT PRIMARY KEY COLLATE NOCASE,zh_cn TEXT,mode INTEGER CHECK(mode IN(0,1))) WITHOUT ROWID;
          CREATE TABLE metadata(key TEXT PRIMARY KEY,value TEXT);
          INSERT INTO tags VALUES(1,'blue_hair',0,123),(2,'red_eyes',0,456),(3,'blue_eyes',0,100);
          INSERT INTO aliases VALUES(1,1,'azure_locks');
          INSERT INTO tag_search(term,search_key,tag_id,kind) VALUES('blue_hair','blue hair',1,0),('azure_locks','azure locks',1,1),('red_eyes','red eyes',2,0),('blue_eyes','blue eyes',3,0);
          INSERT INTO zh_translations VALUES('blue_hair','蓝发',1),('red_eyes','红眼',0),('blue_eyes','蓝眼',0);
        """)
    with sqlite3.connect(directory / 'zh_dictionary.sqlite') as db:
        db.executescript("""
          CREATE TABLE tags(name TEXT PRIMARY KEY,category INTEGER,cn_name TEXT,post_count INTEGER);
          INSERT INTO tags VALUES('blue_hair',0,'蓝发',123),('red_eyes',0,'红眼',456),('blue_eyes',0,'蓝眼',100);
        """)
    with sqlite3.connect(directory / 'cooccurrence.db') as db:
        db.executescript("""
          PRAGMA user_version=2;
          CREATE TABLE tags(id INTEGER PRIMARY KEY,name TEXT COLLATE NOCASE UNIQUE);
          CREATE TABLE edges(source_tag_id INTEGER,target_tag_id INTEGER,count INTEGER CHECK(count>0),PRIMARY KEY(source_tag_id,count DESC,target_tag_id)) WITHOUT ROWID;
          CREATE TABLE metadata(key TEXT PRIMARY KEY,value TEXT);
          INSERT INTO tags VALUES(1,'blue_hair'),(2,'red_eyes');
          INSERT INTO edges VALUES(1,2,42),(2,1,42);
        """)


def run(binary):
    requests = []
    server_errors = []
    lock = threading.Lock()
    release = threading.Event()

    class Handler(BaseHTTPRequestHandler):
        def log_message(self, *args):
            pass

        def reply(self, body, content_type='application/json'):
            try:
                self.send_response(200)
                self.send_header('Content-Type', content_type)
                self.send_header('Content-Length', str(len(body)))
                self.end_headers()
                self.wfile.write(body)
            except (BrokenPipeError, ConnectionResetError):
                pass

        def do_GET(self):
            server_errors.append('Forbidden HTTP GET during offline tag completion: ' + self.path)
            self.send_error(500, 'GET forbidden; completion must be offline')

        def do_POST(self):
            try:
                assert self.path == '/generate'
                assert self.headers.get('Authorization') == 'Bearer ' + TOKEN
                assert self.headers.get('Content-Type') == 'application/json'
                payload = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
                with lock:
                    requests.append(payload)
                    ordinal = len(requests)
                if ordinal > 1:
                    release.wait(9)
                self.reply(PNG, 'image/png')
            except Exception as error:
                server_errors.append(str(error))

    server = ThreadingHTTPServer(('127.0.0.1', 0), Handler)
    server.daemon_threads = True
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    terminal = None
    try:
        with tempfile.TemporaryDirectory(prefix='nai-ui-flow-') as directory:
            root = Path(directory)
            config = root / 'config.json'
            output = root / 'outputs'
            data = root / 'data'
            create_fixtures(data)
            base = f'http://127.0.0.1:{server.server_port}'
            invalid_api = {'image_url': 'invalid-image-url', 'proxy': '',
                           'request_format': 'invalid', 'model': 'nai-diffusion-5-full',
                            # Any obsolete suggest endpoint would hit the no-GET mock.
                            'suggest_url': base + '/suggest',
                           'output_dir': str(output), 'timeout_seconds': 0}
            # The four workspaces preserve their own inputs and focus. Missing
            # local data must produce a setup hint even without valid API settings.
            config.write_text(json.dumps(dict(invalid_api, data_dir=str(root/'missing'))))
            terminal = Terminal(binary, config)
            terminal.until(lambda: b'POSITIVE TAGS' in terminal.output, 'initial positive workspace')
            terminal.expect_after(b'blue', b'python3 tools/download_data.py',
                                  label='automatic completion reports missing offline databases')
            terminal.exit_cleanly()
            terminal.close()
            terminal = None

            config.write_text(json.dumps(dict(invalid_api, data_dir=str(data))))
            terminal = Terminal(binary, config)
            terminal.until(lambda: b'POSITIVE TAGS' in terminal.output, 'positive workspace')
            # Type the whole document before replacing a tag in the middle of line 1.
            # Cursor sits inside the alias, not at the end of that tag or the editor.
            assert b'\x1b[?1003h' not in terminal.output, 'mouse tracking must stay disabled'
            mark = len(terminal.output)
            terminal.send(b'WRAP_HEAD ' + b'whole_word ' * 8 + '中文'.encode() + b' WRAP_TAIL')
            terminal.send(HOME)
            rendered = re.sub(rb'\x1b\[[0-?]*[ -/]*[@-~]', b'', terminal.output[mark:])
            assert any(b'WRAP_TAIL' in row and b'WRAP_HEAD' not in row
                       for row in rendered.split(b'\n')), 'long logical line wraps to a visible next row'
            terminal.send(ESC)
            terminal.send(b'ddi')  # One dd removes the entire logical line, including wrapped rows.
            terminal.expect_after(b'-1::blue::, 2::red::', b'\x1b[38;2;140;140;255m',
                                  b'\x1b[38;2;255;140;140m', label='blue and red weight highlighting')
            terminal.expect_after(ESC, b'NORMAL |', label='Normal mode before dd')
            terminal.send(b'ddi')
            terminal.send(b'first line\rsecond')
            terminal.send(HOME + b'B' + b'\x1b[F' + b'E')
            terminal.expect_after(ESC, b'NORMAL |', label='Normal mode Home/End test')
            terminal.send(b'\x1bOH' + b'iN')
            terminal.send(ESC)
            terminal.send(b'\x1bOF' + b'aZ')
            terminal.until(lambda: b'NBsecondEZ' in terminal.output,
                           'Home/End stay on current line in Insert and Normal modes')
            terminal.send(ESC)
            terminal.send(b'ddddi')
            terminal.send(b'qFLOW portrait, azure_locks, landscape\r')
            terminal.expect_after(b'blu', b'Completion /', b'blue_hair', b'blue_eyes',
                                  label='automatic English prefix suggestions')
            # Enter inserts a newline even with an active completion popup.
            terminal.send(b'\rpositive tail')
            terminal.send(LEFT * len('\npositive tail'))
            terminal.expect_after(CTRL_SPACE, b'Completion /', b'blue_hair', b'blue_eyes',
                                  label='return to prefix above the following line')
            terminal.expect_after(CTRL_N, b'> blue_eyes', label='Ctrl+N selects the next candidate')
            terminal.expect_after(CTRL_P, b'> blue_hair', label='Ctrl+P selects the previous candidate')
            # Up/down move the caret even when the completion menu is visible.
            terminal.send(DOWN)
            terminal.send(UP)
            terminal.expect_after(CTRL_SPACE, b'Completion /', b'> blue_hair',
                                  label='arrows move the caret without selecting candidates')
            terminal.expect_after(CTRL_N, b'> blue_eyes', label='select second candidate before acceptance')
            terminal.expect_after(b'\t', b'Tag accepted /', label='Tab accepts selected prefix result')

            terminal.expect_after(ESC, b'NORMAL |', label='positive editor enters Normal mode')
            terminal.send(b'kjk0' + b'l' * (len('qFLOW portrait, azure_lo') + 1) + b'hi')
            terminal.expect_after(CTRL_SPACE, b'Completion /', b'blue_hair',
                                  label='alias completion inside a non-final token')
            terminal.expect_after(b'\t', b'Tag accepted /', label='Tab replaces the entire alias')
            terminal.expect_after(CTRL_R, b'Related /', b'red_eyes',
                                  label='offline related lookup uses the tag at the cursor')
            terminal.expect_after(ESC, b'NORMAL |',
                                  label='Esc hides related results without inserting them')
            terminal.send(b'a')
            terminal.expect_after(CTRL_R, b'Related /', b'red_eyes',
                                  label='reopen related results without moving the cursor')
            terminal.expect_after(b'\t', b'Related tag inserted /',
                                  label='Tab inserts a related tag without replacing the source')
            assert not requests and not server_errors

            # Independent negative editor: type CJK in the middle, dismiss it,
            # reopen explicitly, then accept into a document with another line.
            terminal.expect_after(b'\x1b2', b'NEGATIVE TAGS', label='Alt+2 negative workspace')
            terminal.current_page = 2
            terminal.send(b'lowres, , bad framing\rnegative tail')
            terminal.expect_after(ESC, b'NORMAL |', label='negative editor enters Normal independently')
            terminal.send(b'k0' + b'l' * len('lowres, ') + b'i')
            terminal.expect_after('红眼'.encode(), b'Completion /', b'red_eyes',
                                  label='automatic Chinese completion at non-final caret')
            terminal.expect_after(ESC, b'NORMAL |', label='Esc dismisses Chinese completion')
            terminal.send(b'a')
            terminal.expect_after(LEGACY_CTRL_SPACE, b'Completion /', b'red_eyes',
                                  label='raw-NUL Ctrl+Space reopens dismissed suggestions')
            terminal.expect_after(b'\t', b'Tag accepted /', label='Tab replaces only the Chinese tag')
            assert not requests and not server_errors

            terminal.page(0)
            terminal.until(lambda: b'No generated image' in terminal.output, 'Alt+0 empty preview')
            terminal.page(3)
            terminal.until(lambda: b'PARAMETERS' in terminal.output, 'Alt+3 parameters')
            terminal.focus_field(8)
            terminal.replace_text('invalid-image-url', base+'/generate')
            terminal.focus_field(11)
            terminal.send(TOKEN.encode())
            terminal.focus_field(12)
            terminal.replace_text('invalid', 'json')
            terminal.focus_field(14)
            terminal.replace_text('0', '6')
            terminal.page(2)
            # CSI-u Alt+Shift+Enter generates globally, without focusing a button.
            terminal.send(b'\x1b[13;4u')
            terminal.until(lambda: bool(list(output.rglob('*.png'))), 'global CSI-u generation')
            terminal.until(lambda: b'Completed' in terminal.output, 'generation completion event')
            terminal.current_page = 0  # Successful generation selects preview automatically.
            terminal.until(lambda: '▀'.encode() in terminal.output and b'\x1b[38;2;' in terminal.output and b'image-1.png' in terminal.output,
                           'decoded color-block preview and image path')
            assert b'Preview error' not in terminal.output
            images = list(output.rglob('*.png'))
            images = [p for p in images if not p.name.endswith('-clean.png')]
            assert len(images) == 1 and images[0].read_bytes() == PNG
            assert (images[0].parent / 'image-1-clean.png').exists()
            metadata = json.loads((images[0].parent / 'request.json').read_text())
            expected_prompt = 'qFLOW portrait, blue_hair, red_eyes, landscape\nblue_eyes,\npositive tail'
            expected_negative = 'lowres, red_eyes, bad framing\nnegative tail'
            assert metadata['input'] == requests[0]['input'] == expected_prompt
            assert metadata == requests[0], 'saved generation reflects actual mock POST'
            assert requests[0]['parameters']['v4_prompt']['caption']['base_caption'] == expected_prompt
            assert requests[0]['parameters']['negative_prompt'] == expected_negative
            assert requests[0]['parameters']['v4_negative_prompt']['caption']['base_caption'] == expected_negative
            assert requests[0]['parameters']['params_version'] == 4
            assert requests[0]['parameters']['straight_alpha'] is True
            assert TOKEN not in json.dumps(metadata)

            terminal.page(3)
            terminal.focus_field(15)
            terminal.send(b'\r')
            terminal.until(lambda: b'Saved (plaintext key)' in terminal.output, 'save config')
            saved = config.read_text()
            assert json.loads(saved)['token'] == TOKEN
            assert json.loads(saved)['generation']['prompt'] == expected_prompt
            assert json.loads(saved)['generation']['negative'] == expected_negative
            assert json.loads(saved)['image_url'] == base + '/generate'
            assert json.loads(saved)['data_dir'] == str(data)
            assert 'suggest_url' not in json.loads(saved)

            # Switching pages must preserve the positive/negative text. F12 is
            # the fallback global accelerator, and busy re-entry remains blocked.
            terminal.page(1)
            terminal.send(b'\x1b[24~')
            terminal.until(lambda: len(requests) == 2, 'F12 slow generation')
            assert requests[1]['input'] == expected_prompt
            assert requests[1]['parameters']['negative_prompt'] == expected_negative
            terminal.send(b'\x1b[24~')
            terminal.until(lambda: b'Busy /' in terminal.output, 'busy re-entry blocked')
            terminal.page(3)
            terminal.focus_field(17)
            terminal.send(b'\r')
            terminal.until(lambda: b'Cancelled /' in terminal.output, 'cancel completion', timeout=8)
            assert len(requests) == 2 and len(list(output.rglob('*.png'))) == 2
            terminal.page(2)
            terminal.send(b'\x1b[13;4u')
            terminal.until(lambda: len(requests) == 3, 'request before busy exit')
            terminal.exit_cleanly()
            assert TOKEN.encode() not in terminal.output
            terminal.close()
            terminal = Terminal(binary, config)
            terminal.until(lambda: b'qFLOW portrait' in terminal.output, 'restore previous positive prompt')
            terminal.expect_after(b'\x1b2', b'negative tail', label='restore previous negative prompt')
            terminal.exit_cleanly()
            assert TOKEN.encode() not in terminal.output
            assert not server_errors, 'mock errors: ' + repr(server_errors)
            print('PASS UI FLOW: four workspaces + independent multiline editors + cursor-local offline completion / related / Esc + no GET + global CSI-u/F12 generation + valid PNG preview + no-token save + busy/cancel/exit')
    except Exception:
        if terminal is not None:
            diagnostic = bytes(terminal.output[-14000:]).decode('utf-8', 'replace').replace(TOKEN, '<redacted>')
            print('PTY diagnostic tail: ' + repr(diagnostic), file=sys.stderr)
        raise
    finally:
        release.set()
        if terminal is not None:
            terminal.close()
        server.shutdown()
        server.server_close()
        thread.join(timeout=2)


def watchdog(signum, frame):
    raise TimeoutError('55-second UI flow watchdog expired')


if __name__ == '__main__':
    signal.signal(signal.SIGALRM, watchdog)
    signal.alarm(55)
    try:
        run(str(Path(sys.argv[1] if len(sys.argv) > 1 else 'build/nai-tui').resolve()))
    finally:
        signal.alarm(0)
