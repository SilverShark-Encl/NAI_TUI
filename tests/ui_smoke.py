#!/usr/bin/env python3
"""Offline PTY smoke: python3 tests/ui_smoke.py build/nai-tui.

Requires Linux/WSL. Exercises actual FTXUI input/rendering in 80x24 and
40x15 terminals; does not click Generate or contact external services.
"""
import errno
import fcntl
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
import time


def smoke(binary, columns, rows):
    with tempfile.TemporaryDirectory(prefix="nai-ui-smoke-") as directory:
        pid, master = pty.fork()
        if pid == 0:
            fcntl.ioctl(0, termios.TIOCSWINSZ, struct.pack("HHHH", rows, columns, 0, 0))
            os.environ["TERM"] = "xterm-256color"
            os.environ["COLORTERM"] = "truecolor"
            os.environ.pop("NAI_API_KEY", None)
            os.execv(binary, [binary, "ui", "--config", str(Path(directory) / "config.json"), "--no-proxy"])
        output = bytearray()
        reaped = False

        def drain(duration):
            deadline = time.monotonic() + duration
            while time.monotonic() < deadline:
                ready, _, _ = select.select([master], [], [], max(0, deadline - time.monotonic()))
                if not ready:
                    break
                try:
                    chunk = os.read(master, 65536)
                except OSError as error:
                    if error.errno == errno.EIO:
                        break
                    raise
                if not chunk:
                    break
                output.extend(chunk)
                # Answer cursor-position queries as a minimal terminal emulator.
                if b"\x1b[6n" in chunk:
                    os.write(master, b"\x1b[1;1R")

        try:
            drain(0.7)
            assert b"POSITIVE TAGS" in output, "positive workspace was not rendered"
            os.write(master, b"qSMOKE\rsmoke next line")
            drain(0.25)
            got, status = os.waitpid(pid, os.WNOHANG)
            if got:
                reaped = True
                raise AssertionError(f"typing q exited UI: wait status {status}")
            assert b"qSMOKE" in output, "typed q was not retained in positive prompt"
            plain = re.sub(rb"\x1b\[[0-?]*[ -/]*[@-~]", b"", output)
            assert re.search(rb"qSMOKE[^\n]*\n[^\n]*smoke next line", plain), "Enter did not create a new editor line"
            for page, label in [(2, b"NEGATIVE TAGS"), (0, b"No generated image"), (3, b"PARAMETERS")]:
                mark = len(output)
                os.write(master, b"\x1b" + str(page).encode())
                drain(.15)
                fresh = output[mark:]
                assert label in fresh, f"Alt+{page} did not select workspace"
                if page == 0:
                    # Read the visible screen lines from FTXUI's full-frame PTY output.
                    plain = re.sub(rb"\x1b\[[0-?]*[ -/]*[@-~]", b"", fresh).decode()
                    lines = [line.strip("\r") for line in plain.split("\n")]
                    first = next(i for i, line in enumerate(lines) if line.startswith("╭"))
                    last = next(i for i in range(first, len(lines)) if lines[i].startswith("╰"))
                    workspace_rows = rows - 5
                    expected = workspace_rows - max(1, (workspace_rows + 5) // 10)
                    assert last - first + 1 == expected, (first, last, expected)
                    action_row = next((i for i in range(last + 1, len(lines))
                                       if re.search(r"Refresh.*Cancel.*Generate.*Quit", lines[i])), None)
                    assert action_row is not None, "four controls were not on one row below preview"
                    x = lines[action_row].index("Cancel") + 1
                    y = 4 + action_row - first  # Three global header rows precede the frame.
                    mark = len(output)
                    os.write(master, f"\x1b[<0;{x};{y}M\x1b[<0;{x};{y}m".encode())
                    drain(.15)
                    assert b"Idle /" not in output[mark:], "mouse click unexpectedly activated Cancel"
                    os.write(master, b"\t\t\r")
                    drain(.15)
                    assert b"Idle /" in output[mark:], "Cancel did not react to keyboard activation"
            for _ in range(18):
                os.write(master, b"\t")
                drain(0.035)
            assert b"Offline data directory" in output, "offline data field was not reached"
            assert b"Cancel" in output, "parameter buttons were not reachable"
            for _ in range(3):
                os.write(master, b"\x1b[Z")
                drain(0.035)
            mark = len(output)
            os.write(master, b"\x1b1")
            drain(.2)
            assert all(text in output[mark:] for text in (b"qSMOKE", b"smoke next line")), (
                "page switch discarded multiline positive prompt"
            )
            # The alternate CSI-u encoding is used by enhanced-keyboard terminals.
            mark = len(output)
            os.write(master, b"\x1b[50;3u")
            drain(.2)
            assert b"NEGATIVE TAGS" in output[mark:], "CSI-u Alt+2 did not select negative workspace"
            os.write(master, b"\x11")  # Ctrl-Q, not plain q
            drain(0.3)
            deadline = time.monotonic() + 4
            while time.monotonic() < deadline:
                got, status = os.waitpid(pid, os.WNOHANG)
                if got:
                    reaped = True
                    assert os.waitstatus_to_exitcode(status) == 0, f"exit status {status}"
                    break
                drain(0.05)
            assert reaped, "Ctrl-Q did not terminate UI"
            print(f"PASS UI PTY {columns}x{rows}: four Alt workspaces, q input, parameter scroll, Shift-Tab, Ctrl-Q")
        except Exception:
            # Only emitted on failures; never persist a user's environment/token.
            print(bytes(output[-8000:]).decode("utf-8", "replace"), file=sys.stderr)
            raise
        finally:
            if not reaped:
                os.kill(pid, signal.SIGKILL)
                os.waitpid(pid, 0)
            os.close(master)


if __name__ == "__main__":
    executable = str(Path(sys.argv[1] if len(sys.argv) > 1 else "build/nai-tui").resolve())
    for size in [(80, 24), (40, 15)]:
        smoke(executable, *size)
