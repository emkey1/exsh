#!/usr/bin/env bash
set -euo pipefail

# Thin wrapper that runs the manifest-driven exsh regression harness against the
# standalone build. EXSH_BIN defaults to ./build/exsh (the standalone CMake
# output); callers and CTest override it, e.g. the umbrella points it at
# build/bin/exsh over this same corpus. Extra args are forwarded to the harness.
#
# Behind the harness come the small scripts of tests/small_scripts.txt with what bash prints for each, and those of
# tests/known_differences.txt, where exsh prints something else, unless a test is chosen by name.
#
# A whole run, one without arguments, also looks at the memory of long loops, and covers what only shows on a
# terminal: the line editor, Ctrl-C and Ctrl-Z, jobs, and the history as bash keeps it (tests/terminal_sessions.txt). A test that needs a program this build has not is skipped.
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
export EXSH_BIN="${EXSH_BIN:-$SCRIPT_DIR/../build/exsh}"
status=0
python3 "$SCRIPT_DIR/exsh_test_harness.py" "$@" || status=$?
case " $* " in
    *" --only"*|*" --list "*) ;;
    *) python3 "$SCRIPT_DIR/tools/small_scripts.py" "$EXSH_BIN" "$SCRIPT_DIR/tests/small_scripts.txt" \
           "$SCRIPT_DIR/tests/known_differences.txt" || status=$? ;;
esac
if [ "$#" -eq 0 ]; then
    # With a sanitizer what is freed is kept for a while.
    [ -n "${ASAN_OPTIONS+set}" ] || python3 "$SCRIPT_DIR/tools/loop_memory.py" "$EXSH_BIN" || status=$?
    python3 "$SCRIPT_DIR/exsh_interactive_test_harness.py" --executable "$EXSH_BIN" || status=$?
    python3 "$SCRIPT_DIR/tools/terminal_sessions.py" "$EXSH_BIN" "$SCRIPT_DIR/tests/terminal_sessions.txt" || status=$?
fi
exit "$status"
