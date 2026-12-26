# exsh changelog

Versions are `MAJOR.MINOR.PATCH` (see [README.md](README.md#versions)): MAJOR for a change that
breaks a script that worked before, MINOR for new features or changed behaviour, PATCH for fixes
only. One entry per release that changes exsh.

## 2.2.0 (PSCAL V.1R37)

- `while ! cmd` and `until ! cmd` do what they say when the command is `[`, `test`, `(( ))`,
  `true`, `false` or `:`. The `!` was ignored, so the loop ran for ever or not at all. A
  function or an alias with one of those names is called in a loop's condition too.
- A command, a `for` list, a `case` and a redirection take a list of any length. What came
  after the 254th word was lost, or run as a command of its own. A script with more than 65,536
  different words is refused with a message that says so.
- `$(<file)` is what the file holds, and `<(<file)` reads it. Both were empty.
- `set -e` and `ERR` traps work in a script translated to C (`--native`, `--build`), and a failure
  in the body of a `for (( ))` ends a `set -e` script.
- `$PIPESTATUS` holds the command's own status after `!`, and is set after `(( ))` and `[[ ]]`.
- `set -x` shows `(( ))` as bash does, and a loop's condition. A `DEBUG` trap runs before a loop's
  condition, one set in a function runs there, and `$LINENO` in it is the command's line.
- `hash` accepts a builtin and a function, and fails for a name that is nothing.
- A redirection that fails, and a program that can't be started, are reported with the script's
  name and line.
- iOS and Mac apps: `command -v`, `type`, `which` and `hash` find every tool. They missed 44,
  `mkdir`, `tar` and `awk` among them. `explore FILE` opens the Code Explorer (since V.1R36).

## 2.1.0 (PSCAL V.1R35)

- `exsh --bundle SCRIPT [-o OUT]` writes a script, with the scripts it sources, as one
  executable file.
- `exsh --native` and `--build` translate a script to C, as the other PSCAL frontends do.
- `builtin SystemInfo` prints the machine's CPUs, memory, NUMA nodes and GPUs as `key=value` lines, and
  `builtin SystemInfo cpu.performance` one value, so a script can size its work.
- The prompt redraws only what changed. A key typed at the end of the line draws that one glyph,
  and an edit inside a long or wrapped line rewrites from the change onwards instead of the
  prompt and the whole line, which made typing lag in the iOS app.
- A typed line is not ended by an interrupt noted while the shell sat at its prompt.
- `exsh --deny proc` means "builtins only": the shell's own commands, functions, control flow
  and `$(...)` run, and starting a program ends with status 126 and `NAME: running a program is
  denied by --deny proc in this run`. It refused every command, `echo` and `if` included.
- `builtin NAME` honours `--deny`: `exsh --deny net -c 'builtin DnsLookup host'` ran the lookup.
- iOS: a `#!` line naming `aether` runs the file with aether.
- A shell function waits for threads the script started: `WaitForThread` inside a function
  called every such id invalid, so `examples/exsh/sierpinski_threads` drew and then failed.
  The two Sierpinski examples work, and any key ends them (Enter did nothing); the sequential
  one defaults to level 7 (13 took minutes).

The details are in `RELEASE_NOTES_V.1R35.md` in the [pscal](https://github.com/emkey1/pscal)
repository.

## 2.0.0 (PSCAL V.1R34)

The first numbered release. `VERSION` held `2026-09-19-1`, a date never bumped.

- bash scripts are meant to just work: this round closes most of the bash differences found in
  testing, among them word splitting by IFS, job control in scripts (process groups, Ctrl-C and
  Ctrl-Z, `jobs`, `wait`, job specs), subshells and compound pipeline stages, process
  substitution, redirections, traps and signals ignored on entry, `history`'s options, and a
  stray `)` as a syntax error.
- On iOS the shell behaves as on Linux: processes, signals, `/dev/fd`, `/proc` and terminals
  follow POSIX in the app.
- `exsh --version`, `$EXSH_VERSION` and `EXSH_VERSINFO`.

The details are in the PSCAL release notes, `RELEASE_NOTES_V.1R33.md` and
`RELEASE_NOTES_V.1R34.md` in the [pscal](https://github.com/emkey1/pscal) repository, under
"Fixed in exsh", "Differs from bash" and "Fixed in the iOS app".
