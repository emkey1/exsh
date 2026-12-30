#!/usr/bin/env python3
"""Runs the small scripts of a table with a shell and compares what they print with what bash 5.2 prints, or, in a
table that begins with "# exsh's own output", with what exsh does.

    $ the script
    > its further lines
    | what it prints, errors included
    \\ no newline at the end
    [its exit status, if it is not 0]

Lines with a `#` in front and empty ones between two scripts are for the reader, but for "# not in the apps" right
above a script. Each script is the file s.sh in an empty folder of its own, which the table calls DIR.

usage: small_scripts.py SHELL TABLE... [--only TEXT] [--jobs N] [--app] [--write]

--only TEXT  just the scripts with TEXT in them
--app        SHELL is the apps' shell, whose root is the script's folder and which has only the apps' commands
--write      store what SHELL prints, which has to be the one that the table is of. A new script needs no more than
             its `$` line first.
"""
import argparse
import concurrent.futures
import os
import re
import shutil
import signal
import subprocess
import sys
import tempfile

TIMEOUT = float(os.environ.get("EXSH_TEST_TIMEOUT") or 20)
KEPT = re.compile(r"PATH$|TERM$|CC$|SDKROOT$|DYLD_|LD_LIBRARY_PATH$|ASAN_|PSCAL|EXSH|RUN_VPROC_TESTS$|IOS_")


class Script:
    def __init__(self, line):
        self.text = ""
        self.want = ""
        self.above = []  # the comments in front of it
        self.line = line

    def as_text(self):
        first, *more = self.text[:-1].split("\n")
        out = "".join(self.above) + "$ %s\n" % first + "".join("> %s\n" % line for line in more)
        return out + self.want


def written(output, status):
    """The output in the table's form."""
    out = ""
    if output:
        lines = output.split("\n")
        last = lines.pop()
        out = "".join("| %s\n" % line if line else "|\n" for line in lines)
        if last:
            out += "| %s\n\\ no newline at the end\n" % last
    return out + ("[%s]\n" % status if status else "")


def read_table(path):
    scripts, above = [], []
    with open(path, encoding="utf-8", newline="\n") as f:
        for number, line in enumerate(f, 1):
            if line[:2] == "$ ":
                scripts.append(Script(number))
                scripts[-1].above, above = above, []
                scripts[-1].text = line[2:]
            elif line[:1] in "#\n":
                above.append(line)
            elif not scripts or above:
                raise SystemExit("%s:%d: nothing belongs here: %s" % (path, number, line))
            elif line[:2] == "> " or line == ">\n":
                scripts[-1].text += line[2:] if line != ">\n" else "\n"
            elif line[:1] in "|\\[":
                scripts[-1].want += line
            else:
                raise SystemExit("%s:%d: a line of a script begins with $ or >, output with |: %s" % (path, number, line))
    return scripts, above


def table_shell(path):
    with open(path, encoding="utf-8") as f:
        return "exsh" if f.readline().startswith("# exsh's own output") else "bash 5.2"


def kind_of(shell):
    version = subprocess.run([shell, "-c", "echo $BASH_VERSION"], capture_output=True, text=True).stdout
    return "exsh" if "exsh" in version else "bash " + version[:3]


def run(shell, script):
    folder = os.path.realpath(tempfile.mkdtemp(prefix="small-script-"))
    try:
        with open(os.path.join(folder, "s.sh"), "w", encoding="utf-8", newline="\n") as f:
            f.write(script.text)
        env = {name: value for name, value in os.environ.items() if KEPT.match(name)}
        env.update(HOME=folder, TMPDIR=folder, LANG="en_US.UTF-8" if sys.platform == "darwin" else "C.UTF-8")
        process = subprocess.Popen([shell, "s.sh"], cwd=folder, env=env, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                   stderr=subprocess.STDOUT, start_new_session=True)
        try:
            output = process.communicate(timeout=TIMEOUT)[0]
        except subprocess.TimeoutExpired:
            os.killpg(process.pid, signal.SIGKILL)
            process.communicate()
            return "[nothing within %g s]\n" % TIMEOUT
        output = output.decode("utf-8", "backslashreplace").replace("\0", "").replace(folder, "DIR")
        # A message that names no file has the shell's own name in front, which bash leaves out.
        return written(re.sub(r"^exsh: ", "", output, flags=re.M), process.returncode)
    finally:
        shutil.rmtree(folder, ignore_errors=True)


def main():
    parser = argparse.ArgumentParser(usage=__doc__)
    parser.add_argument("shell")
    parser.add_argument("tables", nargs="+")
    parser.add_argument("--only")
    parser.add_argument("--jobs", type=int, default=int(os.environ.get("EXSH_TEST_JOBS") or min(8, os.cpu_count() or 2)))
    parser.add_argument("--app", action="store_true")
    parser.add_argument("--write", action="store_true")
    args = parser.parse_args()
    for sig in (signal.SIGHUP, signal.SIGINT, signal.SIGQUIT):
        if signal.getsignal(sig) == signal.SIG_IGN:
            signal.signal(sig, lambda *_: None)  # A script could not set a trap for what is ignored from the start.
    args.shell = os.path.abspath(shutil.which(args.shell) or args.shell)
    if args.app:
        os.environ["RUN_VPROC_TESTS"] = "1"
    for path in args.tables if args.write else ():
        if kind_of(args.shell) != table_shell(path):
            raise SystemExit("%s holds the output of %s, which %s is not" % (path, table_shell(path), args.shell))
    count = failed = 0
    with concurrent.futures.ThreadPoolExecutor(max(1, args.jobs)) as pool:
        for path in args.tables:
            scripts, rest = read_table(path)
            chosen = [script for script in scripts if (not args.only or args.only in script.text) and
                      not (args.app and script.above and script.above[-1].startswith("# not in the apps"))]
            for script, got in zip(chosen, pool.map(lambda script: run(args.shell, script), chosen)):
                count += 1
                if args.write:
                    script.want = got
                elif got != script.want:
                    failed += 1
                    print("[FAIL] %s:%d\n$ %s    %s:\n%s    this shell:\n%s" % (
                        os.path.basename(path), script.line, script.text,
                        "before" if table_shell(path) == "exsh" else "bash", script.want, got))
            if args.write:
                with open(path, "w", encoding="utf-8", newline="\n") as f:
                    f.write("".join(script.as_text() for script in scripts) + "".join(rest))
    print("%d small scripts, %d failed" % (count, failed))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
