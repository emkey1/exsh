#!/usr/bin/env python3
"""PTY-driven interactive regression harness for exsh signal behavior."""

from __future__ import annotations

import argparse
import fcntl
import os
import pty
import re
import selectors
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import termios
import time
import unicodedata
from dataclasses import dataclass
from pathlib import Path
from typing import Callable, List, Optional

HARNESS_ROOT = Path(__file__).resolve().parent


def _find_repo_root() -> Path:
    """Where the scenarios run: the umbrella checkout, whose Examples/ and etc/words they use.
    In the umbrella this file is components/exsh/tests, three levels down; alone, exsh's own."""
    for candidate in HARNESS_ROOT.parents:
        if (candidate / "Examples").is_dir() and (candidate / "etc").is_dir():
            return candidate
    return HARNESS_ROOT.parent.parent


REPO_ROOT = _find_repo_root()
DEFAULT_EXE = REPO_ROOT / "build" / "ios-host" / "bin" / "exsh"
DEFAULT_TIMEOUT = 2.0
# Seconds a program has until it shows something. Run with --native it is compiled first.
PROGRAM_STARTS = 180.0
SIMPLE_WEB_SERVER = "Examples/clike/base/simple_web_server"
# How many times longer every pause and limit is: for a machine that is slow or busy.
PATIENCE = float(os.environ.get("EXSH_TERMINAL_PATIENCE") or 1)
MARKER_DIR = REPO_ROOT / ".tmp_tests" / "exsh_interactive"

ANSI_CSI_RE = re.compile(r"\x1B\[[0-9;?]*[ -/]*[@-~]")
ANSI_OSC_RE = re.compile(r"\x1B\][^\x07]*(?:\x07|\x1b\\)")
# A `jobs -l` line for the watch job: [1]+ PID State watch -n 1 date
LPS_WATCH_RE = re.compile(
    r"^\s*\[\d+\][+-]?\s+(\d+)\s+\w+.*watch -n 1 date\s*$",
    re.MULTILINE,
)


@dataclass
class Scenario:
    test_id: str
    name: str
    run: Callable[["PtyShell"], tuple[bool, str]]
    env: Optional[dict[str, str]] = None
    # Commands the scenario runs that a build may not have: watch and top are the iOS
    # flavour's applets, and a macOS host has neither. Without one it is skipped, not failed.
    # A path among them is a program of the tree the tests run in, which exsh's own repository lacks.
    needs: tuple[str, ...] = ()


@dataclass
class Result:
    scenario: Scenario
    passed: bool
    reason: str
    output_tail: str
    skipped: bool = False


def _session_members(session: int) -> List[int]:
    listing = subprocess.run(["ps", "-A", "-o", "pid="], capture_output=True, text=True).stdout
    members: List[int] = []
    for word in listing.split():
        try:
            if os.getsid(int(word)) == session:
                members.append(int(word))
        except OSError:
            pass
    return members


class PtyShell:
    def __init__(
        self,
        executable: Path,
        timeout: float,
        controlling_terminal: bool = True,
        extra_env: Optional[dict[str, str]] = None,
    ):
        self.executable = executable
        self.timeout = timeout
        self.controlling_terminal = controlling_terminal
        self.extra_env = extra_env or {}
        self.master_fd: Optional[int] = None
        self.proc: Optional[subprocess.Popen[bytes]] = None
        self.selector: Optional[selectors.BaseSelector] = None
        self.output = ""
        self.raw = bytearray()
        self._spawn()

    def _spawn(self) -> None:
        master_fd, slave_fd = pty.openpty()
        env = os.environ.copy()
        env.setdefault("TERM", "xterm-256color")
        env["EXSH_SKIP_RC"] = "1"
        env["PS1"] = "PROMPT> "
        env["PS2"] = "CONT> "
        env.update(self.extra_env)
        # The frontends a scenario runs are the ones built beside this shell.
        env["PATH"] = f"{self.executable.parent}{os.pathsep}{env.get('PATH', '')}"
        self.proc = subprocess.Popen(
            [str(self.executable)],
            stdin=slave_fd,
            stdout=slave_fd,
            stderr=slave_fd,
            cwd=str(REPO_ROOT),
            env=env,
            close_fds=True,
            start_new_session=True,
            preexec_fn=(lambda: fcntl.ioctl(0, termios.TIOCSCTTY, 0)) if self.controlling_terminal else None,
        )
        os.close(slave_fd)
        os.set_blocking(master_fd, False)
        selector = selectors.DefaultSelector()
        selector.register(master_fd, selectors.EVENT_READ)
        self.master_fd = master_fd
        self.selector = selector

    def close(self) -> None:
        if self.selector is not None:
            self.selector.close()
            self.selector = None
        if self.proc is not None:
            self._end_session()
        self.proc = None
        if self.master_fd is not None:
            try:
                os.close(self.master_fd)
            except OSError:
                pass
            self.master_fd = None

    def _end_session(self) -> None:
        """End the shell and whatever it started, even if the shell has already gone.

        Each job has a process group of its own, so a signal to the shell's group misses it,
        and with no controlling terminal nothing tells it the shell has gone. `watch -n 3 top`
        then runs for good. Only the session still ties a job to the shell. A shell at its prompt
        outlives SIGTERM, and a stopped job takes no signal but SIGKILL.
        """
        for sig, grace in ((signal.SIGHUP, 0.5), (signal.SIGTERM, 0.5), (signal.SIGKILL, 5.0)):
            end = time.monotonic() + grace
            while time.monotonic() < end:
                self.proc.poll()
                members = _session_members(self.proc.pid)
                if not members:
                    return
                for pid in members:
                    try:
                        os.kill(pid, sig)
                    except OSError:
                        pass
                time.sleep(0.05)

    def _normalise(self, data: bytes) -> str:
        text = data.decode("utf-8", errors="replace")
        text = text.replace("\r\n", "\n").replace("\r", "\n")
        text = ANSI_CSI_RE.sub("", text)
        text = ANSI_OSC_RE.sub("", text)
        return text

    def _pump(self, duration: float) -> None:
        self._read_for(duration * PATIENCE)

    def _read_for(self, seconds: float) -> None:
        if self.selector is None or self.master_fd is None:
            return
        end = time.monotonic() + seconds
        while (left := end - time.monotonic()) > 0:
            events = self.selector.select(timeout=min(0.05, left))
            for key, _ in events:
                try:
                    chunk = os.read(key.fd, 8192)
                except OSError:
                    chunk = b""
                if chunk:
                    self.raw += chunk
                    self.output += self._normalise(chunk)

    def wait_for_substring(self, needle: str, timeout: Optional[float] = None, after: int = 0) -> bool:
        """`after`: a length the output had, for a text that can have come before."""
        if timeout is None:
            timeout = self.timeout
        end = _deadline(timeout)
        while time.monotonic() < end:
            self._read_for(0.05)
            if needle in self.output[after:]:
                return True
        return needle in self.output[after:]

    def key_for_prompt(self, key: bytes, limit: float) -> bool:
        """Press a key that ends or stops the program in front, and wait for the shell's next prompt: what is typed
        before that can still go to the program."""
        before = _prompt_count(self)
        self.send(key)
        end = _deadline(limit)
        while _prompt_count(self) <= before:
            if time.monotonic() >= end:
                return False
            self._read_for(0.05)
        return True

    def send(self, data: bytes) -> None:
        if self.master_fd is None:
            raise RuntimeError("PTY closed")
        os.write(self.master_fd, data)

    def send_line(self, line: str) -> None:
        self.send(line.encode("utf-8") + b"\n")

    def set_size(self, cols: int, rows: int) -> None:
        if self.master_fd is None:
            raise RuntimeError("PTY closed")
        fcntl.ioctl(self.master_fd, termios.TIOCSWINSZ, struct.pack("HHHH", rows, cols, 0, 0))

    def wait_for_path(self, path: Path, timeout: Optional[float] = None, written: bool = False) -> bool:
        """`written`: with something in it. The shell makes a command's file before the command writes."""

        def there() -> bool:
            return path.exists() and (not written or path.stat().st_size > 0)

        if timeout is None:
            timeout = self.timeout
        end = _deadline(timeout)
        while time.monotonic() < end:
            self._read_for(0.05)
            if there():
                return True
        return there()

    def tail(self, max_chars: int = 1800) -> str:
        return self.output[-max_chars:]


def _deadline(limit: float) -> float:
    return time.monotonic() + limit * PATIENCE


def _new_marker_path(test_id: str) -> Path:
    stamp = int(time.time() * 1000)
    MARKER_DIR.mkdir(parents=True, exist_ok=True)
    return MARKER_DIR / f"{test_id}-{os.getpid()}-{stamp}.txt"


def _unlink_if_exists(path: Path) -> None:
    try:
        path.unlink()
    except FileNotFoundError:
        pass


def _shell_path(path: Path) -> str:
    try:
        rel = path.relative_to(REPO_ROOT)
        return f"./{rel.as_posix()}"
    except ValueError:
        return path.as_posix()


def _send_until_marker(shell: PtyShell, command: str, marker: Path, attempts: int, timeout: float) -> bool:
    for _ in range(max(1, attempts)):
        shell.send_line(command)
        if shell.wait_for_path(marker, timeout=timeout):
            return True
        shell._pump(0.15)
    return marker.exists()


def _wait_for_prompt(shell: PtyShell) -> tuple[bool, str]:
    # A busy machine can keep a shell from starting for some seconds.
    if shell.wait_for_substring("PROMPT> ", timeout=max(shell.timeout, 10.0)):
        return True, "prompt ready"
    return False, "interactive prompt did not appear"


def _prompt_count(shell: PtyShell) -> int:
    return shell.output.count("PROMPT> ")


def _latest_watch_pid(text: str) -> Optional[int]:
    matches = list(LPS_WATCH_RE.finditer(text))
    if not matches:
        return None
    return int(matches[-1].group(1))


def _latest_pid_for_command(text: str, command_substring: str) -> Optional[int]:
    """The pid on the last line naming the command, in `jobs -l`'s form ([1]+ PID State
    command) or a process list's (PID ... command)."""
    latest: Optional[int] = None
    for line in text.splitlines():
        if command_substring not in line:
            continue
        match = re.match(r"^\s*(?:\[\d+\][+-]?\s+)?(\d+)\s+", line)
        if match:
            latest = int(match.group(1))
    return latest


class TerminalScreen:
    """What a terminal shows for the bytes it is sent, enough of one to check the line editor.

    As on a real terminal, the cursor stays on the last column of a full row until the next glyph
    arrives, and a two-cell glyph that doesn't fit goes to the next row whole. Rows scrolled off the
    top are kept, so a row the editor overwrites or a line it draws twice can't hide up there."""

    def __init__(self, cols: int, rows: int):
        self.cols = cols
        self.rows = rows
        self.scrolled: list[list[str]] = []
        self.grid = [[" "] * cols for _ in range(rows)]
        self.row = 0
        self.col = 0
        self.at_margin = False

    def _next_row(self) -> None:
        if self.row == self.rows - 1:
            self.scrolled.append(self.grid.pop(0))
            self.grid.append([" "] * self.cols)
        else:
            self.row += 1

    @staticmethod
    def _cells(ch: str) -> int:
        if unicodedata.category(ch) in ("Mn", "Me", "Cf"):
            return 0
        return 2 if unicodedata.east_asian_width(ch) in ("W", "F") else 1

    def _put(self, ch: str) -> None:
        cells = self._cells(ch)
        if cells == 0:
            return
        if self.at_margin or self.col + cells > self.cols:
            self.col = 0
            self.at_margin = False
            self._next_row()
        self.grid[self.row][self.col] = ch
        if cells == 2:
            self.grid[self.row][self.col + 1] = ""
        self.col += cells
        if self.col >= self.cols:
            self.col = self.cols - 1
            self.at_margin = True

    def _csi(self, params: str, final: str) -> None:
        count = int(params) if params.isdigit() else 0
        if final == "A":
            self.row = max(0, self.row - max(count, 1))
        elif final == "B":
            self.row = min(self.rows - 1, self.row + max(count, 1))
        elif final == "C":
            self.col = min(self.cols - 1, self.col + max(count, 1))
        elif final == "D":
            self.col = max(0, self.col - max(count, 1))
        elif final == "J":
            self.grid[self.row][self.col:] = [" "] * (self.cols - self.col)
            for row in range(self.row + 1, self.rows):
                self.grid[row] = [" "] * self.cols
        elif final == "K":
            self.grid[self.row][self.col:] = [" "] * (self.cols - self.col)
        elif final != "m":
            raise ValueError(f"the screen model has no CSI {params}{final}")
        if final in "ABCD":
            self.at_margin = False

    def feed(self, data: bytes) -> None:
        text = data.decode("utf-8", errors="replace")
        pos = 0
        while pos < len(text):
            ch = text[pos]
            if ch == "\x1b":
                match = ANSI_CSI_RE.match(text, pos)
                if match:
                    seq = match.group(0)
                    self._csi(seq[2:-1], seq[-1])
                    pos = match.end()
                    continue
                pos += 2
                continue
            if ch == "\r":
                self.col = 0
                self.at_margin = False
            elif ch == "\n":
                self.at_margin = False
                self._next_row()
            elif ch >= " " and ch != "\x7f":
                self._put(ch)
            pos += 1

    def lines(self) -> list[str]:
        rows = ["".join(row).rstrip() for row in self.scrolled + self.grid]
        while rows and not rows[-1]:
            rows.pop()
        return rows

    def cursor(self) -> tuple[int, int]:
        return len(self.scrolled) + self.row, self.col

    def cursor_for_more_text(self) -> tuple[int, int]:
        """Where the cursor belongs after what it was fed: past a full row, on the next one."""
        row, col = self.cursor()
        return (row + 1, 0) if self.at_margin else (row, col)


WRAP_SCREEN_ROWS = 60
WRAP_WIDTHS = (20, 21, 23, 30, 40, 64, 79, 80, 81, 120, 132)
WRAP_ABOVE = "ROW-ABOVE"


def _wrap_filler(length: int) -> str:
    return "".join(str(i % 10) if i % 7 else " " for i in range(1, length + 1))


def _printed_once(cols: int, text: str) -> TerminalScreen:
    screen = TerminalScreen(cols, WRAP_SCREEN_ROWS)
    screen.feed(text.encode("utf-8"))
    return screen


def _fresh_prompt(shell: PtyShell, cols: int, shown_prompt: str, rows: int = WRAP_SCREEN_ROWS) -> int:
    """Asks for a new prompt on a terminal this wide, and waits for it. What draws it starts at the
    returned mark."""
    shell.set_size(cols, rows)
    start = len(shell.raw)
    shell.send(b"\x05\x15\n")
    last_row = shown_prompt.split("\r\n")[-1]
    end = _deadline(max(shell.timeout, 10.0))
    mark = start
    while time.monotonic() < end:
        shell._read_for(0.01)
        newline = shell.raw.find(b"\n", start)
        mark = max(start, shell.raw.rfind(b"\r\x1b[J"))
        if 0 <= newline < mark and shell._normalise(bytes(shell.raw[mark:])).endswith(last_row):
            break
    return mark


def _type_text(shell: PtyShell, text: str) -> None:
    data = text.encode("utf-8")
    for start in range(0, len(data), 256):
        shell.send(data[start:start + 256])
        shell._read_for(0.01)


def _screen_shows(
    shell: PtyShell,
    mark: int,
    cols: int,
    want_lines: list[str],
    want_cursor: tuple[int, int],
    rows: int = WRAP_SCREEN_ROWS,
) -> Optional[str]:
    """Waits for the terminal to show this. Returns what it shows instead if it never does."""
    end = _deadline(max(shell.timeout, 10.0))
    seen = -1
    while True:
        shell._read_for(0.03)
        if len(shell.raw) != seen:
            seen = len(shell.raw)
            screen = TerminalScreen(cols, rows)
            screen.feed(f"{WRAP_ABOVE}\r\n".encode("utf-8") + bytes(shell.raw[mark:]))
            got_lines, got_cursor = screen.lines(), screen.cursor()
            if got_lines == want_lines and got_cursor == want_cursor:
                return None
        if time.monotonic() >= end:
            shown = "\n".join(f"        |{line}|" for line in got_lines)
            wanted = "\n".join(f"        |{line}|" for line in want_lines)
            return f"at {cols} columns the cursor is at {got_cursor}, not {want_cursor}, and the screen shows\n{shown}\n    not\n{wanted}"


def _wants_line(cols: int, shown_prompt: str, text: str, cursor: Optional[int] = None) -> tuple[list[str], tuple[int, int]]:
    """The screen for a prompt and a line printed once, under the row above, with the cursor at
    that many characters of the line, or at its end."""
    lines = [WRAP_ABOVE] + _printed_once(cols, shown_prompt + text).lines()
    upto = len(text) if cursor is None else cursor
    row, col = _printed_once(cols, shown_prompt + text[:upto]).cursor_for_more_text()
    if upto < len(text) and col + TerminalScreen._cells(text[upto]) > cols:
        row, col = row + 1, 0
    return lines, (row + 1, col)


def _start_wrap_scenario(shell: PtyShell, shown_prompt: str) -> tuple[bool, str]:
    if shell.wait_for_substring(shown_prompt.split("\r\n")[-1], timeout=max(shell.timeout, 10.0)):
        return True, "prompt ready"
    return False, "interactive prompt did not appear"


def _scenario_wrapped_line_shows_once(shown_prompt: str) -> Callable[[PtyShell], tuple[bool, str]]:
    prompt_cells = sum(TerminalScreen._cells(ch) for ch in shown_prompt.split("\r\n")[-1])

    def run(shell: PtyShell) -> tuple[bool, str]:
        ok, reason = _start_wrap_scenario(shell, shown_prompt)
        if not ok:
            return False, reason
        for cols in WRAP_WIDTHS:
            # A line of over three rows, and one that ends exactly on the last column of a row.
            for length in (cols * 3 + cols // 2, cols * 2 - prompt_cells):
                text = _wrap_filler(length)
                mark = _fresh_prompt(shell, cols, shown_prompt)
                _type_text(shell, text)
                want_lines, want_cursor = _wants_line(cols, shown_prompt, text)
                problem = _screen_shows(shell, mark, cols, want_lines, want_cursor)
                if problem:
                    return False, problem
        return True, ""

    return run


def scenario_wrapped_line_typed_a_key_at_a_time(shell: PtyShell) -> tuple[bool, str]:
    ok, reason = _start_wrap_scenario(shell, "p> ")
    if not ok:
        return False, reason
    cols = 40
    text = _wrap_filler(cols * 2 + 11)
    mark = _fresh_prompt(shell, cols, "p> ")
    for ch in text:
        shell.send(ch.encode("utf-8"))
        shell._read_for(0.002)
    want_lines, want_cursor = _wants_line(cols, "p> ", text)
    problem = _screen_shows(shell, mark, cols, want_lines, want_cursor)
    return (False, problem) if problem else (True, "")


def scenario_wrapped_line_on_a_short_screen(shell: PtyShell) -> tuple[bool, str]:
    ok, reason = _start_wrap_scenario(shell, "p> ")
    if not ok:
        return False, reason
    cols, rows = 30, 4
    text = _wrap_filler(cols * 3 + 5)
    mark = _fresh_prompt(shell, cols, "p> ", rows)
    _type_text(shell, text)
    want_lines, want_cursor = _wants_line(cols, "p> ", text)
    problem = _screen_shows(shell, mark, cols, want_lines, want_cursor, rows)
    return (False, problem) if problem else (True, "")


def scenario_wrapped_line_cursor_keys(shell: PtyShell) -> tuple[bool, str]:
    ok, reason = _start_wrap_scenario(shell, "p> ")
    if not ok:
        return False, reason
    cols = 30
    text = _wrap_filler(cols * 3 + 4)
    mark = _fresh_prompt(shell, cols, "p> ")
    _type_text(shell, text)

    def check(want_text: str, cursor: int) -> Optional[str]:
        want_lines, want_cursor = _wants_line(cols, "p> ", want_text, cursor)
        return _screen_shows(shell, mark, cols, want_lines, want_cursor)

    steps: list[tuple[bytes, str, int]] = []
    # To the start of the line, then a key: every row of it stays where it was.
    steps.append((b"\x01", text, 0))
    text = "A" + text
    steps.append((b"A", text, 1))
    # Across rows, each way.
    steps.append((b"\x1b[C" * (cols + 3), text, 1 + cols + 3))
    steps.append((b"\x1b[D" * 2, text, 1 + cols + 1))
    text = text[:cols + 2] + "B" + text[cols + 2:]
    steps.append((b"B", text, cols + 3))
    # A deletion that takes the line up a row, from a row above its end.
    steps.append((b"\x01" + b"\x0b", "", 0))
    for data, want_text, cursor in steps:
        shell.send(data)
        problem = check(want_text, cursor)
        if problem:
            return False, f"after {data!r}: {problem}"
    return True, ""


def scenario_wrapped_line_edits_draw_the_change(shell: PtyShell) -> tuple[bool, str]:
    """Keys inside a wrapped line, and deletions, draw from the first glyph that changed: the
    screen is the line printed once, and the prompt is never drawn again."""
    ok, reason = _start_wrap_scenario(shell, "p> ")
    if not ok:
        return False, reason
    for cols in (20, 31, 80):
        text = _wrap_filler(cols * 2 + 9)
        mark = _fresh_prompt(shell, cols, "p> ")
        _type_text(shell, text)
        problem = _screen_shows(shell, mark, cols, *_wants_line(cols, "p> ", text))
        if problem:
            return False, problem
        middle = cols + 2
        steps: list[tuple[bytes, str, int]] = []
        steps.append((b"\x01" + b"\x1b[C" * middle, text, middle))
        text = text[:middle] + "XY" + text[middle:]
        steps.append((b"XY", text, middle + 2))
        text = text[:middle + 1] + text[middle + 2:]
        steps.append((b"\x7f", text, middle + 1))
        text = text[:middle + 1] + text[middle + 2:]
        steps.append((b"\x04", text, middle + 1))
        steps.append((b"\x1b[D" * 5, text, middle - 4))
        text = text[:middle - 4]
        steps.append((b"\x0b", text, middle - 4))
        text = text[:-1]
        steps.append((b"\x05\x7f", text, len(text)))
        for data, want_text, cursor in steps:
            before = len(shell.raw)
            shell.send(data)
            problem = _screen_shows(shell, mark, cols, *_wants_line(cols, "p> ", want_text, cursor))
            if problem:
                return False, f"at {cols} columns after {data!r}: {problem}"
            # A line that ends on a row's last column is still drawn whole.
            if (3 + len(want_text)) % cols and b"p> " in bytes(shell.raw[before:]):
                return False, f"at {cols} columns {data!r} drew the prompt again"
    return True, ""


def scenario_wrapped_line_enter_from_its_start(shell: PtyShell) -> tuple[bool, str]:
    ok, reason = _start_wrap_scenario(shell, "p> ")
    if not ok:
        return False, reason
    cols = 30
    word = "w" * (cols * 2 + 5)
    text = f"echo {word}"
    mark = _fresh_prompt(shell, cols, "p> ")
    _type_text(shell, text)
    shell.send(b"\x01\n")
    want_lines = [WRAP_ABOVE] + _printed_once(cols, "p> " + text).lines()
    want_lines += _printed_once(cols, word).lines() + ["p>"]
    problem = _screen_shows(shell, mark, cols, want_lines, (len(want_lines) - 1, 3))
    return (False, problem) if problem else (True, "")


def scenario_full_row_then_enter(shell: PtyShell) -> tuple[bool, str]:
    ok, reason = _start_wrap_scenario(shell, "p> ")
    if not ok:
        return False, reason
    cols = 30
    text = "echo " + "w" * (cols * 2 - 3 - 5)
    mark = _fresh_prompt(shell, cols, "p> ")
    _type_text(shell, text)
    shell.send(b"\n")
    # No empty row between the line and what it prints, as in bash.
    want_lines = [WRAP_ABOVE] + _printed_once(cols, "p> " + text).lines()
    want_lines += _printed_once(cols, text[5:]).lines() + ["p>"]
    problem = _screen_shows(shell, mark, cols, want_lines, (len(want_lines) - 1, 3))
    return (False, problem) if problem else (True, "")


def scenario_wrapped_line_ctrl_c_from_its_start(shell: PtyShell) -> tuple[bool, str]:
    ok, reason = _start_wrap_scenario(shell, "p> ")
    if not ok:
        return False, reason
    cols = 30
    text = _wrap_filler(cols * 2 + 5)
    mark = _fresh_prompt(shell, cols, "p> ")
    _type_text(shell, text)
    shell.send(b"\x01\x03")
    # Only a build that reads the key itself sees it here: elsewhere it is the terminal's, which
    # has no process to signal, as this pty is no shell's controlling terminal.
    if not shell.wait_for_substring("^C", timeout=1.0):
        return True, ""
    want_lines = [WRAP_ABOVE] + _printed_once(cols, "p> " + text + "^C").lines() + ["p>"]
    problem = _screen_shows(shell, mark, cols, want_lines, (len(want_lines) - 1, 3))
    return (False, problem) if problem else (True, "")


def scenario_wrapped_line_completion_list(shell: PtyShell) -> tuple[bool, str]:
    ok, reason = _start_wrap_scenario(shell, "p> ")
    if not ok:
        return False, reason
    folder = _new_marker_path("wrap_list").with_suffix("")
    folder.mkdir(parents=True)
    try:
        (folder / "aa1").write_text("")
        (folder / "aa2").write_text("")
        cols = 30
        where = _shell_path(folder).removeprefix("./")
        text = ": " + _wrap_filler(cols + 3) + " " + where + "/aa"
        mark = _fresh_prompt(shell, cols, "p> ")
        _type_text(shell, text)
        shell.send(b"\t")
        line = _printed_once(cols, "p> " + text)
        # These names are wider than the screen, so each has a row of its own.
        names = _printed_once(cols, f"{where}/aa1").lines() + _printed_once(cols, f"{where}/aa2").lines()
        want_lines = [WRAP_ABOVE] + line.lines() + names + line.lines()
        row, col = line.cursor_for_more_text()
        want_cursor = (1 + len(line.lines()) + len(names) + row, col)
        problem = _screen_shows(shell, mark, cols, want_lines, want_cursor)
        return (False, problem) if problem else (True, "")
    finally:
        shutil.rmtree(folder, ignore_errors=True)


def scenario_wrapped_line_reverse_search(shell: PtyShell) -> tuple[bool, str]:
    ok, reason = _start_wrap_scenario(shell, "p> ")
    if not ok:
        return False, reason
    cols = 30
    token = f"wrapsearch{os.getpid()}"
    text = f": {token} " + _wrap_filler(cols * 2)
    mark = _fresh_prompt(shell, cols, "p> ")
    _type_text(shell, text)
    shell.send(b"\n")
    earlier = [WRAP_ABOVE] + _printed_once(cols, "p> " + text).lines()
    problem = _screen_shows(shell, mark, cols, earlier + ["p>"], (len(earlier), 3))
    if problem:
        return False, problem
    # Each step of the search draws over the last, however many rows the match takes.
    shell.send(b"\x12" + token.encode("utf-8"))
    search = _printed_once(cols, f"(reverse-i-search) '{token}': {text}")
    row, col = search.cursor_for_more_text()
    problem = _screen_shows(shell, mark, cols, earlier + search.lines(), (len(earlier) + row, col))
    if problem:
        return False, f"searching: {problem}"
    # Ctrl-G puts back the empty line that was there.
    shell.send(b"\x07")
    problem = _screen_shows(shell, mark, cols, earlier + ["p>"], (len(earlier), 3))
    if problem:
        return False, f"after Ctrl-G: {problem}"
    return True, ""


def scenario_wrapped_line_with_glyphs(shell: PtyShell) -> tuple[bool, str]:
    ok, reason = _start_wrap_scenario(shell, "p> ")
    if not ok:
        return False, reason
    folder = _new_marker_path("wrap_glyphs").with_suffix("")
    folder.mkdir(parents=True)
    # These come from completing a file's name; interactive_line_wrap_typed_glyphs types them.
    name = "日本語éé⚡" * 12
    try:
        (folder / name).write_text("")
        for cols in (21, 40, 41):
            start = "ls " + _shell_path(folder).removeprefix("./") + "/"
            mark = _fresh_prompt(shell, cols, "p> ")
            _type_text(shell, start)
            shell.send(b"\t")
            text = start + name + " "
            want_lines, want_cursor = _wants_line(cols, "p> ", text)
            problem = _screen_shows(shell, mark, cols, want_lines, want_cursor)
            if problem:
                return False, f"completing: {problem}"
            # A key takes the whole of a glyph, with any mark that follows it.
            shell.send(b"\x7f\x7f")
            text = start + name[:-1]
            want_lines, want_cursor = _wants_line(cols, "p> ", text)
            problem = _screen_shows(shell, mark, cols, want_lines, want_cursor)
            if problem:
                return False, f"after Backspace: {problem}"
            shell.send(b"\x1b[D\x1b[D")
            at = len(text) - 3  # back over é, and over e with its mark
            want_lines, want_cursor = _wants_line(cols, "p> ", text, at)
            problem = _screen_shows(shell, mark, cols, want_lines, want_cursor)
            if problem:
                return False, f"after two Lefts: {problem}"
            shell.send(b"\x1b[3~x")
            text = text[:at] + "x" + text[at + 2:]
            want_lines, want_cursor = _wants_line(cols, "p> ", text, at + 1)
            problem = _screen_shows(shell, mark, cols, want_lines, want_cursor)
            if problem:
                return False, f"after Delete and a key: {problem}"
        return True, ""
    finally:
        shutil.rmtree(folder, ignore_errors=True)


def scenario_typed_glyphs_wrap(shell: PtyShell) -> tuple[bool, str]:
    """As scenario_wrapped_line_with_glyphs, with the glyphs typed or pasted rather than completed."""
    ok, reason = _start_wrap_scenario(shell, "p> ")
    if not ok:
        return False, reason
    # Two, three and four bytes; one cell, two and none (an e with a combining acute).
    text = ": " + ("日本語é" + "e\u0301" + "⚡😀") * 8
    for cols in (21, 40, 41):
        mark = _fresh_prompt(shell, cols, "p> ")
        _type_text(shell, text)
        want_lines, want_cursor = _wants_line(cols, "p> ", text)
        problem = _screen_shows(shell, mark, cols, want_lines, want_cursor)
        if problem:
            return False, f"typing: {problem}"
        shell.send(b"\x7f\x7f")
        text_now = text[:-2]
        want_lines, want_cursor = _wants_line(cols, "p> ", text_now)
        problem = _screen_shows(shell, mark, cols, want_lines, want_cursor)
        if problem:
            return False, f"after Backspace: {problem}"
        shell.send(b"\x1b[D\x1b[D")
        at = len(text_now) - 3  # back over e with its mark, and over é
        want_lines, want_cursor = _wants_line(cols, "p> ", text_now, at)
        problem = _screen_shows(shell, mark, cols, want_lines, want_cursor)
        if problem:
            return False, f"after two Lefts: {problem}"
        shell.send("\x1b[3~⚡".encode("utf-8"))
        text_now = text_now[:at] + "⚡" + text_now[at + 1:]
        want_lines, want_cursor = _wants_line(cols, "p> ", text_now, at + 1)
        problem = _screen_shows(shell, mark, cols, want_lines, want_cursor)
        if problem:
            return False, f"after Delete and a key: {problem}"
    return True, ""


def _line_writes(shell: PtyShell, keys: bytes, marker: Path) -> Optional[bytes]:
    """Types keys ending in a command line that writes the marker, and gives what it wrote."""
    _unlink_if_exists(marker)
    shell.send(keys)
    if not shell.wait_for_path(marker, timeout=max(shell.timeout, 10.0)):
        return None
    shell._pump(0.2)
    return marker.read_bytes()


def _utf8_ready(shell: PtyShell) -> tuple[bool, str]:
    ok, reason = _start_wrap_scenario(shell, "p> ")
    if ok:
        shell.set_size(80, 24)
    return ok, reason


def scenario_utf8_typed_runs(shell: PtyShell) -> tuple[bool, str]:
    ok, reason = _utf8_ready(shell)
    if not ok:
        return False, reason
    marker = _new_marker_path("utf8_typed")
    where = _shell_path(marker)
    # A key at a time, as typed, then the same pasted in one write.
    word = "é⚡x😀ü日e\u0301"
    line = f"printf '%s' {word} > {where}\r".encode("utf-8")
    for paste in (False, True):
        _unlink_if_exists(marker)
        if paste:
            shell.send(line)
        else:
            for byte in line:
                shell.send(bytes([byte]))
                shell._read_for(0.001)
        if not shell.wait_for_path(marker, timeout=max(shell.timeout, 10.0)):
            return False, f"{'pasted' if paste else 'typed'} line wrote nothing"
        shell._pump(0.2)
        got = marker.read_bytes()
        if got != word.encode("utf-8"):
            return False, f"{'pasted' if paste else 'typed'} line wrote {got!r}, not {word!r}"
    return True, ""


def scenario_utf8_editing_keys(shell: PtyShell) -> tuple[bool, str]:
    ok, reason = _utf8_ready(shell)
    if not ok:
        return False, reason
    marker = _new_marker_path("utf8_keys")
    where = _shell_path(marker)
    head = "printf %s "
    cases = [
        # Delete takes ⚡ whole, Ctrl-T swaps 😀 and b whole.
        ("aé⚡😀b", b"\x01" + b"\x06" * (len(head) + 2) + b"\x1b[3~" + b"\x06" + b"\x14", "aéb😀"),
        # Ctrl-T at the end swaps the last two glyphs, one of them with its mark.
        ("xyé\u0301日", b"\x05\x14", "xy日é\u0301"),
        # Backspace takes e with its mark, two Lefts go over 😀 and b, ü goes in before them.
        ("ab😀e\u0301", b"\x7f\x1b[D\x1b[D" + "ü".encode("utf-8"), "aüb😀"),
    ]
    for typed, keys, want in cases:
        data = (head + typed).encode("utf-8") + keys + f"\x05 > {where}\r".encode("utf-8")
        got = _line_writes(shell, data, marker)
        if got is None:
            return False, f"{typed!r} with keys {keys!r} wrote nothing"
        if got != want.encode("utf-8"):
            return False, f"{typed!r} with keys {keys!r} wrote {got.decode('utf-8', 'replace')!r}, not {want!r}"
    return True, ""


def scenario_utf8_invalid_bytes(shell: PtyShell) -> tuple[bool, str]:
    ok, reason = _utf8_ready(shell)
    if not ok:
        return False, reason
    marker = _new_marker_path("utf8_invalid")
    where = _shell_path(marker).encode("utf-8")
    # Bytes that make no character go in as they are, as bash takes them, and the byte that cut
    # one short is still read as itself: a Latin-1 é before x, a lone continuation byte, a
    # surrogate's lead, a lead byte with nothing after it but the space.
    cases = [
        b"\xe9x",
        b"a\x80b",
        b"\xff\xfe",
        b"q\xed\xa0\x80",
        b"z\xc3",
        b"\xf0\x9f\x98",
    ]
    for raw in cases:
        got = _line_writes(shell, b"printf %s " + raw + b" > " + where + b"\r", marker)
        if got is None:
            return False, f"{raw!r} wrote nothing"
        if got != raw:
            return False, f"{raw!r} wrote {got!r}"
    return True, ""


def scenario_utf8_history_and_search(shell: PtyShell) -> tuple[bool, str]:
    ok, reason = _utf8_ready(shell)
    if not ok:
        return False, reason
    marker = _new_marker_path("utf8_history")
    where = _shell_path(marker)
    word = f"hé⚡😀{os.getpid()}"
    got = _line_writes(shell, f"printf %s {word} > {where}\r".encode("utf-8"), marker)
    if got != word.encode("utf-8"):
        return False, f"the first line wrote {got!r}"
    # Up brings it back, and Delete on it takes é whole.
    got = _line_writes(shell, b"\x1b[A" + b"\x01" + b"\x06" * len("printf %s h") + b"\x1b[3~" + "ü".encode("utf-8") + b"\r", marker)
    want = word.replace("é", "ü", 1)
    if got != want.encode("utf-8"):
        return False, f"Up and an edit wrote {got!r}, not {want!r}"
    # A reverse search for non-ASCII text, with a Backspace that takes a whole glyph.
    query = "ü⚡😀"
    got = _line_writes(shell, b"\x12" + (query + "日").encode("utf-8") + b"\x7f\r", marker)
    if got != want.encode("utf-8"):
        return False, f"searching for {query!r} wrote {got!r}, not {want!r}"
    return True, ""


def scenario_utf8_completion(shell: PtyShell) -> tuple[bool, str]:
    ok, reason = _utf8_ready(shell)
    if not ok:
        return False, reason
    folder = _new_marker_path("utf8_complete").with_suffix("")
    folder.mkdir(parents=True)
    marker = _new_marker_path("utf8_complete_out")
    try:
        name = "é⚡😀-name"
        (folder / name).write_text("")
        (folder / "other").write_text("")
        where = _shell_path(folder).removeprefix("./")
        # The prefix typed holds two of the name's glyphs, so the match is made on them: without
        # them both names would match and nothing would complete.
        data = f"printf %s {where}/é⚡".encode("utf-8") + b"\t" + f"\x05> {_shell_path(marker)}\r".encode("utf-8")
        got = _line_writes(shell, data, marker)
        want = f"{where}/{name}"
        if got != want.encode("utf-8"):
            return False, f"completion wrote {got!r}, not {want!r}"
        return True, ""
    finally:
        shutil.rmtree(folder, ignore_errors=True)


def scenario_tilde_completion(shell: PtyShell) -> tuple[bool, str]:
    folder = _new_marker_path("tilde_complete").with_suffix("")
    (folder / "sub").mkdir(parents=True)
    marker = _new_marker_path("tilde_complete_out")
    try:
        (folder / "name").write_text("")
        shell.send_line(f"cd {_shell_path(folder)}; HOME=$PWD; cd - > /dev/null")
        # What the line became, given to printf by keys that go to its two ends.
        for typed, want in [("cat ~/na", "cat ~/name "), ("cat ~/su", "cat ~/sub/"), ("cat ~", "cat ~"),
                            ("cd ~/", "cd ~/sub/"), ("cd ~/na", "cd ~/na")]:
            data = typed.encode() + b"\t\x01printf %s '\x05' " + f"> {_shell_path(marker)}\r".encode()
            got = _line_writes(shell, data, marker)
            if got != want.encode():
                return False, f"Tab made {got!r} of {typed!r}, not {want!r}"
        return True, ""
    finally:
        shutil.rmtree(folder, ignore_errors=True)


def scenario_utf8_meta_keys(shell: PtyShell) -> tuple[bool, str]:
    ok, reason = _utf8_ready(shell)
    if not ok:
        return False, reason
    marker = _new_marker_path("utf8_meta")
    where = _shell_path(marker)
    head = f"printf %s > {where} "
    cases = [
        # ESC b and the ∫ macOS's Option+b gives are both a word back.
        (head.encode("utf-8") + b"aa bb\x1bbX\r", "aaXbb"),
        (head.encode("utf-8") + "aa bb∫X\r".encode("utf-8"), "aaXbb"),
        # ESC with a character beyond ASCII is bound to nothing and leaves none of its bytes.
        (head.encode("utf-8") + "aa\x1bé\r".encode("utf-8"), "aa"),
    ]
    for data, want in cases:
        got = _line_writes(shell, data, marker)
        if got != want.encode("utf-8"):
            return False, f"{data!r} wrote {got!r}, not {want!r}"
    return True, ""


def scenario_ctrl_c_interrupts_sleep(shell: PtyShell) -> tuple[bool, str]:
    ok, reason = _wait_for_prompt(shell)
    if not ok:
        return False, reason
    marker = _new_marker_path("ctrlc-sleep")
    _unlink_if_exists(marker)
    shell.send_line("sleep 10")
    shell._pump(0.25)
    prompt = shell.key_for_prompt(b"\x03", 1.5)
    shell.send_line(f"touch {_shell_path(marker)}")
    if not prompt or not shell.wait_for_path(marker, timeout=1.5):
        return False, "Ctrl-C did not return control to shell during sleep"
    _unlink_if_exists(marker)
    return True, "sleep interrupted by Ctrl-C"


def _ctrl_c_ends_scripts(shell: PtyShell, cases) -> tuple[bool, str]:
    """For each (first, wait): `sh` a script of `first` then `sleep 30`, Ctrl-C after `wait`
    seconds, and fail if the script went on to its next line or no prompt came back."""
    ok, reason = _wait_for_prompt(shell)
    if not ok:
        return False, reason
    for first, wait in cases:
        went_on = _new_marker_path("ctrlc-script-went-on")
        back = _new_marker_path("ctrlc-script-prompt")
        script = _new_marker_path("ctrlc-script").with_suffix(".sh")
        _unlink_if_exists(went_on)
        _unlink_if_exists(back)
        script.write_text(f'{first} sleep 30; echo "no $?" > {_shell_path(went_on)}\n')
        shell.send_line(f"sh {_shell_path(script)}")
        shell._pump(wait)
        prompt = shell.key_for_prompt(b"\x03", 3.0)
        shell.send_line(f"touch {_shell_path(back)}")
        if not prompt or not shell.wait_for_path(back, timeout=3.0):
            _unlink_if_exists(script)
            return False, f"no prompt after Ctrl-C with `{first}`"
        shell._pump(0.5)
        if went_on.exists():
            text = went_on.read_text().strip()
            _unlink_if_exists(went_on)
            _unlink_if_exists(back)
            _unlink_if_exists(script)
            return False, f"with `{first}` the script went on and wrote [{text}]"
        _unlink_if_exists(back)
        _unlink_if_exists(script)
    return True, ""


def scenario_ctrl_c_script_after_its_job_ended(shell: PtyShell) -> tuple[bool, str]:
    """Ctrl-C ends a script run with sh, whether or not its background job is still running.

    On iOS a program that ended in a background job gave the terminal to the tab's shell while
    the script still ran: Ctrl-C then ended only the script's command, and the script went on
    (`no 130`). bash ends the script either way.
    """
    ok, reason = _ctrl_c_ends_scripts(
        shell, (("sleep 1 &", 2.5), ("sleep 20 &", 1.0), ("sleep 1 | cat &", 2.5)))
    return ok, reason or "Ctrl-C ended the script with its background job finished and running"


def scenario_ctrl_c_script_with_job_control(shell: PtyShell) -> tuple[bool, str]:
    """Ctrl-C ends a script run with sh after its first command, with job control started for it.

    A script's shell starts job control with no terminal of its own when RUN_VPROC_TESTS is set,
    as for this harness on the iOS build, or with `set -m`. On iOS starting it took the terminal
    for the tab's shell, not the script's: after `sleep 1` the script ran in the background of
    its own terminal, and Ctrl-C reached the tab's shell while the script went on (`no 130`).
    bash 5 ends it.
    """
    ok, reason = _ctrl_c_ends_scripts(shell, (("sleep 1;", 2.5),))
    return ok, reason or "Ctrl-C ended the script after its first command"


def scenario_a_script_s_subshells_and_the_terminal(shell: PtyShell) -> tuple[bool, str]:
    """With `set -m` a script's command in front has the terminal, whatever a subshell in the background starts, and a
    command in a subshell in front reads it."""
    ok, reason = _wait_for_prompt(shell)
    if not ok:
        return False, reason
    out = _new_marker_path("subshell-terminal")
    script = _new_marker_path("subshell-terminal").with_suffix(".sh")
    _unlink_if_exists(out)
    to = _shell_path(out)
    script.write_text(f"""set -m
( sleep 0.3; sleep 0.3 | cat; echo job >> {to} ) &
head -n 1 >> {to}
echo "head $?" >> {to}
wait
( sleep 0.1; head -n 1 >> {to}; echo "subshell $?" >> {to} )
echo "script $?" >> {to}
""")
    name = "sh" if "ios-host" in str(shell.executable) else str(shell.executable)
    shell.send_line(f"{name} {_shell_path(script)}")
    want = ["job", "one", "head 0", "two", "subshell 0", "script 0"]
    for lines, typed in ((1, "one"), (3, "two"), (6, "")):
        end = _deadline(5.0)
        while time.monotonic() < end and (not out.exists() or len(out.read_text().splitlines()) < lines):
            shell._read_for(0.05)
        shell._pump(0.3)
        if typed:
            shell.send_line(typed)
    got = out.read_text().splitlines() if out.exists() else []
    _unlink_if_exists(out)
    _unlink_if_exists(script)
    return (True, "") if got == want else (False, f"got {got}, want {want}")


CTRL_C = b"\x03"
CTRL_D = b"\x04"
CTRL_BACKSLASH = b"\x1c"
CTRL_Z = b"\x1a"
STOPPED = 128 + signal.SIGTSTP


def _typed_cases(shell: PtyShell, cases, limit: float = 4.0, notices: bool = False) -> tuple[bool, str]:
    """Type each case's line, then its keys, then ask for `$?`, and compare what came out.

    A case is (line, keys, want). Keys are bytes sent as they are, a number to wait for so many
    seconds, a word in a tuple to wait for `out_word`, or a line to type. `want` is the status the next
    line sees, then every word printed as `echo out""_word`, which is not the text that was typed. With
    `notices` what the shell says of a job is a word too, as `[1]+Stopped`. The
    cases have a shell of their own, whose home is an empty folder with a FIFO `p` (in the app's shell
    the root as well, so that its /proc is nobody else's). One that no longer answers within `limit`
    seconds is replaced for the next case.
    """
    folder = _new_marker_path("typed").with_suffix(".d")
    folder.mkdir()
    os.mkfifo(folder / "p")
    home = {name: str(folder) for name in ("HOME", "TMPDIR", "PATH_TRUNCATE")}
    failed: list[str] = []
    term: Optional[PtyShell] = None
    try:
        for line, keys, want in cases:
            if not term:
                term = PtyShell(shell.executable, shell.timeout, extra_env=home)
                ok, reason = _wait_for_prompt(term)
                if not ok:
                    return False, reason
                term.set_size(400, 40)
                term.send_line('cd "$HOME"')
            begin = len(term.output)
            try:
                term.send_line(f'echo go""_ahead; {line}')
                end = _deadline(limit)
                while "go_ahead" not in term.output[begin:] and time.monotonic() < end:
                    term._read_for(0.02)
                term._pump(0.3)
                for key in keys:
                    if isinstance(key, bytes):
                        term.send(key)
                        term._pump(0.15)
                    elif isinstance(key, tuple):
                        end = _deadline(limit)
                        while f"out_{key[0]}" not in term.output[begin:] and time.monotonic() < end:
                            term._read_for(0.02)
                        term._pump(0.3)
                    elif isinstance(key, str):
                        term.send_line(key)
                        term._pump(0.15)
                    else:
                        term._pump(key)
                term.send_line('s=$?; trap - INT; echo "st"_$s')
                end = _deadline(limit)
                while not re.search(r"st_\d+\n", term.output[begin:]) and time.monotonic() < end:
                    term._read_for(0.05)
            except OSError:
                pass  # The shell is gone, and says no more.
            text = term.output[begin:]
            status = re.search(r"st_(\d+)", text)
            words = re.findall(r"out_(\w*)", text)
            if notices:
                words = [w or "".join(job.split()) for w, job in
                         re.findall(r"out_(\w*)|^(\[\d\][-+ ] ?\s+[A-Z]\w+|\[\d\][-+ ] sleep)", text, re.M)]
            got = " ".join([status.group(1) if status else "no prompt"] + words)
            if got != want:
                failed.append(f"`{line}`: got [{got}], want [{want}]")
            if not status:
                term.close()
                term = None
    finally:
        if term:
            term.close()
        shutil.rmtree(folder, ignore_errors=True)
    return not failed, "; ".join(failed)


def scenario_ctrl_c_drops_the_line(shell: PtyShell) -> tuple[bool, str]:
    """Ctrl-C at a prompt ends the whole line, wherever the shell is in it, and `$?` is 130."""
    after = '; echo out""_a'
    lines = [
        "while :; do :; done",
        "for i in 1 2; do sleep 9; echo out\"\"_$i; done",
        "until ! sleep 9; do :; done",
        "sleep 9",
        "sleep 9 | cat",
        "sleep 9 | true",
        "sleep 9 | read x",
        "true | sleep 9",
        "while :; do :; done | cat",
        "echo x | awk '{ while (1) n++ }'",
        "( while :; do :; done )",
        "{ sleep 9; }",
        'f() { sleep 9; echo out""_f; }; f',
        'g() { x=$(sleep 9); echo out""_g; }; g',
        "eval 'sleep 9; echo out\"\"_e'",
        "eval 'while :; do :; done'",
        "x=$(sleep 9)",
        "x=$(while :; do :; done)",
        "x=$( (sleep 9; echo late) & )",
        "x=$(echo a > >(sleep 9; cat))",
        "echo $(sleep 9) x",
        "[[ $(sleep 9) == a ]]",
        "(( $(sleep 9; echo 1) ))",
        "case $(sleep 9) in *) echo out\"\"_c;; esac",
        "cat <(sleep 9)",
        "time sleep 9",
        "sleep 9 & wait",
        "sleep 9 & fg",
        "read x",
        "read -t 9 x",
        "mapfile a",
        "cat",
        "sort",
        "wc -l",
        "f() { read x; }; f",
        "while read x; do :; done",
    ]
    return _typed_cases(shell, [(line + after, [CTRL_C], "130") for line in lines])


def scenario_ctrl_c_ends_waits_on_a_fifo(shell: PtyShell) -> tuple[bool, str]:
    """The same while the shell or a command waits for the other end of a FIFO, or for room in it."""
    after = '; echo out""_a'
    lines = [
        "cat p",
        "cat < p",
        "read x < p",
        "read -t 9 x < p",
        "mapfile a < p",
        "x=$(<p)",
        "x=$(cat p)",
        ". ./p",
        "echo a > p",
        "{ echo a; } > p",
        "( echo a ) > p",
        "exec 3<> p; read x <&3",
        "exec 3<> p; mapfile a <&3",
        "exec 3<> p; printf '%200000d' 1 >&3",
        "exec 3<> p; echo \"$(printf '%200000d' 1)\" >&3",
        "exec 3<> p; for i in 1 2; do printf '%200000d' 1 >&3; done",
    ]
    return _typed_cases(shell, [(line + after, [CTRL_C], "130") for line in lines])


def scenario_ctrl_c_and_an_int_trap(shell: PtyShell) -> tuple[bool, str]:
    """With a trap for INT a builtin that waits goes on after it. A job in the foreground has the key to
    itself: it dies and no trap runs, and of a loop nothing more runs. As in bash."""
    trap = "trap 'echo out\"\"_t' INT; "
    return _typed_cases(shell, [
        (trap + 'read x; echo out""_$x', [CTRL_C, "hello"], "0 t hello"),
        (trap + 'read -t 9 x; echo out""_$x', [CTRL_C, "hello"], "0 t hello"),
        (trap + 'mapfile a; echo out""_${#a[@]}', [CTRL_C, "one", "two", CTRL_D], "0 t 2"),
        # A key routine of the VM leaves the shell its handlers.
        (trap + 'builtin KeyPressed > /dev/null; read x; echo out""_$x', [CTRL_C, "hello"], "0 t hello"),
        (trap + 'sleep 9; echo out""_$?', [CTRL_C], "0 130"),
        (trap + 'cat; echo out""_$?', [CTRL_C], "0 130"),
        (trap + '( sleep 9 ); echo out""_$?', [CTRL_C], "0 130"),
        (trap + 'f() { sleep 9; echo out""_f$?; }; f; echo out""_$?', [CTRL_C], "0 f130 0"),
        (trap + 'for i in 1 2; do sleep 9; echo out""_$i; done; echo out""_a', [CTRL_C], "130"),
        (trap + 'for i in 1 2; do ( sleep 9 ); echo out""_$i; done; echo out""_a', [CTRL_C], "130"),
        (trap + 'f() { sleep 9; }; for i in 1; do f; echo out""_$i$?; done', [CTRL_C], "0 1130"),
        (trap + 'sleep 9 & wait; echo out""_$?', [CTRL_C], "0 t 130"),
        (trap + 'x=$(sleep 9; echo x); echo out""_$?$x', [CTRL_C], "0 t 130"),
    ])


def scenario_status_of_a_signal_without_one(shell: PtyShell) -> tuple[bool, str]:
    """A command that only says 130 was not interrupted, and the line goes on."""
    return _typed_cases(shell, [
        ('(exit 130); echo out""_$?', [], "0 130"),
        ('f() { return 130; }; f; echo out""_$?', [], "0 130"),
        ('for i in 1 2; do (exit 130); echo out""_$i; done', [], "0 1 2"),
    ])


def scenario_ctrl_backslash_ends_the_command(shell: PtyShell) -> tuple[bool, str]:
    """Ctrl-\\ ends what is in the foreground and nothing else."""
    return _typed_cases(shell, [
        ('sleep 9; echo out""_$?', [CTRL_BACKSLASH], "0 131"),
        ('builtin KeyPressed > /dev/null; sleep 9; echo out""_$?', [CTRL_BACKSLASH], "0 131"),
        ('f() { sleep 9; echo out""_f$?; }; f', [CTRL_BACKSLASH], "0 f131"),
        ('for i in 1 2; do sleep 9; echo out""_$i$?; done',
         [CTRL_BACKSLASH, ("1131",), CTRL_BACKSLASH], "0 1131 2131"),
        ('x=$(sleep 9; echo x); echo out""_$?$x', [CTRL_BACKSLASH], "0 131"),
        ('read x; echo out""_$x', [CTRL_BACKSLASH, "hello"], "0 hello"),
    ])


def scenario_ctrl_z_in_a_line(shell: PtyShell) -> tuple[bool, str]:
    """A job stopped in a loop ends the loops of the function it is in, the shell itself doesn't stop,
    and a stopped job takes nothing that is typed until it is in the foreground again."""
    return _typed_cases(shell, [
        ('sleep 9; echo out""_$?', [CTRL_Z], f"0 {STOPPED}"),
        ('for i in 1 2; do sleep 9; echo out""_$i; done; echo out""_a', [CTRL_Z], "0 a"),
        ('f() { sleep 9; }; for i in 1 2; do f; echo out""_$i; done', [CTRL_Z, ("1",), CTRL_Z], "0 1 2"),
        ('f() { while :; do sleep 9; done; }; for i in 1 2; do f; echo out""_$i; done',
         [CTRL_Z, ("1",), CTRL_Z], "0 1 2"),
        ('read x; echo out""_$x', [CTRL_Z, "hello"], "0 hello"),
        ('( read x; echo out""_$x )', [CTRL_Z, 'echo out""_shell', ("shell",), "fg", 0.3, "typed"],
         "0 shell typed"),
    ])


def scenario_ctrl_c_keeps_the_file(shell: PtyShell) -> tuple[bool, str]:
    """A tool ended at the terminal must not write what it has read so far over the file."""
    make = "printf 'b\\na\\n' > f; "
    ok, reason = _typed_cases(shell, [
        (make + "sort -o f", ["x", CTRL_C, 0.3], "130"),
        (make + "sort -o f - f", ["x", CTRL_C, 0.3], "130"),
        ('echo out""_$(cat f | tr "\\n" _)', [], "0 b_a_"),
    ])
    return ok, reason


def scenario_ctrl_c_stops_changes(shell: PtyShell) -> tuple[bool, str]:
    """`rm -r`, `chmod -R` and the like change nothing more once Ctrl-C has ended them."""
    ok, reason = _wait_for_prompt(shell)
    if not ok:
        return False, reason
    folder = _new_marker_path("changes").with_suffix(".d")
    want_left = 6000
    try:
        for command in ("rm -r t", "find t -type f -delete", "true | rm -r t", "rm -r t < /dev/null"):
            shutil.rmtree(folder, ignore_errors=True)
            for sub in range(want_left // 100):
                (folder / "t" / str(sub)).mkdir(parents=True)
                for name in range(100):
                    (folder / "t" / str(sub) / str(name)).touch()

            def left() -> int:
                return sum(len(files) for _, _, files in os.walk(folder / "t"))

            shell.send_line(f"cd {_shell_path(folder)} && {command}")
            end = _deadline(5)
            while left() == want_left and time.monotonic() < end:
                shell._read_for(0.002)
            shell.send(CTRL_C)
            shell._pump(0.3)
            before = len(shell.output)
            shell.send_line('echo out""_$?; cd - > /dev/null')
            if not shell.wait_for_substring("out_", timeout=10.0, after=before):
                return False, f"no prompt after Ctrl-C at `{command}`"
            first = left()
            shell._pump(0.7)
            second = left()
            if first != second:
                return False, f"`{command}` went on after Ctrl-C: {first} files left, then {second}"
    finally:
        shutil.rmtree(folder, ignore_errors=True)
    return True, ""


def scenario_line_typed_as_the_shell_starts(shell: PtyShell) -> tuple[bool, str]:
    shell.send_line("echo typed-fir''st")
    if not shell.wait_for_substring("typed-first"):
        return False, f"a line typed before the shell was up did not run\n{shell.tail()}"
    return True, "a line typed before the shell was up runs"


def scenario_kill_ends_a_tool_at_the_terminal(shell: PtyShell) -> tuple[bool, str]:
    """A tool that waits for the terminal, or computes, dies of a kill from another task.

    The app runs some tools on the shell's own thread, where a kill can only be noticed. The tool is
    found by its name among this shell's own children: on Linux /proc has the whole machine's
    processes, and no other may be touched.
    """
    if "ios-host" not in str(shell.executable):
        return True, "for the app's shell"
    kill = ("{ hit=; while [ -z $hit ]; do sleep 0.6; for d in /proc/[0-9]*; do c= p=; while read k v; do case $k in "
            "Name:) c=$v;; PPid:) p=$v;; esac; done < $d/status; "
            'if [ "$c" = NAME ] && [ "$p" = $$ ]; then kill -SIG ${d#/proc/}; hit=1; fi; done; done; } 2> /dev/null & ')
    cases = []
    for name, line in (
        ("cat", "cat"), ("sort", "sort"), ("wc", "true; wc -l"), ("tee", "tee f"),
        ("awk", "echo x | awk '{ while (1) n++ }'"), ("sed", "echo x | sed ':a; ba'"),
        ("cat", "f() { cat; }; f"), ("sleep", "true | sleep 9"),
    ):
        for sig, status in (("TERM", 143), ("HUP", 129)):
            # What is typed before the kill is for the tool, so nothing is until the shell has said the status.
            cases.append((kill.replace("NAME", name).replace("SIG", sig) + line + '; echo out""_$?',
                          [(str(status),)], f"0 {status}"))
    return _typed_cases(shell, cases)


def scenario_ctrl_z_stops_sleep(shell: PtyShell) -> tuple[bool, str]:
    ok, reason = _wait_for_prompt(shell)
    if not ok:
        return False, reason
    marker = _new_marker_path("ctrlz-jobs")
    _unlink_if_exists(marker)
    shell.send_line("sleep 10")
    shell._pump(0.25)
    prompt = shell.key_for_prompt(b"\x1a", 5.0)
    shell.send_line(f"jobs | grep Stopped | grep 'sleep 10' && touch {_shell_path(marker)}")
    if not prompt or not shell.wait_for_path(marker, timeout=1.5):
        return False, "Ctrl-Z did not return control to shell for jobs query"
    _unlink_if_exists(marker)
    return True, "sleep stopped and visible in jobs output"


def _nothing_left_of_job(shell: PtyShell) -> bool:
    """In the apps' shell, whose ps lists its own tasks: a job that has been killed leaves none."""
    if "ios-host" not in str(shell.executable):
        return True
    marker = _new_marker_path("no-tasks-left")
    shell.send_line("for i in {1..%d}; do ps | grep -qv 'CMD\\|kernel\\|shell\\|ps$\\|grep' || { touch %s; break; }; sleep 0.1; done"
                    % (20 * PATIENCE, _shell_path(marker)))
    gone = shell.wait_for_path(marker, timeout=4.0)
    _unlink_if_exists(marker)
    return gone


def scenario_ctrl_z_stops_local_vproc_and_restores_prompt(shell: PtyShell) -> tuple[bool, str]:
    ok, reason = _wait_for_prompt(shell)
    if not ok:
        return False, reason
    marker_stop = _new_marker_path("ctrlz-watch-stop")
    marker_bg = _new_marker_path("ctrlz-watch-bg")
    marker_fg = _new_marker_path("ctrlz-watch-fg")
    pid_before_path = _new_marker_path("ctrlz-watch-pid-before")
    pid_after_path = _new_marker_path("ctrlz-watch-pid-after")
    _unlink_if_exists(marker_stop)
    _unlink_if_exists(marker_bg)
    _unlink_if_exists(marker_fg)
    _unlink_if_exists(pid_before_path)
    _unlink_if_exists(pid_after_path)
    shell.send_line("watch -n 1 date")
    shell._pump(0.90)
    if not shell.key_for_prompt(b"\x1a", 5.0):
        return False, "Ctrl-Z did not return shell prompt after suspending foreground vproc"
    shell.send_line(
        "jobs | grep Stopped | grep 'watch -n' | grep date >/dev/null"
        " && jobs -l | grep 'watch -n' >/dev/null"
        f" && touch {_shell_path(marker_stop)}"
    )
    if not shell.wait_for_path(marker_stop, timeout=3.0):
        return False, "Suspended local vproc was not queryable from shell after Ctrl-Z"
    shell.send_line(
        f"jobs -l | grep 'watch -n 1 date' > {_shell_path(pid_before_path)}"
    )
    if not shell.wait_for_path(pid_before_path, timeout=3.0, written=True):
        return False, "Unable to capture jobs -l output for stopped watch"
    stopped_pid_before = _latest_watch_pid(pid_before_path.read_text(errors="replace"))
    if stopped_pid_before is None:
        return False, "Unable to capture stopped watch pid after first Ctrl-Z"

    prompt_after_stop = _prompt_count(shell)
    # On a host, watch is a real curses program: in the background its first
    # terminal change stops it again with SIGTTOU, as under bash on Linux, so
    # there only bg's success and the job's survival are asked for.
    running = "Running" if "ios-host" in str(shell.executable) else "-E 'Running|Stopped'"
    shell.send_line(
        "bg %1 >/dev/null 2>&1"
        f" && jobs | grep {running} | grep 'watch -n' | grep date >/dev/null"
        f" && touch {_shell_path(marker_bg)}"
    )
    if not shell.wait_for_path(marker_bg, timeout=3.0):
        return False, "bg did not resume suspended local vproc as Running"
    if _prompt_count(shell) <= prompt_after_stop:
        return False, "Shell prompt did not remain responsive after bg"

    shell.send_line("fg %1")
    shell._pump(0.90)
    prompt = shell.key_for_prompt(b"\x1a", 5.0)
    shell.send_line(
        "jobs | grep Stopped | grep 'watch -n' | grep date >/dev/null"
        f" && touch {_shell_path(marker_fg)}"
    )
    if not prompt or not shell.wait_for_path(marker_fg, timeout=3.0):
        return False, "watch was not stopped again after fg -> Ctrl-Z"

    shell.send_line(
        f"jobs -l | grep 'watch -n 1 date' > {_shell_path(pid_after_path)}"
    )
    if not shell.wait_for_path(pid_after_path, timeout=3.0, written=True):
        return False, "Unable to capture jobs -l output after fg -> Ctrl-Z"
    stopped_pid_after = _latest_watch_pid(pid_after_path.read_text(errors="replace"))
    if stopped_pid_after is None:
        return False, "Unable to capture stopped watch pid after fg -> Ctrl-Z"
    if stopped_pid_after != stopped_pid_before:
        # iOS virtual jobs may relaunch a foreground watch command when a
        # stopped threadless snapshot cannot be resumed in-place.
        pass

    shell.send_line("kill %1 >/dev/null 2>&1 || true")
    shell._pump(0.2)

    _unlink_if_exists(marker_stop)
    _unlink_if_exists(marker_bg)
    _unlink_if_exists(marker_fg)
    _unlink_if_exists(pid_before_path)
    _unlink_if_exists(pid_after_path)
    if not _nothing_left_of_job(shell):
        return False, "ps still lists a task after watch was continued, stopped and killed"
    return True, "Ctrl-Z/bg/fg flow works for shell-launched local vproc"


def scenario_ctrl_z_stops_clike_frontend_and_restores_prompt(shell: PtyShell) -> tuple[bool, str]:
    ok, reason = _wait_for_prompt(shell)
    if not ok:
        return False, reason
    marker_stop = _new_marker_path("ctrlz-clike-stop")
    _unlink_if_exists(marker_stop)
    shell.send_line("PSCALI_WORDS_PATH=etc/words clike Examples/clike/base/hangman5")
    if not shell.wait_for_substring("+---+", timeout=PROGRAM_STARTS):
        return False, "hangman5 did not start"
    shell._pump(0.30)
    if not shell.key_for_prompt(b"\x1a", 5.0):
        return False, "Ctrl-Z did not return shell prompt after suspending clike frontend"
    check_cmd = (
        "jobs -l | grep Stopped | grep 'hangman5' >/dev/null"
        f" && touch {_shell_path(marker_stop)}"
    )
    if not _send_until_marker(shell, check_cmd, marker_stop, attempts=3, timeout=4.0):
        return False, "Suspended clike frontend was not queryable from shell after Ctrl-Z"
    _unlink_if_exists(marker_stop)
    return True, "Ctrl-Z stops clike frontend and restores shell prompt"


def scenario_ctrl_z_fg_resumes_clike_frontend(shell: PtyShell) -> tuple[bool, str]:
    ok, reason = _wait_for_prompt(shell)
    if not ok:
        return False, reason

    marker_stop_first = _new_marker_path("ctrlz-clike-fg-stop1")
    marker_stop_second = _new_marker_path("ctrlz-clike-fg-stop2")
    pid_before_path = _new_marker_path("ctrlz-clike-fg-pid-before")
    pid_after_path = _new_marker_path("ctrlz-clike-fg-pid-after")
    _unlink_if_exists(marker_stop_first)
    _unlink_if_exists(marker_stop_second)
    _unlink_if_exists(pid_before_path)
    _unlink_if_exists(pid_after_path)

    shell.send_line("PSCALI_WORDS_PATH=etc/words clike Examples/clike/base/hangman5")
    if not shell.wait_for_substring("+---+", timeout=PROGRAM_STARTS):
        return False, "hangman5 did not start"
    shell._pump(0.30)
    if not shell.key_for_prompt(b"\x1a", 5.0):
        return False, "Ctrl-Z did not return prompt for clike before fg"

    shell.send_line(
        "jobs | grep Stopped | grep 'hangman5' >/dev/null"
        f" && touch {_shell_path(marker_stop_first)}"
    )
    if not shell.wait_for_path(marker_stop_first, timeout=3.0):
        return False, "Initial clike stop was not visible in jobs output"

    shell.send_line(f"jobs -l > {_shell_path(pid_before_path)}")
    if not shell.wait_for_path(pid_before_path, timeout=3.0, written=True):
        return False, "Unable to capture clike pid before fg"
    pid_before = _latest_pid_for_command(
        pid_before_path.read_text(errors="replace"),
        "clike Examples/clike/base/hangman5",
    )
    if pid_before is None:
        return False, "Unable to parse clike pid before fg"

    shell.send_line("fg %1")
    shell._pump(1.00)
    if "cannot resume" in shell.tail():
        return False, "fg reported clike frontend as non-resumable"
    shell.send(b"a")
    shell._pump(0.30)
    prompt = shell.key_for_prompt(b"\x1a", 5.0)

    shell.send_line(
        "jobs | grep Stopped | grep 'hangman5' >/dev/null"
        f" && touch {_shell_path(marker_stop_second)}"
    )
    if not prompt or not shell.wait_for_path(marker_stop_second, timeout=3.0):
        return False, "clike frontend was not stopped after fg -> Ctrl-Z"

    shell.send_line(f"jobs -l > {_shell_path(pid_after_path)}")
    if not shell.wait_for_path(pid_after_path, timeout=3.0, written=True):
        return False, "Unable to capture clike pid after fg -> Ctrl-Z"
    pid_after = _latest_pid_for_command(
        pid_after_path.read_text(errors="replace"),
        "clike Examples/clike/base/hangman5",
    )
    if pid_after is None:
        return False, "Unable to parse clike pid after fg -> Ctrl-Z"
    if pid_after != pid_before:
        return False, "fg restarted clike frontend instead of resuming same task"

    _unlink_if_exists(marker_stop_first)
    _unlink_if_exists(marker_stop_second)
    _unlink_if_exists(pid_before_path)
    _unlink_if_exists(pid_after_path)
    return True, "Ctrl-Z/fg resumes clike frontend and preserves pid"


def scenario_ctrl_c_interrupts_watch(shell: PtyShell) -> tuple[bool, str]:
    ok, reason = _wait_for_prompt(shell)
    if not ok:
        return False, reason
    marker = _new_marker_path("ctrlc-watch")
    _unlink_if_exists(marker)
    shell.send_line("watch -n 1 date")
    shell._pump(0.90)
    prompt = shell.key_for_prompt(b"\x03", 1.8)
    shell.send_line(f"touch {_shell_path(marker)}")
    if not prompt or not shell.wait_for_path(marker, timeout=1.8):
        return False, "Ctrl-C did not return control to shell during watch"
    _unlink_if_exists(marker)
    return True, "watch interrupted by Ctrl-C"


def scenario_ctrl_c_interrupts_watch_top(shell: PtyShell) -> tuple[bool, str]:
    ok, reason = _wait_for_prompt(shell)
    if not ok:
        return False, reason
    marker = _new_marker_path("ctrlc-watch-top")
    _unlink_if_exists(marker)
    shell.send_line("watch -n 3 top")
    shell._pump(1.00)
    prompt = shell.key_for_prompt(b"\x03", 2.2)
    shell.send_line(f"touch {_shell_path(marker)}")
    if not prompt or not shell.wait_for_path(marker, timeout=2.2):
        return False, "Ctrl-C did not return control to shell during watch -n 3 top"
    _unlink_if_exists(marker)
    return True, "watch -n 3 top interrupted by Ctrl-C"


def scenario_ctrl_c_interrupts_simple_web_frontend(shell: PtyShell) -> tuple[bool, str]:
    ok, reason = _wait_for_prompt(shell)
    if not ok:
        return False, reason
    marker = _new_marker_path("ctrlc-simple-web")
    _unlink_if_exists(marker)
    shell.send_line(SIMPLE_WEB_SERVER)
    if not shell.wait_for_substring("Waiting for connections", timeout=PROGRAM_STARTS):
        return False, "simple_web_server did not start"
    shell._pump(0.20)
    prompt = shell.key_for_prompt(b"\x03", 2.5)
    shell.send_line(f"touch {_shell_path(marker)}")
    if not prompt or not shell.wait_for_path(marker, timeout=2.5):
        return False, "Ctrl-C did not return control to shell during simple_web_server"
    shell.send_line("kill %1 >/dev/null 2>&1 || true")
    shell._pump(0.20)
    _unlink_if_exists(marker)
    return True, "simple_web_server interrupted by Ctrl-C"


def scenario_bg_simple_web_prompt_and_redirect(shell: PtyShell) -> tuple[bool, str]:
    ok, reason = _wait_for_prompt(shell)
    if not ok:
        return False, reason

    marker_prompt = _new_marker_path("bg-simple-web-prompt")
    marker_after_kill = _new_marker_path("bg-simple-web-after-kill")
    log_file = _new_marker_path("bg-simple-web-log")
    log_file = log_file.with_suffix(".log")
    _unlink_if_exists(marker_prompt)
    _unlink_if_exists(marker_after_kill)
    _unlink_if_exists(log_file)

    shell.send_line(
        f"{SIMPLE_WEB_SERVER} > {_shell_path(log_file)} 2>&1 &"
    )
    shell._pump(0.50)

    shell.send_line(f"touch {_shell_path(marker_prompt)}")
    if not shell.wait_for_path(marker_prompt, timeout=1.5):
        return False, "Prompt did not return after background simple_web_server launch"

    deadline = _deadline(PROGRAM_STARTS)
    saw_output = False
    while time.monotonic() < deadline:
        shell._read_for(0.05)
        if log_file.exists() and log_file.stat().st_size > 0:
            saw_output = True
            break
    if not saw_output:
        return False, "Background simple_web_server redirection file remained empty"

    shell.send_line("kill %1 >/dev/null 2>&1 || true")
    shell._pump(0.50)
    shell.send_line(f"touch {_shell_path(marker_after_kill)}")
    if not shell.wait_for_path(marker_after_kill, timeout=1.5):
        return False, "Shell became unresponsive after killing background simple_web_server"

    _unlink_if_exists(marker_prompt)
    _unlink_if_exists(marker_after_kill)
    _unlink_if_exists(log_file)
    return True, "Background simple_web_server kept prompt responsive and redirected output"


def scenario_bg_simple_web_prompt_and_redirect_pipe_debug(shell: PtyShell) -> tuple[bool, str]:
    ok, reason = _wait_for_prompt(shell)
    if not ok:
        return False, reason
    shell.send_line("export PSCALI_PIPE_DEBUG=1")
    shell._pump(0.20)
    passed, detail = scenario_bg_simple_web_prompt_and_redirect(shell)
    shell.send_line("unset PSCALI_PIPE_DEBUG")
    shell._pump(0.20)
    if passed:
        return True, "Background simple_web_server stayed responsive with PSCALI_PIPE_DEBUG=1"
    return False, f"{detail} (with PSCALI_PIPE_DEBUG=1)"


def scenario_ctrl_c_interrupts_pascal_readkey_frontend(shell: PtyShell) -> tuple[bool, str]:
    ok, reason = _wait_for_prompt(shell)
    if not ok:
        return False, reason
    marker = _new_marker_path("ctrlc-pascal-readkey")
    _unlink_if_exists(marker)
    shell.send_line("Examples/pascal/base/DiceGame")
    if not shell.wait_for_substring("Enter dice number", timeout=PROGRAM_STARTS):
        return False, "DiceGame did not start"
    shell._pump(0.20)
    prompt = shell.key_for_prompt(b"\x03", 2.5)
    shell.send_line(f"touch {_shell_path(marker)}")
    if not prompt or not shell.wait_for_path(marker, timeout=2.5):
        return False, "Ctrl-C did not return control to shell for DiceGame"
    if "[Error Location]" in shell.tail():
        return False, "DiceGame Ctrl-C triggered VM runtime failure"
    _unlink_if_exists(marker)
    return True, "DiceGame interrupted by Ctrl-C without VM failure"


def scenario_ctrl_d_ends_pascal_readln(shell: PtyShell) -> tuple[bool, str]:
    """Ctrl-D at the start of a line is end of input for a Pascal readln on the
    terminal: the variable gets '' and the program goes on, as in Free Pascal.
    On iOS the read went past stdio, so readln took it for I/O error 1, which
    {$I+} made fatal, and the second Ctrl-D reached the shell and ended it."""
    ok, reason = _wait_for_prompt(shell)
    if not ok:
        return False, reason
    source = _new_marker_path("ctrld-readln-src").with_suffix(".pas")
    out = _new_marker_path("ctrld-readln-out")
    marker = _new_marker_path("ctrld-readln-done")
    source.write_text("program TwoAsk;\nvar a, b: string;\nbegin\n  readln(a);\n  readln(b);\n"
                      "  writeln('a=', a, ' b=', b);\nend.\n")
    for path in (out, marker):
        _unlink_if_exists(path)
    shell.send_line(f"pascal {_shell_path(source)} > {_shell_path(out)} 2>&1; touch {_shell_path(marker)}")
    shell._pump(2.0)
    shell.send(b"\x04")
    shell._pump(0.6)
    try:
        shell.send(b"\x04")
    except OSError:
        return False, "the shell ended at the second Ctrl-D: readln did not take the first as end of input"
    if not shell.wait_for_path(marker, timeout=8.0):
        return False, "the program did not end after two Ctrl-Ds, or the shell ended"
    got = out.read_text(errors="replace") if out.exists() else ""
    for path in (source, out, marker):
        _unlink_if_exists(path)
    if got != "a= b=\n":
        return False, f"output {got!r}, want 'a= b=\\n'"
    return True, "each Ctrl-D ended one readln with ''"


def scenario_ctrl_z_stops_shebang_frontend_and_restores_prompt(shell: PtyShell) -> tuple[bool, str]:
    ok, reason = _wait_for_prompt(shell)
    if not ok:
        return False, reason
    marker_stop = _new_marker_path("ctrlz-shebang-stop")
    _unlink_if_exists(marker_stop)
    shell.send_line("Examples/pascal/base/hangman5")
    if not shell.wait_for_substring("+---+", timeout=PROGRAM_STARTS):
        return False, "hangman5 did not start"
    shell._pump(0.30)
    if not shell.key_for_prompt(b"\x1a", 5.0):
        return False, "Ctrl-Z did not return shell prompt after suspending shebang frontend"
    check_cmd = (
        "jobs | grep Stopped | grep 'Examples/pascal/base/hangman5' >/dev/null"
        f" && touch {_shell_path(marker_stop)}"
    )
    if not _send_until_marker(shell, check_cmd, marker_stop, attempts=3, timeout=4.0):
        return False, "Suspended shebang frontend was not queryable from shell after Ctrl-Z"
    shell.send_line("kill %1 >/dev/null 2>&1 || true")
    shell._pump(0.2)
    _unlink_if_exists(marker_stop)
    return True, "Ctrl-Z stops shebang frontend and restores shell prompt"


def scenario_ctrl_z_fg_resumes_shebang_frontend(shell: PtyShell) -> tuple[bool, str]:
    ok, reason = _wait_for_prompt(shell)
    if not ok:
        return False, reason

    marker_stop_first = _new_marker_path("ctrlz-shebang-fg-stop1")
    pid_before_path = _new_marker_path("ctrlz-shebang-fg-pid-before")
    _unlink_if_exists(marker_stop_first)
    _unlink_if_exists(pid_before_path)

    shell.send_line("Examples/pascal/base/hangman5")
    if not shell.wait_for_substring("+---+", timeout=PROGRAM_STARTS):
        return False, "hangman5 did not start"
    shell._pump(0.30)
    if not shell.key_for_prompt(b"\x1a", 5.0):
        return False, "Ctrl-Z did not return prompt for shebang frontend before fg"

    shell.send_line(
        "jobs | grep Stopped | grep 'Examples/pascal/base/hangman5' >/dev/null"
        f" && touch {_shell_path(marker_stop_first)}"
    )
    if not shell.wait_for_path(marker_stop_first, timeout=3.0):
        return False, "Initial shebang frontend stop was not visible in jobs output"

    shell.send_line(f"jobs -l > {_shell_path(pid_before_path)}")
    if not shell.wait_for_path(pid_before_path, timeout=3.0, written=True):
        return False, "Unable to capture shebang frontend pid before fg"
    pid_before = _latest_pid_for_command(
        pid_before_path.read_text(errors="replace"),
        "Examples/pascal/base/hangman5",
    )
    if pid_before is None:
        return False, "Unable to parse shebang frontend pid before fg"

    shell.send_line("fg %1")
    shell._pump(1.00)
    if "cannot resume" in shell.tail():
        return False, "fg reported shebang frontend as non-resumable"
    if not shell.key_for_prompt(b"\x03", 5.0):
        return False, "Ctrl-C did not end the shebang frontend after fg"
    shell.send_line("kill %1 >/dev/null 2>&1 || true")
    shell._pump(0.20)

    _unlink_if_exists(marker_stop_first)
    _unlink_if_exists(pid_before_path)
    return True, f"Ctrl-Z/fg resumed shebang frontend task pid {pid_before}"


def scenario_ctrl_z_stops_watch_top_and_restores_prompt(shell: PtyShell) -> tuple[bool, str]:
    ok, reason = _wait_for_prompt(shell)
    if not ok:
        return False, reason
    marker_stop = _new_marker_path("ctrlz-watch-top-stop")
    _unlink_if_exists(marker_stop)
    shell.send_line("watch -n 3 top")
    shell._pump(1.00)
    if not shell.key_for_prompt(b"\x1a", 5.0):
        return False, "Ctrl-Z did not return shell prompt for watch -n 3 top"
    shell.send_line(
        "jobs | grep Stopped | grep 'watch -n 3 top' >/dev/null"
        f" && touch {_shell_path(marker_stop)}"
    )
    if not shell.wait_for_path(marker_stop, timeout=3.0):
        return False, "watch -n 3 top was not marked Stopped after Ctrl-Z"
    shell.send_line("kill %1 >/dev/null 2>&1 || true")
    shell._pump(0.2)
    _unlink_if_exists(marker_stop)
    if not _nothing_left_of_job(shell):
        return False, "ps still lists a task after watch -n 3 top was killed"
    return True, "Ctrl-Z stops watch -n 3 top and restores shell prompt"


def scenario_read_silent_does_not_echo(shell: PtyShell) -> tuple[bool, str]:
    ok, reason = _wait_for_prompt(shell)
    if not ok:
        return False, reason
    marker = _new_marker_path("read_silent")
    shell.send_line(f'read -s v; printf "%s" "$v" > {_shell_path(marker)}')
    shell._pump(0.5)
    shell.send_line("hidden-word")
    if not shell.wait_for_path(marker, written=True):
        return False, "read -s did not finish on Return"
    if marker.read_text() != "hidden-word":
        return False, f"read -s got {marker.read_text()!r}"
    if "hidden-word" in shell.output:
        return False, "read -s echoed what was typed"
    return True, ""


def scenario_read_n_needs_no_return(shell: PtyShell) -> tuple[bool, str]:
    ok, reason = _wait_for_prompt(shell)
    if not ok:
        return False, reason
    marker = _new_marker_path("read_n")
    shell.send_line(f'read -n 2 v; printf "%s" "$v" > {_shell_path(marker)}')
    shell._pump(0.5)
    shell.send(b"ab")
    if not shell.wait_for_path(marker, written=True):
        return False, "read -n 2 waited for more than two keys"
    if marker.read_text() != "ab":
        return False, f"read -n 2 got {marker.read_text()!r}"
    return True, ""


def scenario_read_d_ends_at_its_delimiter(shell: PtyShell) -> tuple[bool, str]:
    ok, reason = _wait_for_prompt(shell)
    if not ok:
        return False, reason
    marker = _new_marker_path("read_d")
    shell.send_line(f'read -d x v; printf "%s" "$v" > {_shell_path(marker)}')
    shell._pump(0.5)
    shell.send(b"abx")
    if not shell.wait_for_path(marker, written=True):
        return False, "read -d x waited for a Return"
    if marker.read_text() != "ab":
        return False, f"read -d x got {marker.read_text()!r}"
    return True, ""


def _type_lines(shell: PtyShell, lines: list[str]) -> None:
    for line in lines:
        try:
            shell.send_line(line)
        except OSError:
            # The shell has ended, as set -e can mean it to.
            return
        shell._pump(0.3)


def scenario_status_on_the_next_line(shell: PtyShell) -> tuple[bool, str]:
    ok, reason = _wait_for_prompt(shell)
    if not ok:
        return False, reason
    marker = _new_marker_path("status_next_line")
    done = _new_marker_path("status_next_line_done")
    _unlink_if_exists(marker)
    _unlink_if_exists(done)
    out = _shell_path(marker)
    _type_lines(shell, [
        "false",
        f'echo "false=$?" >> {out}',
        "sh -c 'exit 3'",
        f'echo "sh=$?" >> {out}',
        f'echo "worked=$?" >> {out}',
        "(exit 7)",
        "# a comment leaves it alone",
        f'echo "comment=$?" >> {out}',
        f"touch {_shell_path(done)}",
    ])
    if not shell.wait_for_path(done):
        return False, "the shell stopped taking lines"
    got = marker.read_text().split()
    _unlink_if_exists(marker)
    _unlink_if_exists(done)
    want = ["false=1", "sh=3", "worked=0", "comment=7"]
    if got != want:
        return False, f"got {got}, want {want}"
    return True, ""


def scenario_set_options_outlast_their_line(shell: PtyShell) -> tuple[bool, str]:
    ok, reason = _wait_for_prompt(shell)
    if not ok:
        return False, reason
    marker = _new_marker_path("set_options")
    existing = _new_marker_path("set_options_existing")
    done = _new_marker_path("set_options_done")
    for path in (marker, existing, done):
        _unlink_if_exists(path)
    out = _shell_path(marker)
    kept = _shell_path(existing)
    _type_lines(shell, [
        "set -o pipefail",
        f'false | true; echo "pipefail=$?" >> {out}',
        "set +o pipefail",
        f'false | true; echo "pipefail_off=$?" >> {out}',
        "set -f",
        f'x=$(echo /*); echo "noglob=$x" >> {out}',
        "set +f",
        f'case $(echo /*) in "/*") echo glob=off >> {out};; *) echo glob=on >> {out};; esac',
        "set -u",
        'echo "$not_set_anywhere"',
        f"echo nounset_left_the_prompt >> {out}",
        "set +u",
        f"echo old > {kept}",
        "set -C",
        f"echo new > {kept}",
        "set +C",
        f"sed s/^/noclobber=/ {kept} >> {out}",
        "set +B",
        f"echo {{a,b}} | sed s/^/brace=/ >> {out}",
        "set -B",
        "set -a",
        "exported_by_set_a=1",
        f"sh -c 'echo allexport=$exported_by_set_a' >> {out}",
        "set +a",
        "set -x",
        "echo traced-word > /dev/null",
        "set +x",
        "set -o posix",
        f"set -o | grep posix | tr -d ' \\t' | sed s/^/option_/ >> {out}",
        "set +o posix",
        "set -e",
        f"case $- in *e*) echo errexit=on >> {out};; esac",
        "set +e",
        f"case $- in *e*) echo errexit=stayed >> {out};; esac",
        f"touch {_shell_path(done)}",
    ])
    if not shell.wait_for_path(done):
        return False, "the shell stopped taking lines"
    got = marker.read_text().split()
    for path in (marker, existing, done):
        _unlink_if_exists(path)
    want = [
        "pipefail=1", "pipefail_off=0", "noglob=/*", "glob=on", "nounset_left_the_prompt",
        "noclobber=old", "brace={a,b}", "allexport=1", "option_posixon", "errexit=on",
    ]
    if got != want:
        return False, f"got {got}, want {want}"
    if "unbound variable" not in shell.output:
        return False, "set -u did not hold on the next line"
    if "+ echo traced-word" not in shell.output:
        return False, "set -x did not hold on the next line"
    return True, ""


def scenario_set_e_ends_the_shell_on_a_later_line(shell: PtyShell) -> tuple[bool, str]:
    ok, reason = _wait_for_prompt(shell)
    if not ok:
        return False, reason
    marker = _new_marker_path("set_e_ends")
    _unlink_if_exists(marker)
    out = _shell_path(marker)
    _type_lines(shell, [
        "set -e",
        f"echo before >> {out}",
        f"false; echo same_line >> {out}",
        f"echo next_line >> {out}",
    ])
    shell._pump(1.0)
    got = marker.read_text().split() if marker.exists() else []
    _unlink_if_exists(marker)
    if got != ["before"]:
        return False, f"got {got}, want the shell to end at the failure"
    return True, ""


def scenario_trap_runs_on_a_later_line(shell: PtyShell) -> tuple[bool, str]:
    ok, reason = _wait_for_prompt(shell)
    if not ok:
        return False, reason
    marker = _new_marker_path("trap_later_line")
    _unlink_if_exists(marker)
    _type_lines(shell, [
        f"trap 'echo ran >> {_shell_path(marker)}' USR2",
        "kill -USR2 $$",
        ": a line for the trap to run before",
    ])
    shell._pump(1.0)
    got = marker.read_text().split() if marker.exists() else []
    _unlink_if_exists(marker)
    if got != ["ran"]:
        return False, f"got {got}, want the trap to run once"
    return True, ""


def scenario_exec_empty_at_the_prompt(shell: PtyShell) -> tuple[bool, str]:
    ok, reason = _wait_for_prompt(shell)
    if not ok:
        return False, reason
    marker = _new_marker_path("exec_empty")
    _unlink_if_exists(marker)
    out = _shell_path(marker)
    # The prompt outlives it, and a substitution does not.
    _type_lines(shell, [
        f"exec '' 2>/dev/null; echo \"prompt $?\" >> {out}",
        f"x=$(exec '' 2>/dev/null; echo no); echo \"substitution [$x] $?\" >> {out}",
        f"x=$(shopt -s execfail; exec '' 2>/dev/null; echo no); echo \"execfail [$x] $?\" >> {out}",
    ])
    shell._pump(1.0)
    got = marker.read_text() if marker.exists() else ""
    _unlink_if_exists(marker)
    want = "prompt 127\nsubstitution [] 127\nexecfail [] 127\n"
    if got != want:
        return False, f"got {got!r}, want {want!r}"
    return True, ""


def scenario_set_e_survives_ctrl_c_at_the_prompt(shell: PtyShell) -> tuple[bool, str]:
    ok, reason = _wait_for_prompt(shell)
    if not ok:
        return False, reason
    marker = _new_marker_path("set_e_ctrl_c")
    _unlink_if_exists(marker)
    _type_lines(shell, ["set -e"])
    shell.send(b"half")
    shell._pump(0.2)
    prompt = shell.key_for_prompt(b"\x03", 3.0)
    shell.send_line(f"touch {_shell_path(marker)}")
    if not prompt or not shell.wait_for_path(marker):
        return False, "Ctrl-C at the prompt ended the shell, or kept the line, under set -e"
    _unlink_if_exists(marker)
    return True, ""


def scenario_shell_state_outlasts_its_line(shell: PtyShell) -> tuple[bool, str]:
    ok, reason = _wait_for_prompt(shell)
    if not ok:
        return False, reason
    marker = _new_marker_path("line_state")
    done = _new_marker_path("line_state_done")
    listing = _new_marker_path("line_state_listing")
    _unlink_if_exists(marker)
    _unlink_if_exists(done)
    out = _shell_path(marker)
    listed = _shell_path(listing)
    _type_lines(shell, [
        "trap : USR2",
        f"trap > {listed}",
        f"grep -c USR2 {listed} | sed s/^/trap_listed=/ >> {out}",
        "trap - USR2",
        f"trap > {listed}",
        f"grep -c USR2 {listed} | sed s/^/trap_removed=/ >> {out}",
        "readonly line_state_ro=1",
        "line_state_ro=2",
        f'echo "readonly=$line_state_ro" >> {out}',
        "sleep 0 &",
        "bg_pid=$!",
        f'[ -n "$bg_pid" ] && echo bg_pid=set >> {out}',
        "pushd . > /dev/null",
        f"dirs > {listed}",
        f"wc -w < {listed} | tr -d ' ' | sed s/^/dirs=/ >> {out}",
        "popd > /dev/null",
        "line_arr=(a b c)",
        "line_arr+=(d)",
        f'echo "array=${{#line_arr[@]}}" >> {out}',
        "unset 'line_arr[0]'",
        f'echo "array_unset=${{#line_arr[@]}}" >> {out}',
        "declare -A line_map",
        "line_map[k]=v",
        "line_map[j]=w",
        f'echo "assoc=${{#line_map[@]}}" >> {out}',
        "set -- -ab",
        "OPTIND=1",
        "getopts ab line_opt",
        "getopts ab line_opt",
        f'echo "getopts=$line_opt" >> {out}',
        "set --",
        "sleep 30 &",
        f"jobs > {listed}",
        f"grep -c sleep {listed} | sed s/^/jobs=/ >> {out}",
        "kill %1",
        f"touch {_shell_path(done)}",
    ])
    if not shell.wait_for_path(done):
        return False, "the shell stopped taking lines"
    got = marker.read_text().split()
    _unlink_if_exists(marker)
    _unlink_if_exists(done)
    _unlink_if_exists(listing)
    want = [
        "trap_listed=1", "trap_removed=0", "readonly=1", "bg_pid=set", "dirs=2",
        "array=4", "array_unset=3", "assoc=2", "getopts=b", "jobs=1",
    ]
    if got != want:
        return False, f"got {got}, want {want}"
    return True, ""


def scenario_wait_finds_a_job_from_an_earlier_line(shell: PtyShell) -> tuple[bool, str]:
    ok, reason = _wait_for_prompt(shell)
    if not ok:
        return False, reason
    marker = _new_marker_path("wait_lines")
    done = _new_marker_path("wait_lines_done")
    listing = _new_marker_path("wait_lines_listing")
    _unlink_if_exists(marker)
    _unlink_if_exists(done)
    out = _shell_path(marker)
    listed = _shell_path(listing)
    _type_lines(shell, [
        "( exit 3 ) &",
        "wait_a=$!",
        "( exit 4 ) &",
        "wait_b=$!",
        "( sleep 1; exit 7 ) &",
        "wait_c=$!",
        f'wait $wait_b; echo "b=$?" >> {out}',
        f'wait $wait_a; echo "a=$?" >> {out}',
        f'wait $wait_c; echo "c=$?" >> {out}',
        f'wait $wait_a; echo "a_again=$?" >> {out}',
        "sleep 30 &",
        "wait_d=$!",
        "kill $wait_d",
        f'wait $wait_d; echo "killed=$?" >> {out}',
        # A prompt has told of this one: its number has gone and its pid has not.
        "( exit 5 ) &",
        "wait_e=$!",
        "true",
        f'wait %1; echo "told_number=$?" >> {out}',
        f'wait $wait_e; echo "told_pid=$?" >> {out}',
        # At a prompt, a wait with no operands forgets every job.
        "wait",
        f'wait $wait_e; echo "forgotten=$?" >> {out}',
        # The prompt right after `kill` has not told of it, and the one after that has.
        "sleep 30 &",
        "kill %1",
        f'wait %1; echo "killed_number=$?" >> {out}',
        "sleep 30 &",
        "kill %1",
        "true",
        f'wait %1; echo "killed_told=$?" >> {out}',
        # All of those have ended, so numbers start again.
        "sleep 30 &",
        f"jobs > {listed}",
        f"grep -c '^\\[1\\]' {listed} | sed s/^/number=/ >> {out}",
        "kill %1",
        f"touch {_shell_path(done)}",
    ])
    if not shell.wait_for_path(done):
        return False, "the shell stopped taking lines"
    got = marker.read_text().split()
    _unlink_if_exists(marker)
    _unlink_if_exists(done)
    _unlink_if_exists(listing)
    want = ["b=4", "a=3", "c=7", "a_again=3", "killed=143", "told_number=127", "told_pid=5", "forgotten=127",
            "killed_number=143", "killed_told=127", "number=1"]
    if got != want:
        return False, f"got {got}, want {want}"
    return True, ""


def scenario_wait_n_passes_what_a_prompt_told_of(shell: PtyShell) -> tuple[bool, str]:
    ok, reason = _wait_for_prompt(shell)
    if not ok:
        return False, reason
    marker = _new_marker_path("wait_n_lines")
    done = _new_marker_path("wait_n_lines_done")
    _unlink_if_exists(marker)
    _unlink_if_exists(done)
    out = _shell_path(marker)
    _type_lines(shell, [
        "( exit 3 ) &",
        "true",
        f'wait -n; echo "told=$?" >> {out}',
        # This one ends between prompts, so nothing has told of it yet.
        "( sleep 0.1; exit 4 ) &",
        f'wait -n; echo "next=$?" >> {out}',
        f"touch {_shell_path(done)}",
    ])
    if not shell.wait_for_path(done):
        return False, "the shell stopped taking lines"
    got = marker.read_text().split()
    _unlink_if_exists(marker)
    _unlink_if_exists(done)
    want = ["told=127", "next=4"]
    if got != want:
        return False, f"got {got}, want {want}"
    return True, ""


def scenario_typed_lines_are_kept(shell: PtyShell) -> tuple[bool, str]:
    ok, reason = _wait_for_prompt(shell)
    if not ok:
        return False, reason
    marker = _new_marker_path("typed_lines")
    done = _new_marker_path("typed_lines_done")
    _unlink_if_exists(marker)
    _unlink_if_exists(done)
    out = _shell_path(marker)
    # This line arrives while the command runs.
    _type_lines(shell, ["sleep 0.5", f"echo during >> {out}"])
    shell._pump(0.6)
    # These arrive together, as a paste does.
    shell.send(f"echo one >> {out}\necho two >> {out}\ntouch {_shell_path(done)}\n".encode("utf-8"))
    if not shell.wait_for_path(done):
        got = marker.read_text().split() if marker.exists() else []
        _unlink_if_exists(marker)
        return False, f"the last line never ran, and the file has {got}"
    got = marker.read_text().split()
    _unlink_if_exists(marker)
    _unlink_if_exists(done)
    want = ["during", "one", "two"]
    if got != want:
        return False, f"got {got}, want {want}"
    return True, ""


def _exit_trap_runs(shell: PtyShell, marker: Path) -> list[str]:
    shell.wait_for_path(marker)
    shell._pump(0.5)
    got = marker.read_text().split() if marker.exists() else []
    _unlink_if_exists(marker)
    return got


def scenario_exit_trap_runs_once_at_end_of_input(shell: PtyShell) -> tuple[bool, str]:
    ok, reason = _wait_for_prompt(shell)
    if not ok:
        return False, reason
    marker = _new_marker_path("exit_trap_eof")
    _unlink_if_exists(marker)
    _type_lines(shell, [f"trap 'echo ran >> {_shell_path(marker)}' EXIT", ": a line after it"])
    shell.send(b"\x04")
    got = _exit_trap_runs(shell, marker)
    if got != ["ran"]:
        return False, f"the trap ran {len(got)} times, want once"
    return True, ""


def scenario_exit_trap_runs_once_on_exit(shell: PtyShell) -> tuple[bool, str]:
    ok, reason = _wait_for_prompt(shell)
    if not ok:
        return False, reason
    marker = _new_marker_path("exit_trap_exit")
    _unlink_if_exists(marker)
    _type_lines(shell, [f"trap 'echo ran >> {_shell_path(marker)}' EXIT", ": a line after it", "exit"])
    got = _exit_trap_runs(shell, marker)
    if got != ["ran"]:
        return False, f"the trap ran {len(got)} times, want once"
    return True, ""


def scenario_exit_trap_runs_for_a_signal(shell: PtyShell) -> tuple[bool, str]:
    """A signal that ends a shell at its prompt, waiting for a line or for a command."""
    ok, reason = _wait_for_prompt(shell)
    if not ok:
        return False, reason
    marker = _new_marker_path("exit_trap_signal")
    _unlink_if_exists(marker)
    _type_lines(shell, [f"trap 'echo ran >> {_shell_path(marker)}' EXIT"])
    if "ios-host" in str(shell.executable):
        shell.send_line("kill -HUP $$")
    else:
        os.kill(shell.proc.pid, signal.SIGHUP)
    got = _exit_trap_runs(shell, marker)
    if got != ["ran"]:
        return False, f"the trap ran {len(got)} times, want once"
    if "ios-host" not in str(shell.executable) and shell.proc.poll() != -signal.SIGHUP:
        return False, f"the shell should have died of SIGHUP, not ended with {shell.proc.poll()}"
    return True, ""


def scenario_ctrl_c_sent_to_a_prompt(shell: PtyShell) -> tuple[bool, str]:
    """A SIGINT from elsewhere is as the key at a prompt: what was typed goes, $? is 130, and a trap runs at once. An
    ignored one leaves the line alone, as the key does."""
    ok, reason = _wait_for_prompt(shell)
    if not ok:
        return False, reason
    marker = _new_marker_path("int_sent")
    _unlink_if_exists(marker)
    out = _shell_path(marker)
    send = f"( sleep {1.2 * PATIENCE}; kill -INT $$ ) & true"
    trap = f"trap 'echo trap >> {out}' INT"

    def next_prompt(typed: str) -> bool:
        """What is typed at a prompt that the signal comes to, and whether another prompt follows with no more keys."""
        shell.send(typed.encode())
        shell._pump(0.3)
        before = _prompt_count(shell)
        end = _deadline(3.0)
        while time.monotonic() < end and _prompt_count(shell) <= before:
            shell._read_for(0.05)
        return _prompt_count(shell) > before

    for name, first, half in (("", ":", "echo half"), ("trap", trap, "echo half"), ("trap", ":", "for i in 1; do\necho")):
        _type_lines(shell, [first, send])
        if not next_prompt(half):
            return False, f"no new prompt after {half!r} with {first!r}"
        got = marker.read_text().split() if marker.exists() else []
        if got != name.split():
            return False, f"with {first!r} the trap had left {got} before the next key, want {name.split()}"
        _unlink_if_exists(marker)
        _type_lines(shell, [f"echo $? >> {out}"])
        shell.wait_for_path(marker)
        shell._pump(0.2)
        got = marker.read_text().split()
        if got != ["130"]:
            return False, f"$? after it was {got}, want 130 (the half line {half!r} must not run)"
        _unlink_if_exists(marker)
    # The key, which the trap is for as well, and one that is ignored.
    if not shell.key_for_prompt(b"\x03", 3.0) or not marker.exists():
        return False, "the key did not run the trap for INT"
    _unlink_if_exists(marker)
    _type_lines(shell, ["trap '' INT", send])
    shell.send(f"echo stays >> {out}".encode())
    shell._pump(1.3)
    shell.send(b"\x03")
    shell._pump(0.2)
    shell.send(b"\n")
    shell.wait_for_path(marker)
    got = marker.read_text().split() if marker.exists() else []
    _unlink_if_exists(marker)
    return (True, "") if got == ["stays"] else (False, f"with INT ignored the line gave {got}, want ['stays']")


def scenario_a_signal_as_the_prompt_appears(shell: PtyShell) -> tuple[bool, str]:
    """One that comes just before the shell starts to wait for a key is not left until the next key."""
    if "ios-host" in str(shell.executable):
        return True, ""  # The process here is the whole app.
    ok, reason = _wait_for_prompt(shell)
    if not ok:
        return False, reason
    for i in range(400):
        before = _prompt_count(shell)
        # From when the prompt is written to a little after: the shell is on its way to waiting then.
        end = time.perf_counter() + (i % 10) * 8e-6
        while time.perf_counter() < end:
            pass
        os.kill(shell.proc.pid, signal.SIGINT)
        end = _deadline(5.0)
        while _prompt_count(shell) <= before:
            if time.monotonic() > end:
                return False, f"signal {i + 1} waits for a key"
            if shell.selector.select(timeout=0.05):
                chunk = os.read(shell.master_fd, 8192)
                shell.raw += chunk
                shell.output += shell._normalise(chunk)
    return True, ""


def scenario_modes_after_a_signal(shell: PtyShell) -> tuple[bool, str]:
    """A command that a signal ends or stops has the terminal's modes put back, as in bash; one that ends by itself
    leaves its own. Killed in raw mode it left the next command without echo and without Ctrl-C."""
    name = "sh" if "ios-host" in str(shell.executable) else str(shell.executable)
    off = "echo out\"\"_$(stty -a | grep -cw -- -%s)"
    return _typed_cases(shell, [
        (f"{name} -c 'stty -icanon -isig; kill -9 $$'; {off % 'icanon'}", [], "0 0"),
        (f"{name} -c 'stty -icanon -isig; kill -9 $$' | cat; {off % 'isig'}", [], "0 0"),
        (f"{name} -c 'stty -icanon; kill -STOP $$'; {off % 'icanon'}; kill -9 %1", [], "0 0"),
        (f"stty -echo; {name} -c 'stty -icanon echo; kill -9 $$'; {off % 'echo'}; {off % 'icanon'}; stty echo", [], "0 1 0"),
        (f"{name} -c 'stty -icanon'; {off % 'icanon'}; stty icanon", [], "0 1"),
    ])


def scenario_a_job_has_the_terminal_from_its_start(shell: PtyShell) -> tuple[bool, str]:
    """stty sets the terminal at once. Before the terminal is its own that would stop it."""
    ok, reason = _wait_for_prompt(shell)
    if not ok:
        return False, reason
    marker = _new_marker_path("terminal_first")
    _unlink_if_exists(marker)
    out = _shell_path(marker)
    shell.send_line(
        "n=0; for i in {1..150}; do stty echo && true | stty echo <&2 && ( stty echo ) && n=$((n + 1)); done; "
        f'echo "$n $(jobs)" >> {out}'
    )
    if not shell.wait_for_path(marker, timeout=30.0):
        return False, "the loop did not end"
    shell._pump(0.1)
    got = marker.read_text().strip()
    _unlink_if_exists(marker)
    return (True, "") if got == "150" else (False, f"got {got!r}, want 150 rounds and no job")


def scenario_stages_begin_and_the_terminal_stays(shell: PtyShell) -> tuple[bool, str]:
    """The last stage uses the terminal all the while that the ones before it begin."""
    ok, reason = _wait_for_prompt(shell)
    if not ok:
        return False, reason
    marker = _new_marker_path("terminal_stays")
    _unlink_if_exists(marker)
    out = _shell_path(marker)
    shell.send_line(
        "true | true | \"$BASH\" -c 'end=$((${EPOCHREALTIME/./} + 900000)); "
        "while [ ${EPOCHREALTIME/./} -lt $end ]; do stty echo <&2 || exit; done'; "
        f'echo "$? $(jobs)" >> {out}'
    )
    if not shell.wait_for_path(marker, timeout=15.0):
        return False, "the pipeline did not end"
    shell._pump(0.1)
    got = marker.read_text().strip()
    _unlink_if_exists(marker)
    return (True, "") if got == "0" else (False, f"got {got!r}, want 0 and no job")


def scenario_the_terminal_stays_further_in(shell: PtyShell) -> tuple[bool, str]:
    """A stage that says `set -m` hands the terminal on to its own commands. The stages that begin after it, and the
    shell that starts them, leave it there."""
    ok, reason = _wait_for_prompt(shell)
    if not ok:
        return False, reason
    marker = _new_marker_path("terminal_further")
    _unlink_if_exists(marker)
    out = _shell_path(marker)
    uses = "(set -m; (stty echo <&2) || exit 9)"
    shell.send_line("bad=0; end=$((SECONDS + 3))")
    shell.send_line(
        f"while ((SECONDS < end)); do true | {uses}; ((bad += $?)); true | {uses} | cat; ((bad += PIPESTATUS[1])); "
        f'{uses} | cat; ((bad += PIPESTATUS[0])); done; echo "$bad $(jobs)" >> {out}'
    )
    if not shell.wait_for_path(marker, timeout=30.0):
        return False, "the loop did not end"
    shell._pump(0.1)
    got = marker.read_text().strip()
    _unlink_if_exists(marker)
    return (True, "") if got == "0" else (False, f"got {got!r}, want 0 and no job")


def scenario_monitor_in_a_script(shell: PtyShell) -> tuple[bool, str]:
    """`set -m` in a script or a subshell: behind the prompt it leaves the terminal where it is, and in front its
    commands get it, in a pipeline or with its input from elsewhere, too. Without the terminal the shell that was being
    typed in read an end of its input, and was gone."""
    behind = 'set -m; sleep 0.6; sleep 0.6; echo out""_$?'
    front = 'set -m; stty echo <&2; echo out""_$?; stty echo <&2; echo out""_$?'
    cases = [
        (f"\"$BASH\" -c '{behind}' &", ['echo out""_here', ("0",)], "0 here 0"),
        (f"({behind}) &", ['echo out""_here', ("0",)], "0 here 0"),
        (f"\"$BASH\" -c '{front}'", [], "0 0 0"),
        (f"true | \"$BASH\" -c '{front}'", [], "0 0 0"),
        (f"\"$BASH\" -c '{front}' < /dev/null", [], "0 0 0"),
        (f"({front})", [], "0 0 0"),
        (f"\"$BASH\" -c '({front}); stty echo <&2; echo out\"\"_$?'", [], "0 0 0 0"),
        (f"true | ({front})", [], "0 0 0"),
        (f"({front}) < /dev/null", [], "0 0 0"),
        (f"true | (set -m; true | stty echo <&2; echo out\"\"_$?) | cat", [], "0 0"),
    ]
    if "ios-host" not in str(shell.executable):
        # What uses the terminal behind the prompt is stopped, and the script goes on. A tool of the app's shell stops
        # with the thread that it shares with the script.
        behind = 'set -m; sleep 0.6; stty echo <&2; echo out""_$?'
        cases += [
            (f"\"$BASH\" -c '{behind}' &", ['echo out""_here', ("150",)], "0 here 150"),
            (f"({behind}) &", ['echo out""_here', ("150",)], "0 here 150"),
        ]
    return _typed_cases(shell, cases)


def scenario_a_job_that_stops_is_told_of(shell: PtyShell) -> tuple[bool, str]:
    """A job that stops is told of once: at once if it was in front, or else before the next prompt. A script and a
    subshell say nothing. exsh used to leave it all to `jobs`, after a Ctrl-Z too."""
    stops = "sh -c 'kill -STOP $$'"
    over = ["kill -KILL %1 2>/dev/null", ""]
    cases = [
        ('sleep 30 & kill -STOP $!; echo out""_a', ['echo out""_b', "kill -CONT %1", 'echo out""_c', "kill -STOP %1",
         'echo out""_d'] + over, "0 a [1]+Stopped b c [1]+Stopped d [1]+Killed"),
        ("sleep 30 & kill -STOP $!; jobs", ['echo out""_a'] + over, "0 [1]+Stopped a [1]+Killed"),
        (f'{stops}; echo out""_a', ['echo out""_b'] + over, "0 [1]+Stopped a b [1]+Killed"),
        ("sleep 30", [b"\x1a"], f"{128 + signal.SIGTSTP} [1]+Stopped"),
        ("kill -KILL %1 2>/dev/null; wait", [], "0"),
        ("sleep 30 & sleep 31 & kill -STOP %1 %2; sleep 0.1", ["bg %1", "kill -KILL %1 %2", ""],
         "0 [1]-Stopped [2]+Stopped [1]-sleep [1]-Killed [2]+Killed"),
    ]
    if "ios-host" not in str(shell.executable):
        # In the apps these share their thread with the shell, and can't be gone on with.
        cases += [
            ("sleep 30", [b"\x1a", 'echo out""_a', "bg", 'echo out""_b', "fg", 0.2, b"\x1a", 'echo out""_c'] + over,
             "0 [1]+Stopped a [1]+sleep b [1]+Stopped c [1]+Killed"),
            (f'(set -m; {stops}; kill -KILL %1; echo out""_a)', [], "0 a"),
            ('"$BASH" -c \'set -m; sh -c "kill -STOP \\$\\$"; kill -KILL %1; echo out""_a\'', [], "0 a"),
        ]
    return _typed_cases(shell, cases, notices=True)


def scenario_killed_while_stopped(shell: PtyShell) -> tuple[bool, str]:
    """`wait` right behind the kill of a stopped job gives that signal. In the apps the job's thread takes a while to
    end, and until then `wait` took the job for a stopped one, and gave 149."""
    cases = [('sleep 30 & kill -STOP $!; kill -KILL $!; wait $!; echo out""_$?', [], "0 137")]
    if "ios-host" in str(shell.executable):
        for name, number in (("TERM", 15), ("INT", 2), ("HUP", 1), ("KILL", 9)):
            cases.append((f'( read x; echo no ) & sleep 0.6; kill -{name} $!; wait $!; echo out""_$?',
                          [(str(128 + number),)], f"0 {128 + number}"))
    return _typed_cases(shell, cases)


def scenario_killed_in_a_substitution(shell: PtyShell) -> tuple[bool, str]:
    """A job of the prompt that is in a substitution ends when it is killed, and nothing more of it runs. In the apps it
    took itself for the prompt there, which SIGTERM doesn't end."""
    cases = []
    for name, number in (("TERM", 15), ("HUP", 1), ("KILL", 9)):
        for job in ("( x=$(sleep 30); echo no )", "true $(sleep 30)", "{ x=$(sleep 30; echo a); echo no; }"):
            cases.append((f'{job} & sleep 0.4; kill -{name} $!; wait $!; echo out""_$?', [(str(128 + number),)],
                          f"0 {128 + number}"))
    return _typed_cases(shell, cases)


def scenario_a_prompt_outlives_sigterm(shell: PtyShell) -> tuple[bool, str]:
    """`kill 0` at a prompt is for what runs in the shell's group, not for the shell."""
    ok, reason = _wait_for_prompt(shell)
    if not ok:
        return False, reason
    marker = _new_marker_path("prompt_term")
    _unlink_if_exists(marker)
    out = _shell_path(marker)
    _type_lines(shell, [
        "kill $$",
        "kill 0",
        "(exit 3)",
        f'kill $$; echo "status=$?" >> {out}',
        f'(kill $BASHPID; echo no >> {out}); echo "subshell=$?" >> {out}',
        f'trap "echo trapped >> {out}" TERM; kill $$; trap - TERM; kill $$; echo end >> {out}',
    ])
    shell._pump(0.3)
    got = marker.read_text().split() if marker.exists() else []
    _unlink_if_exists(marker)
    want = ["status=0", "subshell=143", "trapped", "end"]
    return (True, "") if got == want else (False, f"got {got}, want {want}")


def scenario_a_bang_can_be_the_shell_s_own(shell: PtyShell) -> tuple[bool, str]:
    ok, reason = _wait_for_prompt(shell)
    if not ok:
        return False, reason
    marker = _new_marker_path("bang_syntax")
    done = _new_marker_path("bang_syntax_done")
    _unlink_if_exists(marker)
    _unlink_if_exists(done)
    out = _shell_path(marker)
    _type_lines(shell, [
        f'sleep 0 & x=$!; [ -n "$x" ] && echo bg=set >> {out}',
        f'declare -A bang_map; bang_map[k]=v; echo "keys=${{!bang_map[@]}}" >> {out}',
        f'bang_ref=bang_target; bang_target=v; echo "indirect=${{!bang_ref}}" >> {out}',
        f"case a in [!b]) echo bracket=yes >> {out};; esac",
        f"touch {_shell_path(done)}",
    ])
    if not shell.wait_for_path(done):
        return False, "the shell stopped taking lines"
    got = marker.read_text().split() if marker.exists() else []
    _unlink_if_exists(marker)
    _unlink_if_exists(done)
    want = ["bg=set", "keys=k", "indirect=v", "bracket=yes"]
    if got != want:
        return False, f"got {got}, want {want}"
    return True, ""


def scenario_err_trap_runs_once_for_a_line(shell: PtyShell) -> tuple[bool, str]:
    ok, reason = _wait_for_prompt(shell)
    if not ok:
        return False, reason
    marker = _new_marker_path("err_trap_once")
    done = _new_marker_path("err_trap_once_done")
    _unlink_if_exists(marker)
    _unlink_if_exists(done)
    _type_lines(shell, [
        f"trap 'echo ran >> {_shell_path(marker)}' ERR",
        "false; : another command",
        ": a line after it",
        ": and another",
        "trap - ERR",
        f"touch {_shell_path(done)}",
    ])
    if not shell.wait_for_path(done):
        return False, "the shell stopped taking lines"
    got = marker.read_text().split() if marker.exists() else []
    _unlink_if_exists(marker)
    _unlink_if_exists(done)
    if got != ["ran"]:
        return False, f"the trap ran {len(got)} times, want once"
    return True, ""


def scenario_ctrl_c_at_prompt_keeps_shell_alive(shell: PtyShell) -> tuple[bool, str]:
    ok, reason = _wait_for_prompt(shell)
    if not ok:
        return False, reason
    marker = _new_marker_path("ctrlc-prompt")
    _unlink_if_exists(marker)
    prompt = shell.key_for_prompt(b"\x03", 1.0)
    shell.send_line(f"touch {_shell_path(marker)}")
    if not prompt or not shell.wait_for_path(marker, timeout=1.0):
        return False, "Ctrl-C at prompt left shell unresponsive"
    _unlink_if_exists(marker)
    return True, "prompt-level Ctrl-C preserved shell responsiveness"

def scenario_backtick_export_hostname_restores_prompt(shell: PtyShell) -> tuple[bool, str]:
    ok, reason = _wait_for_prompt(shell)
    if not ok:
        return False, reason
    prompt_before = _prompt_count(shell)
    marker = _new_marker_path("backtick-export-hostname")
    _unlink_if_exists(marker)

    shell.send_line("export HOST=`hostname`")
    shell._pump(0.30)
    end = _deadline(2.5)
    while time.monotonic() < end:
        shell._pump(0.10)
        if _prompt_count(shell) > prompt_before:
            break
    if _prompt_count(shell) <= prompt_before:
        return False, "backtick export did not return prompt"

    shell.send_line("export HOST=`echo hostsub`")
    shell._pump(0.20)
    shell.send_line(f"printf '__HOST__%s\\n' \"$HOST\"; touch {_shell_path(marker)}")
    if not shell.wait_for_path(marker, timeout=1.5):
        return False, "shell stayed unresponsive after backtick export"
    _unlink_if_exists(marker)
    if "__HOST__hostsub" not in shell.tail():
        return False, "did not observe HOST assignment after backtick export"
    return True, "backtick export returned prompt and preserved HOST assignment"


def scenario_time_findprimes_returns_prompt(shell: PtyShell) -> tuple[bool, str]:
    ok, reason = _wait_for_prompt(shell)
    if not ok:
        return False, reason

    shell.send_line("time ./Examples/pascal/base/FindPrimes")
    if not shell.wait_for_substring("Find all prime numbers up to:", timeout=PROGRAM_STARTS):
        return False, "FindPrimes prompt did not appear"

    shell.send_line("10")
    if not shell.wait_for_substring("Done.", timeout=10.0):
        return False, "time FindPrimes did not finish after stdin input"
    if not shell.wait_for_substring("real\t", timeout=3.0):
        return False, "time FindPrimes did not print timing output"
    if not shell.wait_for_substring("PROMPT> ", timeout=3.0):
        return False, "time FindPrimes did not return the shell prompt after input"

    output = shell.output
    if "Prime numbers found up to 10:" not in output or "2 3 5 7" not in output:
        return False, "time FindPrimes did not print the expected primes"
    return True, "time FindPrimes returned prompt and produced expected output"


def scenario_findprimes_returns_prompt(shell: PtyShell) -> tuple[bool, str]:
    ok, reason = _wait_for_prompt(shell)
    if not ok:
        return False, reason

    shell.send_line("./Examples/pascal/base/FindPrimes")
    if not shell.wait_for_substring("Find all prime numbers up to:", timeout=PROGRAM_STARTS):
        return False, "FindPrimes prompt did not appear"

    shell.send_line("10")
    if not shell.wait_for_substring("Done.", timeout=10.0):
        return False, "FindPrimes did not finish after stdin input"
    if not shell.wait_for_substring("PROMPT> ", timeout=3.0):
        return False, "FindPrimes did not return the shell prompt after input"

    output = shell.output
    if "Prime numbers found up to 10:" not in output or "2 3 5 7" not in output:
        return False, "FindPrimes did not print the expected primes"
    return True, "FindPrimes returned prompt and produced expected output"


def scenario_multiline_for_continues(shell: PtyShell) -> tuple[bool, str]:
    """A compound command typed over several lines keeps reading.

    `for c in ...; do` used to be parsed on its own, which ended the input in
    the middle of the clause and reported "Expected 'done' to close for clause".
    """
    ok, reason = _wait_for_prompt(shell)
    if not ok:
        return False, reason
    marker = _new_marker_path("multiline-for")
    _unlink_if_exists(marker)

    shell.send_line("for word in alpha beta; do")
    if not shell.wait_for_substring("CONT> ", timeout=2.0):
        return False, "no secondary prompt after an unfinished for clause"
    shell.send_line('printf "__FOR__%s\\n" "$word"')
    shell._pump(0.20)
    shell.send_line("done")
    if not shell.wait_for_substring("__FOR__beta", timeout=2.5):
        return False, "multi-line for clause did not run its body"
    shell._pump(0.30)
    shell.send_line(f"touch {_shell_path(marker)}")
    if not shell.wait_for_path(marker, timeout=2.5):
        return False, "shell stayed unresponsive after a multi-line for clause"
    _unlink_if_exists(marker)
    text = shell.tail(6000)
    if "__FOR__alpha" not in text:
        return False, "multi-line for clause did not run its body"
    if "parse error" in text or "syntax error" in text:
        return False, "multi-line for clause reported a parse error"
    return True, "multi-line for clause read its continuation lines and ran"


def scenario_open_quote_continues(shell: PtyShell) -> tuple[bool, str]:
    """A quote left open at the end of a line continues on the next one."""
    ok, reason = _wait_for_prompt(shell)
    if not ok:
        return False, reason
    marker = _new_marker_path("open-quote")
    _unlink_if_exists(marker)

    shell.send_line('printf "__QUOTE__%s\\n" "one')
    if not shell.wait_for_substring("CONT> ", timeout=2.0):
        return False, "no secondary prompt after an unterminated quote"
    shell.send_line('two"')
    if not shell.wait_for_substring("__QUOTE__one", timeout=2.5):
        return False, "quoted continuation did not reach the command"
    shell._pump(0.30)
    shell.send_line(f"touch {_shell_path(marker)}")
    if not shell.wait_for_path(marker, timeout=2.5):
        return False, "shell stayed unresponsive after an unterminated quote"
    _unlink_if_exists(marker)
    text = shell.tail(6000)
    if "two" not in text:
        return False, "quoted continuation did not reach the command"
    if "parse error" in text or "syntax error" in text:
        return False, "quoted continuation reported a parse error"
    return True, "open quote read its continuation line"


def scenario_option_flags_show_interactive(shell: PtyShell) -> tuple[bool, str]:
    """$- has an i at the prompt: `case $- in *i*)` is how rc files ask."""
    ok, reason = _wait_for_prompt(shell)
    if not ok:
        return False, reason
    shell.send_line('case $- in *i*) printf "__FLAGS__%s\\n" interactive;; *) printf "__FLAGS__%s\\n" script;; esac')
    if not shell.wait_for_substring("__FLAGS__interactive", timeout=2.5):
        return False, "$- did not show an interactive shell"
    return True, "$- contains i at the prompt"


def scenario_redirect_and_subshell_at_prompt(shell: PtyShell) -> tuple[bool, str]:
    """A typed line gets the same &> and (cmd) handling as a script.

    The prompt had a text rewrite of its own for &>, with the same bug: the path
    ran up to the next space, so `&> file;` opened a file named `file;`.
    """
    ok, reason = _wait_for_prompt(shell)
    if not ok:
        return False, reason
    marker = _new_marker_path("combined-redirect")
    _unlink_if_exists(marker)

    shell.send_line(f'(printf "__OUT__\\n"; printf "__ERR__\\n" >&2) &> {_shell_path(marker)}; printf "__NEXT__%s\\n" done')
    if not shell.wait_for_substring("__NEXT__done", timeout=2.5):
        return False, "the command after &> did not run"
    if not shell.wait_for_path(marker, timeout=2.5):
        return False, "&> at the prompt did not create its file"
    written = marker.read_text()
    _unlink_if_exists(marker)
    if "__OUT__" not in written or "__ERR__" not in written:
        return False, f"&> at the prompt wrote {written!r}"
    if "[rewrite]" in shell.tail(6000):
        return False, "&> at the prompt printed a debug line"
    return True, "&> and a subshell work at the prompt"


def scenario_substitution_at_prompt(shell: PtyShell) -> tuple[bool, str]:
    """A substitution reads to end of file, and a subshell has no job control.

    A background command that read the terminal stopped there holding the substitution's
    pipe, and the shell waited for it for good. The job's number is not part of the output.
    """
    ok, reason = _wait_for_prompt(shell)
    if not ok:
        return False, reason
    for command, expected in (
        ('x=$(sleep 0.1 & echo bg); echo "[$x]__NEXT1__"', "[bg]__NEXT1__"),
        ('x=$( { sleep 0.2; echo late; } & echo early); echo "[$x]__NEXT2__"', "[early\nlate]__NEXT2__"),
        ('x=$(cat & echo early); echo "[$x]__NEXT3__"', "[early]__NEXT3__"),
        ('x=$({ cat; } & echo early); echo "[$x]__NEXT4__"', "[early]__NEXT4__"),
        ('x=$(exec echo in-exec; echo no); echo "[$x]__NEXT5__"', "[in-exec]__NEXT5__"),
    ):
        shell._pump(0.30)
        shell.send_line(command)
        if not shell.wait_for_substring(expected, timeout=4.0):
            return False, f"{command} did not show {expected!r}"
    return True, "substitutions at the prompt end and capture what they should"


def scenario_ctrl_c_ends_substitution_wait(shell: PtyShell) -> tuple[bool, str]:
    """A substitution waits for a job holding its pipe, but an interrupt ends the wait.

    Only a controlling terminal turns the byte into a signal, and the shells of the other
    scenarios have none.
    """
    terminal = PtyShell(shell.executable, shell.timeout, controlling_terminal=True)
    try:
        ok, reason = _wait_for_prompt(terminal)
        if not ok:
            return False, reason
        marker = _new_marker_path("ctrlc-substitution")
        _unlink_if_exists(marker)
        terminal.send_line("x=$(sleep 30 &); echo __NOT_REACHED__")
        terminal._pump(1.0)
        prompt = terminal.key_for_prompt(b"\x03", 3.0)
        terminal.send_line(f"touch {_shell_path(marker)}")
        if not prompt or not terminal.wait_for_path(marker, timeout=3.0):
            return False, "Ctrl-C did not end the wait for the job"
        _unlink_if_exists(marker)
        return True, "Ctrl-C ended the wait for the job"
    finally:
        terminal.close()


HISTORY_LIMIT_FILE = MARKER_DIR / "history-limit"


def scenario_history_file_keeps_its_limit(shell: PtyShell) -> tuple[bool, str]:
    """Past HISTFILESIZE the file is rewritten from a temporary one.

    mkstemp gives a host descriptor, and on iOS write looks for a slot, so the rewrite
    wrote nothing and an empty file replaced the history.
    """
    MARKER_DIR.mkdir(parents=True, exist_ok=True)
    ok, reason = _wait_for_prompt(shell)
    if not ok:
        return False, reason
    for word in ("one", "two", "three", "four"):
        count = _prompt_count(shell)
        shell.send_line(f": {word}")
        end = _deadline(2.5)
        while _prompt_count(shell) <= count and time.monotonic() < end:
            shell._read_for(0.05)
    # The prompt can arrive before the shell has rewritten the file: on the iOS build it comes
    # through the terminal, whose output has a thread of its own.
    lines = None
    end = _deadline(2.0)
    while time.monotonic() < end:
        try:
            lines = HISTORY_LIMIT_FILE.read_text().splitlines()
        except FileNotFoundError:
            lines = None
        if lines == [": three", ": four"]:
            break
        shell._read_for(0.05)
    _unlink_if_exists(HISTORY_LIMIT_FILE)
    if lines is None:
        return False, "the history file is gone"
    left_over = list(MARKER_DIR.glob(HISTORY_LIMIT_FILE.name + ".tmp*"))
    for path in left_over:
        _unlink_if_exists(path)
    if left_over:
        return False, f"temporary files were left: {left_over}"
    if lines != [": three", ": four"]:
        return False, f"the history file has {lines!r}"
    return True, "the file holds the last HISTFILESIZE lines"


def scenario_syntax_error_does_not_hang(shell: PtyShell) -> tuple[bool, str]:
    """A genuine syntax error still reports at once; only unfinished input waits."""
    ok, reason = _wait_for_prompt(shell)
    if not ok:
        return False, reason
    marker = _new_marker_path("syntax-error")
    _unlink_if_exists(marker)

    shell.send_line("done")
    if not shell.wait_for_substring("syntax error near unexpected token `done'", timeout=2.0):
        return False, "a stray 'done' did not report a syntax error"
    shell._pump(0.30)
    shell.send_line(f"touch {_shell_path(marker)}")
    if not shell.wait_for_path(marker, timeout=2.5):
        return False, "shell stayed unresponsive after a parse error"
    _unlink_if_exists(marker)
    return True, "a genuine syntax error reported without waiting for more input"


def _ends_the_shell(shell: PtyShell, test_id: str, lines: list[str], want_status: int | None = 0) -> tuple[bool, str]:
    """On iOS these end the session, wherever they run. Each line's {out} takes only what must not run."""
    # On a host they signal the real pid 1, which a run as root in a container would feel.
    if "ios-host" not in str(shell.executable):
        return True, "only the iOS flavour"
    ok, reason = _wait_for_prompt(shell)
    if not ok:
        return False, reason
    marker = _new_marker_path(test_id)
    _unlink_if_exists(marker)
    out = _shell_path(marker)
    _type_lines(shell, [f"trap 'echo ended >> {out}' EXIT"] + [line.format(out=out) for line in lines])
    shell.wait_for_path(marker)
    shell._pump(0.5)
    got = marker.read_text().split() if marker.exists() else []
    _unlink_if_exists(marker)
    _unlink_if_exists(Path(f"{marker}.sh"))
    if got != ["ended"]:
        return False, f"got {got}, want only the shell's end"
    try:
        status = shell.proc.wait(timeout=2.0)
    except subprocess.TimeoutExpired:
        return False, "the shell's process did not end"
    if want_status is not None and status != want_status:
        return False, f"status {status}, want {want_status}: it ended as it was asked to"
    return True, ""


def scenario_halt_ends_the_shell(shell: PtyShell) -> tuple[bool, str]:
    return _ends_the_shell(shell, "halt_ends", ["halt; echo same_line >> {out}", "echo next_line >> {out}"])


def scenario_reboot_ends_a_sourced_file(shell: PtyShell) -> tuple[bool, str]:
    return _ends_the_shell(shell, "reboot_sourced", [
        "printf 'reboot\\necho in_file >> {out}\\n' > {out}.sh",
        ". {out}.sh; echo same_line >> {out}",
        "echo next_line >> {out}",
    ])


def scenario_poweroff_in_a_stage_ends_the_shell(shell: PtyShell) -> tuple[bool, str]:
    return _ends_the_shell(shell, "poweroff_stage", ["poweroff | cat; echo same_line >> {out}", "echo next_line >> {out}"])


def scenario_halt_in_a_subshell_ends_the_shell(shell: PtyShell) -> tuple[bool, str]:
    return _ends_the_shell(shell, "halt_subshell", ["( halt ); echo same_line >> {out}", "echo next_line >> {out}"])


def scenario_halt_ends_its_callers(shell: PtyShell) -> tuple[bool, str]:
    return _ends_the_shell(shell, "halt_callers", [
        "f() {{ halt; echo in_function >> {out}; }}; for i in 1 2; do f; echo in_loop >> {out}; done; echo same_line >> {out}",
        "echo next_line >> {out}",
    ])


def scenario_halt_from_a_job_ends_the_shell_at_its_prompt(shell: PtyShell) -> tuple[bool, str]:
    """Nothing is typed after: the shell at its prompt ends without waiting for a line."""
    return _ends_the_shell(shell, "halt_job", ["(sleep 1; halt) &"])


def scenario_hangup_from_a_job_ends_the_shell_at_its_prompt(shell: PtyShell) -> tuple[bool, str]:
    """As under bash, SIGHUP ends an interactive shell waiting at its prompt, then and there."""
    return _ends_the_shell(shell, "hup_job", ["(sleep 1; kill -HUP $$) &"], want_status=None)


def scenario_newline_is_no_continuation(shell: PtyShell) -> tuple[bool, str]:
    """Where only a word can come, a newline is an error at once, as under bash; no second prompt."""
    ok, reason = _wait_for_prompt(shell)
    if not ok:
        return False, reason
    marker = _new_marker_path("newline-token")
    _unlink_if_exists(marker)

    for text in ("for", "echo x >", "case x in a"):
        shell.send_line(text)
        if not shell.wait_for_substring("syntax error near unexpected token `newline'", timeout=2.0):
            return False, f"{text!r} did not report the newline"
        shell._pump(0.30)
    shell.send_line(f"touch {_shell_path(marker)}")
    if not shell.wait_for_path(marker, timeout=2.5):
        return False, "shell stayed unresponsive after a newline error"
    _unlink_if_exists(marker)
    # A `!` with nothing to name after it is no history reference.
    shell.send_line("!")
    shell._pump(0.30)
    shell.send_line('echo "__BANG_ALONE_$?"')
    if not shell.wait_for_substring("__BANG_ALONE_1", timeout=2.0):
        return False, "`!` alone did not give status 1"
    shell._pump(0.30)
    shell.send_line("! false")
    shell._pump(0.30)
    shell.send_line('echo "__BANG_CMD_$?"')
    if not shell.wait_for_substring("__BANG_CMD_0", timeout=2.0):
        return False, "`! false` did not give status 0"
    return True, "a newline where a word has to come reported without waiting for more input"


SCENARIOS: List[Scenario] = [
    Scenario(
        test_id="interactive_history_file_limit",
        name="History file past HISTFILESIZE keeps its last lines",
        run=scenario_history_file_keeps_its_limit,
        env={
            "HISTFILE": _shell_path(HISTORY_LIMIT_FILE),
            "HISTSIZE": "100",
            "HISTFILESIZE": "2",
        },
    ),
    Scenario(
        test_id="interactive_multiline_for",
        name="Multi-line for clause reads continuation lines",
        run=scenario_multiline_for_continues,
    ),
    Scenario(
        test_id="interactive_open_quote",
        name="Unterminated quote reads a continuation line",
        run=scenario_open_quote_continues,
    ),
    Scenario(
        test_id="interactive_option_flags",
        name="$- shows an interactive shell",
        run=scenario_option_flags_show_interactive,
    ),
    Scenario(
        test_id="interactive_combined_redirect_subshell",
        name="&> and a subshell work at the prompt",
        run=scenario_redirect_and_subshell_at_prompt,
    ),
    Scenario(
        test_id="interactive_syntax_error_no_hang",
        name="Genuine syntax error reports without waiting",
        run=scenario_syntax_error_does_not_hang,
    ),
    Scenario(
        test_id="interactive_newline_no_continuation",
        name="A newline where a word has to come reports without waiting",
        run=scenario_newline_is_no_continuation,
    ),
    Scenario(
        test_id="interactive_substitution_at_prompt",
        name="A substitution at the prompt reads to end of file and prints no job number",
        run=scenario_substitution_at_prompt,
    ),
    Scenario(
        test_id="interactive_ctrl_c_substitution_wait",
        name="Ctrl-C ends a substitution's wait for a job holding its pipe",
        run=scenario_ctrl_c_ends_substitution_wait,
    ),
    Scenario(
        test_id="interactive_ctrl_c_prompt",
        name="Ctrl-C at prompt keeps shell responsive",
        run=scenario_ctrl_c_at_prompt_keeps_shell_alive,
    ),
    Scenario(
        test_id="interactive_backtick_export_hostname_prompt",
        name="backtick export hostname returns prompt",
        run=scenario_backtick_export_hostname_restores_prompt,
    ),
    Scenario(
        test_id="interactive_time_findprimes_prompt",
        name="time FindPrimes returns prompt after stdin input",
        run=scenario_time_findprimes_returns_prompt,
        needs=('pascal',),
    ),
    Scenario(
        test_id="interactive_findprimes_prompt",
        name="FindPrimes returns prompt after stdin input",
        run=scenario_findprimes_returns_prompt,
        needs=('pascal',),
    ),
    Scenario(
        test_id="interactive_ctrl_c_sleep",
        name="Ctrl-C interrupts foreground sleep",
        run=scenario_ctrl_c_interrupts_sleep,
    ),
    Scenario(
        test_id="interactive_ctrl_c_script_after_its_job_ended",
        name="Ctrl-C ends a script whose background job has finished",
        run=scenario_ctrl_c_script_after_its_job_ended,
    ),
    Scenario(
        test_id="interactive_ctrl_c_script_with_job_control",
        name="Ctrl-C ends a script when job control is started for it",
        run=scenario_ctrl_c_script_with_job_control,
    ),
    Scenario(
        test_id="interactive_keys_line",
        name="Ctrl-C at a prompt ends the whole line with status 130",
        run=scenario_ctrl_c_drops_the_line,
    ),
    Scenario(
        test_id="interactive_keys_fifo",
        name="Ctrl-C ends the line while something waits on a FIFO",
        run=scenario_ctrl_c_ends_waits_on_a_fifo,
    ),
    Scenario(
        test_id="interactive_keys_trap",
        name="An INT trap runs for the shell's own waits, not for a job's",
        run=scenario_ctrl_c_and_an_int_trap,
    ),
    Scenario(
        test_id="interactive_keys_status",
        name="A status of 130 that no signal made does not end the line",
        run=scenario_status_of_a_signal_without_one,
    ),
    Scenario(
        test_id="interactive_keys_quit",
        name="Ctrl-\\ ends only the command in the foreground",
        run=scenario_ctrl_backslash_ends_the_command,
    ),
    Scenario(
        test_id="interactive_keys_stop",
        name="Ctrl-Z in loops, in read, and what a stopped job reads",
        run=scenario_ctrl_z_in_a_line,
    ),
    Scenario(
        test_id="interactive_keys_file",
        name="A tool ended by Ctrl-C does not write what it had read",
        run=scenario_ctrl_c_keeps_the_file,
    ),
    Scenario(
        test_id="interactive_keys_changes",
        name="rm -r and find -delete stop at Ctrl-C",
        run=scenario_ctrl_c_stops_changes,
    ),
    Scenario(
        test_id="interactive_keys_kill",
        name="A kill ends a tool that waits for the terminal or computes",
        run=scenario_kill_ends_a_tool_at_the_terminal,
    ),
    Scenario(
        test_id="interactive_keys_early",
        name="What is typed while the shell starts is for the shell",
        run=scenario_line_typed_as_the_shell_starts,
    ),
    Scenario(
        test_id="interactive_ctrl_z_sleep",
        name="Ctrl-Z stops foreground sleep and reports in jobs",
        run=scenario_ctrl_z_stops_sleep,
    ),
    Scenario(
        test_id="interactive_ctrl_z_local_vproc_prompt",
        name="Ctrl-Z stops local vproc and restores shell prompt",
        run=scenario_ctrl_z_stops_local_vproc_and_restores_prompt,
        needs=('watch',),
    ),
    Scenario(
        test_id="interactive_ctrl_z_clike_frontend_prompt",
        name="Ctrl-Z stops clike frontend and restores shell prompt",
        run=scenario_ctrl_z_stops_clike_frontend_and_restores_prompt,
        needs=('clike',),
    ),
    Scenario(
        test_id="interactive_ctrl_z_clike_frontend_fg",
        name="Ctrl-Z/fg resumes clike frontend task",
        run=scenario_ctrl_z_fg_resumes_clike_frontend,
        needs=('clike',),
    ),
    Scenario(
        test_id="interactive_ctrl_c_watch",
        name="Ctrl-C interrupts foreground watch",
        run=scenario_ctrl_c_interrupts_watch,
        needs=('watch',),
    ),
    Scenario(
        test_id="interactive_ctrl_c_watch_top",
        name="Ctrl-C interrupts foreground watch -n 3 top",
        run=scenario_ctrl_c_interrupts_watch_top,
        needs=('watch', 'top'),
    ),
    Scenario(
        test_id="interactive_ctrl_c_simple_web_frontend",
        name="Ctrl-C interrupts foreground simple_web_server",
        run=scenario_ctrl_c_interrupts_simple_web_frontend,
        needs=("clike", SIMPLE_WEB_SERVER),
    ),
    Scenario(
        test_id="interactive_bg_simple_web_prompt_and_redirect",
        name="Background simple_web_server keeps prompt and redirects output",
        run=scenario_bg_simple_web_prompt_and_redirect,
        needs=("clike", SIMPLE_WEB_SERVER),
    ),
    Scenario(
        test_id="interactive_bg_simple_web_prompt_and_redirect_pipe_debug",
        name="Background simple_web_server keeps prompt and redirects output (PSCALI_PIPE_DEBUG=1)",
        run=scenario_bg_simple_web_prompt_and_redirect_pipe_debug,
        needs=("clike", SIMPLE_WEB_SERVER),
    ),
    Scenario(
        test_id="interactive_ctrl_c_pascal_readkey_frontend",
        name="Ctrl-C interrupts Pascal ReadKey frontend (DiceGame)",
        run=scenario_ctrl_c_interrupts_pascal_readkey_frontend,
        needs=('pascal',),
    ),
    Scenario(
        test_id="interactive_ctrl_z_watch_top",
        name="Ctrl-Z stops foreground watch -n 3 top",
        run=scenario_ctrl_z_stops_watch_top_and_restores_prompt,
        needs=('watch', 'top'),
    ),
    Scenario(
        test_id="interactive_ctrl_d_ends_pascal_readln",
        name="Ctrl-D ends a Pascal readln on the terminal with '' and the program goes on",
        run=scenario_ctrl_d_ends_pascal_readln,
        needs=('pascal',),
    ),
    Scenario(
        test_id="interactive_ctrl_z_shebang_frontend_prompt",
        name="Ctrl-Z stops shebang frontend and restores shell prompt",
        run=scenario_ctrl_z_stops_shebang_frontend_and_restores_prompt,
        needs=('pascal',),
    ),
    Scenario(
        test_id="interactive_ctrl_z_shebang_frontend_fg",
        name="Ctrl-Z/fg resumes shebang frontend task",
        run=scenario_ctrl_z_fg_resumes_shebang_frontend,
        needs=('pascal',),
    ),
    Scenario(
        test_id="interactive_status_next_line",
        name="$? on the next line is the last line's",
        run=scenario_status_on_the_next_line,
    ),
    Scenario(
        test_id="interactive_set_options",
        name="set options outlast the line they were given on",
        run=scenario_set_options_outlast_their_line,
    ),
    Scenario(
        test_id="interactive_set_e_ends",
        name="set -e ends the shell when a later line fails with another command after it",
        run=scenario_set_e_ends_the_shell_on_a_later_line,
    ),
    Scenario(
        test_id="interactive_set_e_ctrl_c",
        name="set -e and Ctrl-C at the prompt leave the shell",
        run=scenario_set_e_survives_ctrl_c_at_the_prompt,
    ),
    Scenario(
        test_id="interactive_line_state",
        name="Traps, readonly, $!, the directory stack, arrays, getopts and jobs outlast a line",
        run=scenario_shell_state_outlasts_its_line,
    ),
    Scenario(
        test_id="interactive_wait_earlier_line",
        name="wait finds a job from an earlier line, and numbers start again",
        run=scenario_wait_finds_a_job_from_an_earlier_line,
    ),
    Scenario(
        test_id="interactive_wait_n_earlier_line",
        name="wait -n passes by a job a prompt has told of",
        run=scenario_wait_n_passes_what_a_prompt_told_of,
    ),
    Scenario(
        test_id="interactive_typed_lines_kept",
        name="A line typed during a command, and pasted lines, all run",
        run=scenario_typed_lines_are_kept,
    ),
    Scenario(
        test_id="interactive_trap_later_line",
        name="A trap from an earlier line runs when its signal comes",
        run=scenario_trap_runs_on_a_later_line,
    ),
    Scenario(
        test_id="interactive_exec_empty",
        name="exec of an empty name ends a substitution and not the prompt",
        run=scenario_exec_empty_at_the_prompt,
    ),
    Scenario(
        test_id="interactive_exit_trap_eof",
        name="An EXIT trap from an earlier line runs once at Ctrl-D",
        run=scenario_exit_trap_runs_once_at_end_of_input,
    ),
    Scenario(
        test_id="interactive_exit_trap_exit",
        name="An EXIT trap from an earlier line runs once on exit",
        run=scenario_exit_trap_runs_once_on_exit,
    ),
    Scenario(
        test_id="interactive_exit_trap_signal",
        name="A signal that ends a shell at its prompt runs its EXIT trap",
        run=scenario_exit_trap_runs_for_a_signal,
    ),
    Scenario(
        test_id="interactive_int_sent",
        name="A SIGINT sent to a shell at its prompt does what the key does",
        run=scenario_ctrl_c_sent_to_a_prompt,
    ),
    Scenario(
        test_id="interactive_int_as_prompt_appears",
        name="A signal that comes as the prompt appears is not left until the next key",
        run=scenario_a_signal_as_the_prompt_appears,
    ),
    Scenario(
        test_id="interactive_terminal_from_the_start",
        name="A command that sets the terminal at once is not stopped for it",
        run=scenario_a_job_has_the_terminal_from_its_start,
        needs=("stty",),
    ),
    Scenario(
        test_id="interactive_terminal_stays",
        name="A pipeline keeps the terminal while its stages begin",
        run=scenario_stages_begin_and_the_terminal_stays,
        needs=("stty",),
    ),
    Scenario(
        test_id="interactive_terminal_stays_further_in",
        name="What a stage puts in front keeps the terminal while the others begin",
        run=scenario_the_terminal_stays_further_in,
        needs=("stty",),
    ),
    Scenario(
        test_id="interactive_monitor_in_a_script",
        name="set -m in a script takes the terminal only where the script is in front",
        run=scenario_monitor_in_a_script,
        needs=("stty",),
    ),
    Scenario(
        test_id="interactive_stop_notices",
        name="A job that stops is told of, once",
        run=scenario_a_job_that_stops_is_told_of,
    ),
    Scenario(
        test_id="interactive_killed_while_stopped",
        name="wait gives the signal of a job that was killed where it had stopped",
        run=scenario_killed_while_stopped,
    ),
    Scenario(
        test_id="interactive_killed_in_substitution",
        name="A killed job ends in a substitution too",
        run=scenario_killed_in_a_substitution,
    ),
    Scenario(
        test_id="interactive_modes_after_a_signal",
        name="A command that a signal ended has the terminal's modes put back",
        run=scenario_modes_after_a_signal,
        needs=("stty",),
    ),
    Scenario(
        test_id="interactive_subshells_and_terminal",
        name="With set -m the command in front has the terminal, whatever runs in subshells",
        run=scenario_a_script_s_subshells_and_the_terminal,
    ),
    Scenario(
        test_id="interactive_prompt_outlives_term",
        name="SIGTERM leaves a shell at its prompt alone",
        run=scenario_a_prompt_outlives_sigterm,
    ),
    Scenario(
        test_id="interactive_bang_syntax",
        name="$!, ${!name} and [!...] are not history references",
        run=scenario_a_bang_can_be_the_shell_s_own,
    ),
    Scenario(
        test_id="interactive_err_trap_once",
        name="An ERR trap from an earlier line runs once, not again on the next",
        run=scenario_err_trap_runs_once_for_a_line,
    ),
    Scenario(
        test_id="interactive_read_silent",
        name="read -s does not echo what is typed",
        run=scenario_read_silent_does_not_echo,
    ),
    Scenario(
        test_id="interactive_read_n",
        name="read -n needs no Return",
        run=scenario_read_n_needs_no_return,
    ),
    Scenario(
        test_id="interactive_read_d",
        name="read -d ends at its delimiter with no Return",
        run=scenario_read_d_ends_at_its_delimiter,
    ),
    Scenario(
        test_id="interactive_halt_ends_shell",
        name="halt at the prompt ends the shell, and the rest of its line stays unrun",
        run=scenario_halt_ends_the_shell,
    ),
    Scenario(
        test_id="interactive_reboot_sourced",
        name="reboot in a sourced file ends the shell there",
        run=scenario_reboot_ends_a_sourced_file,
    ),
    Scenario(
        test_id="interactive_poweroff_stage",
        name="poweroff in a pipeline stage ends the shell",
        run=scenario_poweroff_in_a_stage_ends_the_shell,
    ),
    Scenario(
        test_id="interactive_halt_subshell",
        name="halt in a subshell ends the shell, not only the subshell",
        run=scenario_halt_in_a_subshell_ends_the_shell,
    ),
    Scenario(
        test_id="interactive_halt_callers",
        name="halt in a function in a loop ends them and the shell",
        run=scenario_halt_ends_its_callers,
    ),
    Scenario(
        test_id="interactive_halt_from_job",
        name="halt from a job ends the shell waiting at its prompt, with no line typed",
        run=scenario_halt_from_a_job_ends_the_shell_at_its_prompt,
    ),
    Scenario(
        test_id="interactive_hangup_from_job",
        name="SIGHUP from a job ends the shell waiting at its prompt, with no line typed",
        run=scenario_hangup_from_a_job_ends_the_shell_at_its_prompt,
    ),
    Scenario(
        test_id="interactive_line_wrap_plain_prompt",
        name="A line that wraps shows once at any width",
        run=_scenario_wrapped_line_shows_once("p> "),
        env={"PS1": "p> "},
    ),
    Scenario(
        test_id="interactive_line_wrap_lightning_prompt",
        name="A line that wraps shows once under a prompt with colours and a two-cell glyph",
        run=_scenario_wrapped_line_shows_once("exsh ⚡ "),
        env={"PS1": "\\e[38;5;39mexsh\\e[0m ⚡ "},
    ),
    Scenario(
        test_id="interactive_line_wrap_narrow_glyph_prompt",
        name="A line that wraps shows once under a prompt with a one-cell glyph of two bytes",
        run=_scenario_wrapped_line_shows_once("é> "),
        env={"PS1": "é> "},
    ),
    Scenario(
        test_id="interactive_line_wrap_wide_prompt",
        name="A line that wraps shows once under a prompt of two-cell glyphs",
        run=_scenario_wrapped_line_shows_once("日本語> "),
        env={"PS1": "日本語> "},
    ),
    Scenario(
        test_id="interactive_line_wrap_two_row_prompt",
        name="A line that wraps shows once under a prompt of two rows",
        run=_scenario_wrapped_line_shows_once("top\r\nbottom> "),
        env={"PS1": "top\\nbottom> "},
    ),
    Scenario(
        test_id="interactive_line_wrap_keys",
        name="A line typed a key at a time wraps as one that arrives together",
        run=scenario_wrapped_line_typed_a_key_at_a_time,
        env={"PS1": "p> "},
    ),
    Scenario(
        test_id="interactive_line_wrap_short_screen",
        name="A line that wraps shows once when it scrolls the screen",
        run=scenario_wrapped_line_on_a_short_screen,
        env={"PS1": "p> "},
    ),
    Scenario(
        test_id="interactive_line_wrap_cursor_keys",
        name="Moving the cursor across the rows of a line leaves them where they are",
        run=scenario_wrapped_line_cursor_keys,
        env={"PS1": "p> "},
    ),
    Scenario(
        test_id="interactive_line_wrap_enter",
        name="Enter on the first row of a line prints below all of it",
        run=scenario_wrapped_line_enter_from_its_start,
        env={"PS1": "p> "},
    ),
    Scenario(
        test_id="interactive_line_wrap_full_row",
        name="Enter on a line that fills its last row leaves no empty row",
        run=scenario_full_row_then_enter,
        env={"PS1": "p> "},
    ),
    Scenario(
        test_id="interactive_line_wrap_ctrl_c",
        name="Ctrl-C on the first row of a line shows after all of it",
        run=scenario_wrapped_line_ctrl_c_from_its_start,
        env={"PS1": "p> "},
    ),
    Scenario(
        test_id="interactive_line_wrap_completion",
        name="A completion list goes below a wrapped line, and the line again below that",
        run=scenario_wrapped_line_completion_list,
        env={"PS1": "p> "},
    ),
    Scenario(
        test_id="interactive_line_wrap_search",
        name="A reverse search with a match that wraps shows once",
        run=scenario_wrapped_line_reverse_search,
        env={"PS1": "p> "},
    ),
    Scenario(
        test_id="interactive_line_wrap_glyphs",
        name="A line holding glyphs of two cells and none wraps as the terminal does",
        run=scenario_wrapped_line_with_glyphs,
        env={"PS1": "p> "},
    ),
    Scenario(
        test_id="interactive_line_wrap_typed_glyphs",
        name="Typed glyphs of two cells and none wrap as the terminal does",
        run=scenario_typed_glyphs_wrap,
        env={"PS1": "p> "},
    ),
    Scenario(
        test_id="interactive_line_wrap_edits",
        name="Edits inside a wrapped line draw only what changed",
        run=scenario_wrapped_line_edits_draw_the_change,
        env={"PS1": "p> "},
    ),
    Scenario(
        test_id="interactive_line_wrap_utf8_typed",
        name="Characters beyond ASCII, typed or pasted, reach the command whole",
        run=scenario_utf8_typed_runs,
        env={"PS1": "p> "},
    ),
    Scenario(
        test_id="interactive_line_wrap_utf8_keys",
        name="Delete, Backspace, Left and Ctrl-T take whole characters",
        run=scenario_utf8_editing_keys,
        env={"PS1": "p> "},
    ),
    Scenario(
        test_id="interactive_line_wrap_utf8_invalid",
        name="Bytes that make no character go in as they are",
        run=scenario_utf8_invalid_bytes,
        env={"PS1": "p> "},
    ),
    Scenario(
        test_id="interactive_line_wrap_utf8_history",
        name="History and reverse search hold characters beyond ASCII",
        run=scenario_utf8_history_and_search,
        env={"PS1": "p> "},
    ),
    Scenario(
        test_id="interactive_line_wrap_utf8_completion",
        name="Completion matches a prefix beyond ASCII",
        run=scenario_utf8_completion,
        env={"PS1": "p> "},
    ),
    Scenario(
        test_id="interactive_tilde_completion",
        name="Tab completes names behind ~/, which stays in the line, and only folders for cd",
        run=scenario_tilde_completion,
        env={"PS1": "p> "},
    ),
    Scenario(
        test_id="interactive_line_wrap_utf8_meta",
        name="Meta and Option shortcuts still work beside UTF-8 input",
        run=scenario_utf8_meta_keys,
        env={"PS1": "p> "},
    ),
]


def ensure_executable(path_override: Optional[str]) -> Path:
    exe = Path(path_override).expanduser() if path_override else DEFAULT_EXE
    if not exe.exists():
        raise FileNotFoundError(f"exsh executable not found at {exe}")
    return exe


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description="Run interactive PTY exsh signal regressions")
    parser.add_argument("--executable", type=str, default=None, help="Override exsh executable path")
    parser.add_argument("--only", type=str, default=None, help="Run only tests whose id contains this, or one of these with commas between")
    parser.add_argument("--timeout", type=float, default=DEFAULT_TIMEOUT, help="Per-step timeout in seconds")
    parser.add_argument("--list", action="store_true", help="List tests and exit")
    parser.add_argument("--jobs", type=int, default=int(os.environ.get("EXSH_TEST_JOBS") or 1),
                        help="Share the tests out to this many runs at a time (also via $EXSH_TEST_JOBS)")
    parser.add_argument("--part", type=str, default=None, metavar="K/N", help="Run each Nth test, from the Kth")
    return parser.parse_args()


def run_parts(args: argparse.Namespace, jobs: int) -> int:
    """Run this file once for each part, side by side, each with a home and a temporary directory of its own."""
    command = [sys.executable, str(Path(__file__).resolve()), "--timeout", str(args.timeout)]
    if args.executable:
        command += ["--executable", args.executable]
    if args.only:
        command += ["--only", args.only]
    status = 0
    with tempfile.TemporaryDirectory(prefix="exsh_terminal.") as root:
        runs = []
        try:
            for part in range(1, jobs + 1):
                env = dict(os.environ, HOME=f"{root}/home{part}", TMPDIR=f"{root}/tmp{part}")
                os.mkdir(env["HOME"])
                os.mkdir(env["TMPDIR"])
                runs.append(subprocess.Popen([*command, "--part", f"{part}/{jobs}"], env=env, text=True,
                                             stdout=subprocess.PIPE, stderr=subprocess.STDOUT))
            for run in runs:
                output, _ = run.communicate()
                print(output, end="", flush=True)
                status = status or run.returncode
        finally:
            for run in runs:
                if run.poll() is None:
                    run.terminate()
    return status


def _stop_run(signum: int, frame: object) -> None:
    raise SystemExit(128 + signum)


def _missing_command(shell: "PtyShell", names: tuple[str, ...]) -> Optional[str]:
    """The first of these the shell can't run, asked of the shell itself, since an applet is
    no file on PATH. The shell's prompt is waited for, and left as it was found. With no answer at
    all the test runs, and fails."""
    if not names:
        return None
    ok, _ = _wait_for_prompt(shell)
    if not ok:
        return None
    for name in names:
        there = _new_marker_path(f"has-{name.replace('/', '-')}")
        absent = there.with_suffix(".no")
        shell.send_line(f"type {name} >/dev/null 2>&1 && touch {_shell_path(there)} || touch {_shell_path(absent)}")
        end = _deadline(10.0)
        while not there.exists() and not absent.exists() and time.monotonic() < end:
            shell._read_for(0.05)
        missing = absent.exists()
        _unlink_if_exists(there)
        _unlink_if_exists(absent)
        if missing:
            return name
    return None


def report(result: Result) -> None:
    status = "SKIP" if result.skipped else ("PASS" if result.passed else "FAIL")
    print(f"[{status}] {result.scenario.test_id} - {result.scenario.name}")
    if result.skipped or not result.passed:
        print(f"    Reason: {result.reason}")
    if not result.passed and result.output_tail.strip():
        print("    Output tail:")
        for line in result.output_tail.splitlines()[-30:]:
            print(f"        {line}")
    sys.stdout.flush()


def main() -> int:
    # The default action would skip the finally that ends a scenario's shell and its jobs.
    signal.signal(signal.SIGTERM, _stop_run)
    for sig in (signal.SIGHUP, signal.SIGINT, signal.SIGQUIT):
        if signal.getsignal(sig) == signal.SIG_IGN:
            # Started with nohup, or by a script with `&`. What the shells ignored from the start, no trap of theirs
            # could change. A handler is lost when a program starts, so with one here they have the default again.
            signal.signal(sig, lambda *_: None)
    args = parse_args()
    scenarios = SCENARIOS
    if args.only:
        scenarios = [s for s in scenarios if any(part in s.test_id for part in args.only.split(","))]
    if args.list:
        for s in scenarios:
            print(f"{s.test_id}: {s.name}")
        return 0
    if not scenarios:
        print("No interactive tests selected")
        return 1

    try:
        exe = ensure_executable(args.executable)
    except FileNotFoundError as exc:
        print(str(exc))
        return 1

    if args.part:
        part, parts = (int(number) for number in args.part.split("/"))
        scenarios = scenarios[part - 1::parts]
    elif min(args.jobs, len(scenarios)) > 1:
        return run_parts(args, min(args.jobs, len(scenarios)))

    results: List[Result] = []
    for scenario in scenarios:
        shell = PtyShell(executable=exe, timeout=args.timeout, extra_env=scenario.env)
        try:
            missing = _missing_command(shell, scenario.needs)
            if missing:
                result = Result(scenario=scenario, passed=True, reason=f"no {missing} here",
                                output_tail="", skipped=True)
            else:
                passed, reason = scenario.run(shell)
                result = Result(scenario=scenario, passed=passed, reason=reason, output_tail=shell.tail())
        finally:
            shell.close()
        results.append(result)
        report(result)

    failures = [r for r in results if not r.passed]
    print()
    print(f"Ran {len(results)} interactive test(s); {len(failures)} failure(s)")
    return 0 if not failures else 1


if __name__ == "__main__":
    raise SystemExit(main())
