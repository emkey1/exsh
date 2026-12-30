#!/usr/bin/env python3
"""Types the sessions of a table at a shell's prompt in a terminal, a line at a time, each when the prompt is back, and
compares what the terminal shows with what it shows for bash 5.2. The table has the form of the small scripts:

    $ the first line typed
    > its further ones; ^D is the key Ctrl-D, and `!SETUP cmd` runs in the session's folder before it starts
    | what the terminal shows, then the history file under [file]

The prompt is `P> `. The word `exit` that bash says as it ends isn't kept, nor are the times in the history file: bash
writes them as it ends, exsh with each line.

usage: terminal_sessions.py SHELL TABLE... [--only TEXT] [--jobs N] [--write]

--write  store what SHELL shows. A new session needs no more than its `$` and `>` lines first.
"""
import argparse
import concurrent.futures
import os
import pty
import re
import select
import shutil
import signal
import subprocess
import sys
import tempfile
import time

from small_scripts import kind_of, read_table, table_shell, written

PATIENCE = float(os.environ.get("EXSH_TERMINAL_PATIENCE") or 1)
PROMPT = re.compile(rb"P\d*> ")
ESCAPES = re.compile(r"\x1b\[\?2004[hl]\r?|\x1b\[\??[0-9;]*[A-Za-z]|\r")


class Terminal:
    def __init__(self, shell, folder, env):
        self.out = b""
        arguments = [shell, "--norc", "-i"]
        if "exsh" not in os.path.basename(shell):
            arguments.insert(1, "--noprofile")
        self.pid, self.fd = pty.fork()
        if self.pid == 0:
            os.chdir(folder)
            os.execve(shell, arguments, env)

    def read_until(self, prompts, limit):
        """False once the shell has gone. Looks for the prompt only when nothing more comes."""
        end = time.monotonic() + limit * PATIENCE
        while time.monotonic() < end:
            if select.select([self.fd], [], [], 0.05 * PATIENCE)[0]:
                try:
                    got = os.read(self.fd, 65536)
                except OSError:
                    return False
                if not got:
                    return False
                self.out += got
            elif len(PROMPT.findall(self.out)) >= prompts:
                return True
        return True

    def type_line(self, line):
        prompts = len(PROMPT.findall(self.out)) + 1
        os.write(self.fd, b"\x04" if line == "^D" else line.encode() + b"\n")
        return self.read_until(prompts, 6)

    def end(self):
        try:
            os.kill(self.pid, signal.SIGKILL)
        except ProcessLookupError:
            pass
        os.waitpid(self.pid, 0)
        os.close(self.fd)


def run(shell, session):
    folder = os.path.realpath(tempfile.mkdtemp(prefix="terminal-session-"))
    history = os.path.join(folder, "h")
    env = {"HOME": folder, "PATH": os.environ["PATH"], "TERM": "dumb", "PS1": "P> ", "TZ": "UTC", "HISTFILE": history,
           "H": history, "LC_ALL": "en_US.UTF-8" if sys.platform == "darwin" else "C.UTF-8"}
    env.update({name: value for name, value in os.environ.items() if name.startswith(("ASAN_", "UBSAN_", "DYLD_"))})
    try:
        lines = session.text[:-1].split("\n")
        for line in lines:
            if line.startswith("!SETUP "):
                subprocess.run(["/bin/sh", "-c", line[7:]], env=env, cwd=folder, check=True)
        terminal = Terminal(shell, folder, env)
        try:
            alive = terminal.read_until(1, 10)
            for line in lines:
                if alive and not line.startswith("!SETUP "):
                    alive = terminal.type_line(line)
            if alive:
                os.write(terminal.fd, b"exit\n")
                terminal.read_until(1 << 30, 5)
        finally:
            terminal.end()
        shown = ESCAPES.sub("", terminal.out.decode("utf-8", "backslashreplace")).replace(folder, "DIR")
        shown = re.sub(r"[ \t]+$", "", shown, flags=re.M)
        shown = re.sub(r"^(P\d*> )?(exsh|bash): ", r"\1", shown, flags=re.M)
        shown = re.sub(r"^(\[\d+\]) \d+$", r"\1 PID", shown, flags=re.M)
        try:
            with open(history, encoding="utf-8") as f:
                kept = re.sub(r"^#1[789]\d{8}\n", "", f.read(), flags=re.M)
        except FileNotFoundError:
            kept = "none\n"
        lines = [line for line in re.sub(r"[ \t]*\bexit\s*\Z", "", shown).split("\n") if line and line != "exit"]
        while lines and re.fullmatch(r"P\d*>( exit)?\s*", lines[-1]):
            lines.pop()
        shown = "".join(line + "\n" for line in lines)
        return written(shown + "[file]\n" + kept, 0)
    finally:
        shutil.rmtree(folder, ignore_errors=True)


def main():
    parser = argparse.ArgumentParser(usage=__doc__)
    parser.add_argument("shell")
    parser.add_argument("tables", nargs="+")
    parser.add_argument("--only")
    parser.add_argument("--jobs", type=int, default=int(os.environ.get("EXSH_TEST_JOBS") or min(8, os.cpu_count() or 2)))
    parser.add_argument("--write", action="store_true")
    args = parser.parse_args()
    args.shell = os.path.abspath(shutil.which(args.shell) or args.shell)
    count = failed = 0
    with concurrent.futures.ThreadPoolExecutor(max(1, args.jobs)) as pool:
        for path in args.tables:
            if args.write and kind_of(args.shell) != table_shell(path):
                raise SystemExit("%s holds the output of %s, which %s is not" % (path, table_shell(path), args.shell))
            sessions, rest = read_table(path)
            chosen = [session for session in sessions if not args.only or args.only in session.text]
            for session, got in zip(chosen, pool.map(lambda session: run(args.shell, session), chosen)):
                count += 1
                if args.write:
                    session.want = got
                elif got != session.want:
                    failed += 1
                    print("[FAIL] %s:%d\n$ %s    %s:\n%s    this shell:\n%s" % (
                        os.path.basename(path), session.line, session.text, table_shell(path), session.want, got))
            if args.write:
                with open(path, "w", encoding="utf-8", newline="\n") as f:
                    f.write("".join(session.as_text() for session in sessions) + "".join(rest))
    print("%d terminal sessions, %d failed" % (count, failed))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
