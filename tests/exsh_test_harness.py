#!/usr/bin/env python3
"""Manifest-driven regression harness for the PSCAL exsh front end."""

from __future__ import annotations

import argparse
from concurrent.futures import ThreadPoolExecutor
import json
import os
import shlex
import shutil
import signal
from pathlib import Path
import queue
import subprocess
import sys
import tempfile
from dataclasses import dataclass
from typing import Dict, List, Optional

# The harness ships inside the standalone exsh repo at tests/. Everything it
# needs is resolved relative to this file so the suite is relocatable:
#   <repo>/tests/exsh_test_harness.py   (this file)        -> HARNESS_ROOT
#   <repo>/tests/tests/manifest.json    (manifest + .exsh)
#   <repo>/tests/fixtures/...           (fixtures)
#   <repo>/examples/...                 (example programs)
#   <repo>/build/exsh                   (default binary)
HARNESS_ROOT = Path(__file__).resolve().parent
REPO_ROOT = HARNESS_ROOT.parent
DEFAULT_MANIFEST = HARNESS_ROOT / "tests" / "manifest.json"
# Seconds a test may take. A run of translated scripts needs more: the first run of one compiles it.
DEFAULT_TIMEOUT = float(os.environ.get("EXSH_TEST_TIMEOUT") or 20.0)
# A test may print any bytes. Bad ones show up escaped and fail that test's comparison.
OUTPUT_ERRORS = "backslashreplace"


def resolve_script_path(raw_script: str) -> Path:
    """Map a manifest 'script' entry onto the standalone repo layout.

    Manifests are vendored from the umbrella, where scripts are addressed
    repo-relative as ``Tests/exsh/...`` and ``Examples/exsh/...``. In the
    standalone repo those subtrees live at ``tests/...`` and ``examples/...``,
    so translate the legacy prefixes and resolve against this harness's own
    location. Already-relocated or absolute paths are honoured as-is.
    """
    script = raw_script.replace("\\", "/")
    p = Path(script)
    if p.is_absolute():
        return p.resolve()
    if script.startswith("Tests/exsh/"):
        return (HARNESS_ROOT / script[len("Tests/exsh/"):]).resolve()
    if script.startswith("Examples/"):
        return (REPO_ROOT / "examples" / script[len("Examples/"):]).resolve()
    # Fallback: treat as relative to the repo root.
    return (REPO_ROOT / script).resolve()
IGNORED_PARITY_STDERR_PREFIXES = (
    "Compilation successful.",
    "Loaded cached bytecode",
    "Loaded cached bytecode",
)


@dataclass
class TestCase:
    test_id: str
    name: str
    category: str
    description: str
    script: Path
    expect: str
    args: List[str]
    env: Dict[str, str]
    stdin: Optional[str]
    expected_stdout: Optional[str]
    expected_stderr_substring: Optional[str]
    prime_cache: bool
    bash_args: List[str]
    bash_cmd: Optional[str]
    exsh_args: List[str]  # options for exsh alone, before the script (--native)


@dataclass
class TestResult:
    case: TestCase
    passed: bool
    reason: Optional[str] = None
    stdout: str = ""
    stderr: str = ""
    returncode: Optional[int] = None
    bash_stdout: Optional[str] = None
    bash_stderr: Optional[str] = None
    bash_returncode: Optional[int] = None


def load_manifest(path: Path) -> List[TestCase]:
    data = json.loads(path.read_text(encoding="utf-8"))
    tests = []
    for raw in data.get("tests", []):
        script_path = resolve_script_path(raw["script"])
        tests.append(
            TestCase(
                test_id=raw["id"],
                name=raw.get("name", raw["id"]),
                category=raw.get("category", "misc"),
                description=raw.get("description", ""),
                script=script_path,
                expect=raw.get("expect", "runtime_ok"),
                args=list(raw.get("args", [])),
                env=dict(raw.get("env", {})),
                stdin=raw.get("stdin"),
                expected_stdout=raw.get("expected_stdout"),
                expected_stderr_substring=raw.get("expected_stderr_substring"),
                prime_cache=bool(raw.get("prime_cache", False)),
                bash_args=list(raw.get("bash_args", [])),
                bash_cmd=raw.get("bash_cmd"),
                exsh_args=list(raw.get("exsh_args", [])),
            )
        )
    return tests


def ensure_executable(path_override: Optional[str]) -> Path:
    # Precedence: explicit --bin/--executable, then $EXSH_BIN, then the
    # standalone build output (<repo>/build/exsh).
    if path_override:
        exe = Path(path_override).expanduser()
    elif os.environ.get("EXSH_BIN"):
        exe = Path(os.environ["EXSH_BIN"]).expanduser()
    else:
        exe = REPO_ROOT / "build" / "exsh"
    if not exe.exists():
        raise FileNotFoundError(
            f"exsh executable not found at {exe}; build the project first, "
            f"set EXSH_BIN, or pass --bin"
        )
    return exe


def ensure_bash(command_override: Optional[str]) -> Path:
    # Taken out, so that both shells start without it: bash sets its own, and a bash that started
    # the tests has set another.
    env_bash = os.environ.pop("BASH", None)
    if command_override:
        candidate = Path(shlex.split(command_override)[0])
        if candidate.exists():
            return candidate
        raise FileNotFoundError(f"bash override not found: {candidate}")
    candidates: List[Path] = []
    if env_bash:
        candidates.append(Path(env_bash))
    candidates.extend(
        [
            Path("/opt/homebrew/bin/bash"),
            Path("/usr/local/bin/bash"),
            Path("/bin/bash"),
        ]
    )
    for candidate in candidates:
        if candidate.exists():
            return candidate
    raise FileNotFoundError("Unable to locate a bash executable")


def _run_alone(cmd: List[str], env: Dict[str, str], stdin: Optional[str]) -> subprocess.CompletedProcess[str]:
    """Run one test command in a session of its own, as subprocess.run would.

    A new session has no controlling terminal, so a test runs the same from a
    terminal (tmux, an ssh login) as from cron or CI: a program that opens
    /dev/tty, as ssh-keygen does for a passphrase, gets no terminal instead of
    stopping on SIGTTOU/SIGTTIN. On a timeout the whole process group is
    killed, so a stopped or runaway grandchild that holds the output pipes
    cannot hang the suite.
    """
    proc = subprocess.Popen(
        cmd,
        cwd=str(REPO_ROOT),
        text=True,
        errors=OUTPUT_ERRORS,
        stdin=subprocess.PIPE if stdin is not None else subprocess.DEVNULL,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        env=env,
        start_new_session=True,
    )
    try:
        out, err = proc.communicate(input=stdin, timeout=DEFAULT_TIMEOUT)
    except subprocess.TimeoutExpired:
        try:
            os.killpg(proc.pid, signal.SIGKILL)
        except (ProcessLookupError, PermissionError):
            proc.kill()
        try:
            proc.communicate(timeout=5)
        except subprocess.TimeoutExpired:
            # Something left the group and still holds a pipe: stop reading.
            for stream in (proc.stdout, proc.stderr):
                if stream is not None:
                    stream.close()
            proc.wait()
        raise subprocess.TimeoutExpired(cmd, DEFAULT_TIMEOUT)
    return subprocess.CompletedProcess(cmd, proc.returncode, out, err)


def run_exsh(executable: Path, case: TestCase, base_env: Dict[str, str]) -> subprocess.CompletedProcess[str]:
    cmd = [str(executable), *case.exsh_args]
    # Keep path presentation aligned with bash parity references.
    script_arg = str(case.script)
    cmd.append(script_arg)
    env = dict(base_env)
    env.update(case.env)
    # Ensure exsh tests find sibling tool binaries built from this workspace.
    # In the standalone build they sit beside the exsh binary (<repo>/build);
    # in the umbrella they share build/bin with exsh. Putting the executable's
    # own directory on PATH covers both layouts.
    tool_bin = str(executable.resolve().parent)
    current_path = env.get("PATH", "")
    if current_path:
        env["PATH"] = f"{tool_bin}:{current_path}"
    else:
        env["PATH"] = tool_bin
    return _run_alone(cmd, env, case.stdin)


def run_bash(
    bash_executable: Path,
    case: TestCase,
    override_cmd: Optional[str],
    extra_args: List[str],
    stdin: Optional[str],
    base_env: Dict[str, str],
) -> subprocess.CompletedProcess[str]:
    if override_cmd:
        cmd = shlex.split(override_cmd)
        cmd = [part.format(script=str(case.script)) for part in cmd]
    else:
        cmd = [str(bash_executable), "--noprofile", "--norc", *extra_args, str(case.script)]
    env = dict(base_env)
    env.update(case.env)
    return _run_alone(cmd, env, stdin)


def _normalise_parity_stderr(text: str) -> str:
    lines = []
    for line in text.splitlines(keepends=True):
        if line.startswith(IGNORED_PARITY_STDERR_PREFIXES):
            continue
        lines.append(line)
    return "".join(lines)


def evaluate(
    case: TestCase,
    exsh_proc: subprocess.CompletedProcess[str],
    bash_proc: Optional[subprocess.CompletedProcess[str]] = None,
) -> TestResult:
    stdout_text = exsh_proc.stdout
    stderr_text = exsh_proc.stderr
    reason: Optional[str] = None
    passed = True

    # Allow tests to self-skip (return 77) without failing the suite. A build from this repository
    # alone doesn't have what --native compiles with, and says so.
    cannot_translate = "--native" in case.exsh_args and "has no compile flags for translated programs" in stderr_text
    if exsh_proc.returncode == 77 or cannot_translate:
        return TestResult(
            case=case,
            passed=True,
            reason="skipped",
            stdout=stdout_text,
            stderr=stderr_text,
            returncode=exsh_proc.returncode,
            bash_stdout=bash_proc.stdout if bash_proc else None,
            bash_stderr=bash_proc.stderr if bash_proc else None,
            bash_returncode=bash_proc.returncode if bash_proc else None,
        )

    if case.expect == "runtime_ok":
        if exsh_proc.returncode != 0:
            passed = False
            reason = f"unexpected return code {exsh_proc.returncode}"
    elif case.expect in {"runtime_error", "parse_error"}:
        if exsh_proc.returncode == 0:
            passed = False
            reason = "expected non-zero return code"
    elif case.expect == "match_bash":
        if bash_proc is None:
            passed = False
            reason = "bash result missing"
        else:
            exsh_stderr_norm = _normalise_parity_stderr(exsh_proc.stderr)
            bash_stderr_norm = _normalise_parity_stderr(bash_proc.stderr)
            if exsh_proc.returncode != bash_proc.returncode:
                passed = False
                reason = (
                    f"exit mismatch (exsh={exsh_proc.returncode}, bash={bash_proc.returncode})"
                )
            elif exsh_proc.stdout != bash_proc.stdout:
                passed = False
                reason = "stdout differs from bash"
            elif exsh_stderr_norm != bash_stderr_norm:
                passed = False
                reason = "stderr differs from bash"
        # fall through to optional explicit expectations
    else:
        passed = False
        reason = f"unknown expectation '{case.expect}'"

    if passed and case.expected_stdout is not None:
        if stdout_text.strip() != case.expected_stdout.strip():
            passed = False
            reason = "stdout mismatch"
    if passed and case.expected_stderr_substring:
        if case.expected_stderr_substring not in stderr_text:
            passed = False
            reason = "missing stderr substring"

    bash_stdout = bash_proc.stdout if bash_proc else None
    bash_stderr = bash_proc.stderr if bash_proc else None
    bash_returncode = bash_proc.returncode if bash_proc else None

    return TestResult(
        case=case,
        passed=passed,
        reason=reason,
        stdout=stdout_text,
        stderr=stderr_text,
        returncode=exsh_proc.returncode,
        bash_stdout=bash_stdout,
        bash_stderr=bash_stderr,
        bash_returncode=bash_returncode,
    )


def run_case(executable: Path, bash_executable: Path, case: TestCase, env: Dict[str, str]) -> TestResult:
    if not case.script.exists():
        return TestResult(case=case, passed=False, reason=f"script not found: {case.script}")

    if "--native" in case.exsh_args and not shutil.which(os.environ.get("CC") or "cc"):
        return TestResult(case=case, passed=True, reason="skipped")  # it needs a C compiler

    if case.prime_cache:
        try:
            run_exsh(executable, case, env)
        except subprocess.SubprocessError:
            pass  # ignore priming errors; actual run will report details

    # One hung test is that test's failure: results print only after every test has run.
    try:
        proc = run_exsh(executable, case, env)
    except subprocess.TimeoutExpired as exc:
        return TestResult(case=case, passed=False, reason=f"exsh timed out after {exc.timeout:g}s")
    if case.expect != "match_bash":
        return evaluate(case, proc)
    # bash is the reference, not what is tested. Once in a long while it hangs in a signal test, loses the
    # signal, or crashes on a loaded Mac, so it gets up to three runs. exsh gets one, and has to match one of them.
    for attempt in (1, 2, 3):
        try:
            result = evaluate(case, proc, run_bash(bash_executable, case, case.bash_cmd, case.bash_args, case.stdin, env))
        except subprocess.TimeoutExpired as exc:
            result = TestResult(case=case, passed=False, reason=f"bash timed out after {exc.timeout:g}s")
        if result.passed:
            break
        if attempt < 3:
            print(f"note: {case.test_id}: {result.reason}, running bash again", flush=True)
    return result


def run_side_by_side(executable: Path, bash_executable: Path, tests: List[TestCase], jobs: int) -> List[TestResult]:
    """Run the tests, `jobs` at a time, each worker with a home and a temporary directory of its own.

    Tests write to fixed names in both, which one test after the other can reuse. They start in the
    manifest's order, and the results come back in it.
    """
    with tempfile.TemporaryDirectory(prefix="exsh_tests.") as root:
        places: "queue.Queue[Dict[str, str]]" = queue.Queue()
        for n in range(jobs):
            env = dict(os.environ, HOME=f"{root}/home{n}", TMPDIR=f"{root}/tmp{n}")
            os.mkdir(env["HOME"])
            os.mkdir(env["TMPDIR"])
            places.put(env)

        def one(case: TestCase) -> TestResult:
            env = places.get()
            try:
                return run_case(executable, bash_executable, case, env)
            finally:
                places.put(env)

        with ThreadPoolExecutor(jobs) as pool:
            return list(pool.map(one, tests))


def parse_args(argv: List[str]) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description="Run exsh front-end regression tests")
    parser.add_argument("--manifest", type=Path, default=DEFAULT_MANIFEST, help="Path to test manifest")
    parser.add_argument("--only", type=str, default=None, help="Run only tests whose id contains this substring")
    parser.add_argument("--list", action="store_true", help="List available tests and exit")
    parser.add_argument("--jobs", type=int, default=int(os.environ.get("EXSH_TEST_JOBS") or 1),
                        help="Run this many tests at a time, each with a home of its own (also via $EXSH_TEST_JOBS)")
    parser.add_argument("--bin", "--executable", dest="executable", type=str, default=None,
                        help="Override path to the exsh executable (also via $EXSH_BIN)")
    parser.add_argument("--bash-cmd", type=str, default=None, help="Override bash command used for match_bash expectations")
    return parser.parse_args(argv)


def main(argv: List[str]) -> int:
    for sig in (signal.SIGHUP, signal.SIGINT, signal.SIGQUIT):
        if signal.getsignal(sig) == signal.SIG_IGN:
            # Started with nohup, or by a script with `&`. What the shells ignored from the start, no trap of theirs
            # could change. A handler is lost when a program starts, so with one here they have the default again.
            signal.signal(sig, lambda *_: None)
    args = parse_args(argv)
    tests = load_manifest(args.manifest)
    if args.only:
        tests = [t for t in tests if args.only in t.test_id]
    if args.list:
        for case in tests:
            print(f"{case.test_id}: {case.name} ({case.category})")
            if case.description:
                print(f"  {case.description}")
        return 0

    if not tests:
        print("No tests selected", file=sys.stderr)
        return 1

    try:
        executable = ensure_executable(args.executable)
    except FileNotFoundError as exc:
        print(str(exc), file=sys.stderr)
        return 1

    try:
        bash_executable = ensure_bash(args.bash_cmd)
    except FileNotFoundError as exc:
        print(str(exc), file=sys.stderr)
        return 1

    if args.jobs > 1:
        results = run_side_by_side(executable, bash_executable, tests, args.jobs)
    else:
        results = [run_case(executable, bash_executable, case, dict(os.environ)) for case in tests]

    failures = [r for r in results if not r.passed]
    for result in results:
        status = "PASS" if result.passed else "FAIL"
        print(f"[{status}] {result.case.test_id} – {result.case.name}")
        if not result.passed and result.reason:
            print(f"    Reason: {result.reason}")
            if result.stdout:
                print("    stdout:\n" + "\n".join(f"        {line}" for line in result.stdout.strip().splitlines()))
            if result.stderr:
                print("    stderr:\n" + "\n".join(f"        {line}" for line in result.stderr.strip().splitlines()))
            if result.case.expect == "match_bash" and result.bash_stdout is not None:
                if result.bash_stdout:
                    print("    bash stdout:\n" + "\n".join(f"        {line}" for line in result.bash_stdout.strip().splitlines()))
                if result.bash_stderr:
                    print("    bash stderr:\n" + "\n".join(f"        {line}" for line in result.bash_stderr.strip().splitlines()))

    print()
    print(f"Ran {len(results)} exsh test(s); {len(failures)} failure(s)")
    return 0 if not failures else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
