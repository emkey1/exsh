#!/usr/bin/env python3
"""A loop's memory doesn't grow with the number of its turns.

The C library keeps every value that an environment variable has had, and the
shell's variables stand in the environment, so a script that counted to a
million held a hundred megabytes. Each loop here is run with some turns and with
five times as many: what the second needs more, by turn, may not be the size of
anything that is kept.

usage: loop_memory.py EXSH
"""
import os
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

FEW, MANY = 15000, 75000
BYTES_A_TURN = 12

LOOPS = [
    "for ((i=0;i<N;i++)); do :; done",
    "for ((i=0;i<N;i++)); do x=value$i; done",
    "i=0; while ((i<N)); do ((i++)); export x=value$i; done",
    "for ((i=0;i<N;i++)); do unset x; x=value$i; done",
    "for ((i=0;i<N;i++)); do a[i%9]=value$i; done",
    "declare -A a; for ((i=0;i<N;i++)); do a[k$((i%9))]=value$i; done",
    "f() { local x=value$1; }; for ((i=0;i<N;i++)); do f $i; done",
    "for ((i=0;i<N;i++)); do printf -v x %s value$i; done",
    "for ((i=0;i<N;i++)); do read -r x <<< value$i; done",
    "for ((i=0;i<N;i++)); do x=value$i :; done",
    "for ((i=0;i<N;i++)); do set -- $i b c; done",
    "for ((i=0;i<N;i++)); do eval \"x=value$i\"; done",
    "for ((i=0;i<N;i++)); do case value$i in v*1) :;; esac; [[ value$i == v*9 ]]; done",
    "for ((i=0;i<N;i++)); do echo value$i; done",
    "for ((i=0;i<N;i++)); do x=value$i; y=${x//a/b}; z=${y%%$i}; done",
    "for ((i=0;i<N;i++)); do { x=value$i; }  2>/dev/null; done",
]
# A value that grows: 4,000 and 20,000 times ten letters. All the values together are 2 GB, and
# the last 64 are kept.
GROWING = "x=; for ((i=0;i<N;i++)); do x+=abcdefghij; done; echo ${#x}"


def peak(exsh, script, turns):
    text = script.replace("N", str(turns))
    child = subprocess.Popen([exsh, "--no-cache", "-c", text], stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL)
    _, status, used = os.wait4(child.pid, 0)
    child.returncode = status
    if status:
        raise RuntimeError("status %d" % status)
    return used.ru_maxrss * (1 if sys.platform == "darwin" else 1024)


def main():
    exsh = os.path.abspath(sys.argv[1])

    def grows(case):
        script, few, many, allowed = case
        return script, (peak(exsh, script, many) - peak(exsh, script, few)) / (many - few), allowed

    cases = [(loop, FEW, MANY, BYTES_A_TURN) for loop in LOOPS] + [(GROWING, 4000, 20000, 2000)]
    failures = 0
    with ThreadPoolExecutor(4) as pool:
        for script, each, allowed in pool.map(grows, cases):
            if each > allowed:
                failures += 1
                print("[FAIL] %.0f bytes kept each turn: %s" % (each, script))
    print("Ran %d loop memory test(s); %d failure(s)" % (len(cases), failures))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
