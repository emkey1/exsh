# exsh Front End

exsh is PSCAL's shell: interactive, with line editing, history, completion and
job control, and for scripts. It compiles shell source to PSCAL bytecode and
runs it on the shared virtual machine. Bash scripts are meant to run unchanged
(`BASH_VERSION` reports the bash release exsh matches), and the `builtin`
command reaches the whole PSCAL builtin catalog on top of that.

Paths below that start with `Examples/` or `Tests/` are in the
[PSCAL umbrella](https://github.com/emkey1/pscal) checkout; in a clone of this
repository alone the scripts are under `examples/exsh/` and the regression
suite is `tests/run.sh`.

## Command line usage

Build the project with CMake and invoke the new `exsh` executable:

```sh
cmake -S . -B build
cmake --build build
build/bin/exsh script.sh [arguments]
```

Options come before the script, and those of one letter can be combined, as in `-euc`:

- `-a -e -f -m -u -v -x -B -C -E -T` and `-o <name>` are the options of `set`, and `+` in place
  of `-` turns one off. `-O <name>` and `+O <name>` do the same for `shopt`.
- `-s [args...]` reads the commands from standard input. The words after it are parameters.
- `-n` checks the syntax and runs nothing. A mistake is reported, with status 2.
- `-i` makes the shell interactive whatever it runs: it reads the startup file, and `$-` has an `i`.
- `-l` or `--login` reads `/etc/profile` and `~/.profile` first, unless `--noprofile` is given. An
  interactive login shell reads `~/.exshrc` too, which bash leaves to the profile.
- `--rcfile <file>` names another startup file than `~/.exshrc`, and `--norc` means none.
- `--posix` is `-o posix`, and `--` or `-` ends the options.
- `--version`, or `-v` alone, prints the version.
- `-c <command> [name] [args...]` executes an inline command string. When
  additional arguments follow the string, the first argument becomes `$0` for
  diagnostics and the remainder populate the positional parameters so inline
  runs match Bash semantics.

The tracing, bytecode inspection and run flags are those of the other front ends:

- `--dump-ast-json` writes the parsed program to stdout in JSON form.
- `--dump-bytecode` disassembles the compiled bytecode before execution.
- `--dump-bytecode-only` disassembles and exits without running the VM.
- `--dump-ext-builtins` lists available shell builtins.
- `--no-cache` compiles fresh; it neither reads nor writes the bytecode cache.
- `--bundle <script> [-o out]` writes the script as one executable instead of
  running it: a copy of `exsh` with the compiled script and its text appended.
  Run the result with the script's arguments. This is for distribution, not
  source protection: the script text is stored readable. Not available in the
  iOS app. See [bundled executables](https://github.com/emkey1/pscal/blob/main/Docs/bundled_executables.md).
- `--build <script> [-o out]` does the same, with the script translated to C
  and compiled inside; the executable runs that.
- `--native` translates the script (or the `-c` text) to C, compiles it with
  the system C compiler and runs that, cached in `~/.pscal/native_cache`. If a
  step fails, the script runs in the VM with a notice. Not in the iOS app.
- `--deny LIST` refuses builtins of these effect classes: `io`, `net`, `proc`,
  `clock`, `random`, `ext`, `sys`, `all`. `--deny proc` gives a builtins-only
  shell: its own commands, functions, control flow and `$(...)` run, and
  starting a program ends with status 126 and
  `NAME: running a program is denied by --deny proc in this run`.
- `--fx-record FILE` and `--fx-replay FILE` record and replay the results of
  effectful builtins.
- `--prune-cache` removes cache entries whose source file no longer exists, then exits.
- `--semantic-warnings` enables semantic analysis diagnostics prior to execution.
- `--vm-trace-head=<N>` traces the first `N` VM instructions (the same toggle as
  the Pascal and CLike front ends).

Example scripts live under `Examples/exsh/` and cover pipelines, conditionals,
and environment-aware builtins.

Omitting the command string after `-c` emits the diagnostic `exsh: -c: option
requires an argument` and exits with status `2`, mirroring Bash's behaviour.

## Interactive mode

When `exsh` starts with a controlling TTY it first looks for `~/.exshrc`. If the
file exists it is executed with caching disabled; requesting `exit` inside the
file terminates the shell before the interactive loop begins.
Job control starts before the file runs. The runtime only enables it
when `exsh` owns the terminal; otherwise foreground/background helpers
degrade gracefully.

### Prompt customisation

`exsh` honours the `PS1` environment variable for its prompt. Bash-style escape
sequences are expanded, including time specifiers (`\t`, `\T`, `\@`, `\A`,
`\d`, `\D`), working-directory markers (`\w`, `\W`), user and host tokens
(`\u`, `\h`, `\H`), alert/escape characters, and octal/hex escapes. If `PS1`
is unset, the shell defaults to `exsh$ `.

### Line editing, search, and completion

Interactive sessions provide an Emacs-style editing experience. Common control
keys jump to the start/end of the line (`Ctrl-A`, `Ctrl-E`), move the cursor
(`Ctrl-B`, `Ctrl-F`), and navigate history (`Ctrl-P`, `Ctrl-N`). Kill and yank
commands (`Ctrl-U`, `Ctrl-K`, `Ctrl-W`, `Ctrl-Y`) manipulate the kill buffer,
while `Ctrl-L` repaints the screen. Incremental reverse search (`Ctrl-R`) and
`Alt-.` style last-argument insertion reuse the recorded history list. Tab
completion expands the current word via pathname globbing and prints ambiguous
matches in the familiar column layout.

### History handling

The interactive loop performs history expansion before executing a command and
echoes the expanded text when appropriate. All non-empty lines are recorded so
subsequent sessions can navigate, search, and reinsert previous commands. Tilde
expansion runs after history resolution so `!$` and friends can still be joined
with home-directory shortcuts.

History persistence is opt-in. Set `HISTFILE` (for example to
`$HOME/.exsh_history`) to load existing entries at startup and append each new
interactive line. `HISTSIZE` limits the in-memory list, and `HISTFILESIZE`
prunes the on-disk history to the last N entries (both default to 1000/2000
when unset). Writes use append mode to avoid clobbering other tabs; trimming
only rewrites the tail of the file when limits are exceeded.

## Bytecode caching

Compiled scripts are cached in `~/.pscal/bc_cache`. Cache entries are now keyed
by both the source path and the compiler identifier reported by exsh, so the front
end can coexist with Pascal, CLike and Rea bytecode without collisions. Use
`--no-cache` to force a recompile for the current script, and `--prune-cache`
to remove the entries (of every front end) whose source file no longer exists.
It judges nothing else, and keeps any entry it cannot check; `--verbose` lists
each entry it removes or keeps.

## Environment variables

The exsh front end honours the standard process environment:

- What a program sees is what bash would pass it: variables that came in from the
  environment or were exported, plus a `NAME=value` prefix on the command, which also
  reaches what a function, `eval`, `.` or `command` starts. Other variables, arrays and
  locals that are not exported stay in the shell, whatever their size. A local exports on
  its own and takes on the export of the name it hides. On iOS, where nothing execs, each
  program gets a private copy of that environment instead: applets, frontends, a nested
  `sh` and a script run as a command all read that, what they set stays there, and a
  thread they start reads it too. Code that reads the process environment directly (Go
  tools, `VPROC_SHIM_DISABLED` sources) still sees every variable of the session's shell.
- `EXSH_LAST_STATUS` mirrors the most recent exit status observed by the
  runtime and is updated after every builtin or pipeline execution.
- Caching relies on `$HOME` to locate the cache directory and `$PATH` to resolve
  executables when necessary.

Direct parameter interpolation now behaves like a POSIX shell: `$NAME`,
`${NAME}`, `$?`, `$#`, `$@`, `$*`, and positional parameters expand to the
current environment and argument vector. `setenv` accepts `NAME [VALUE]` to set
variables (printing the environment when invoked without arguments), and the
new `unsetenv` builtin mirrors `unset` for scripts that prefer csh-style
naming. The VM argument vector (`$0`, `$1` …) maps directly to the parameters
passed after the script path (`gParamValues` inside the VM), so invoking
`build/bin/exsh script.exsh 1 2 3` exposes `1`, `2`, and `3` to the program.

Interactive sessions also support history expansion beyond `!!`. Numeric
designators like `!-2` and `!42`, prefix/substring searches (`!foo`, `!?bar?`),
and word designators (`!$`, `!*`, `!^`, `!:2`) work against the recorded
history before execution, providing the usual convenience shorthands. Regular
expression lookups (`!?/expr/?`) and substitution designators (`!:s/old/new/` or
`!:gs/old/new/`) are honoured as well, with replacement strings supporting tab
escapes via `\t`.

### Interactive startup configuration

When `exsh` starts in interactive mode it looks for `~/.exshrc` and sources the
file before presenting the prompt. The repository includes a ready-to-use
template under `etc/skel/.exshrc` that configures a colourful prompt, quality of
life aliases, PSCAL builtin helpers, and hooks for per-machine overrides. Copy
the file to your home directory (or use it as a reference when building your
own) to get a sensible default environment immediately.
## Builtins and interaction with the VM

exsh reuses the shared builtin registry defined in pscal-core's `src/backend_ast/builtin.c` and
extends it with orchestration helpers implemented in
pscal-core's `src/backend_ast/shell.c`. The following categories are available out of the box:

- What a script without PSCAL extensions gets is meant to be what bash does, down
  to the status and the words a command sees: quoting, all of `${...}`, arithmetic,
  `[[ ]]` with `=~`, brace and tilde expansion, arrays, process substitution and
  `set -aCefuvx`. Aliases expand at a prompt, and in a script only after
  `shopt -s expand_aliases`. The `bash_parity_*` tests compare the two directly. Still
  different: `select`, `compgen`/`complete`/`compopt`, `suspend`, `declare -n`,
  `printf '%(fmt)T'`, `exit abc` and `{ }` as the body of a `for (( ))`. A job's text in `jobs` is as it was
  written, where bash lays a compound command out again, and `jobs -l` gives a pipeline one
  line. A hard limit set in `$(...)` on a host sets only the soft one, as the substitution
  is this process.
  `set` and `declare` list variables
  but not functions, since a function keeps no source to print. A failed
  assignment with no command, such as `readonly r=1; r=2`, and failed arithmetic in a word
  drop the rest of their line and the script reads on, as under bash, but after a compound
  command over several lines what follows it on its last line still runs. `declare -A` and
  `local -A` can't be used inside a function, a name that `declare` gave no value is set, to
  nothing, and `RANDOM`, `SECONDS` and `EPOCHSECONDS` stay what they are after `unset`.
  Arithmetic syntax errors say `syntax error`, as
  bash does up to 5.2, where 5.3 says `arithmetic syntax error`. Unquoted parentheses among
  a command's words are plain words,
  so `find . ( -name a )` runs where bash reports a syntax error. `set -o posix` does not make a
  failing special builtin end the script, `set -v` is accepted but prints nothing,
  `set -x` and a `DEBUG` trap leave out the header of a `for` or `case`, a trace inside
  `eval` or `$(...)` starts with a single `+`, and `[[ ]]` expands all of its operands first and
  runs one bash can't parse, such as `[[ a == ]]`. A script with more than 65,536 different
  words is refused. On iOS, where nothing
  execs, `./f` runs without the execute bit and `cd` resolves links at once; `/bin/x`
  means `x`, so `/bin/cd` moves the shell, and `which` names builtins and applets, since
  they have no file; `exec` and `env` run a program as a call, and `exec -a` and `-l`
  do not change its name.
  A signal that would end the shell there takes effect at its next command, after any
  foreground command or `wait`, and its caller sees status 128 + the signal rather than a death by
  signal; and a foreground applet is not a child, so `trap ... CHLD` runs only for
  subshells and jobs.
- Things inside one another have a limit, and what lies beyond it is an error, not a crash.
  `$(...)`, `${...}`, `$((...))` and `<(...)` may be written 1,000 levels deep, `{a,b}` 500 and
  extended patterns 200. Compound commands, parentheses in arithmetic, calls of functions,
  `eval`, `source` and substitutions that are running go as deep as the stack has room for:
  with the usual 8 MB that is thousands of compound commands and calls, and some 800
  substitutions. A script beyond it is refused before it starts, with `syntax error: the
  program is nested too deeply` and status 2. A call beyond it fails as one past `FUNCNEST`
  does, which works as in bash: `f: maximum function nesting level exceeded (3751)`, status 1,
  and the rest of the line is dropped.
- A file that is a program, or that has a NUL in its first line, is no script: running it
  gives status 126, as in bash, and so does `source` on a file with more than 256 of them.
  Any other NUL is passed over.
- When the system has no process left, the shell does as bash does. It says `fork: retry: Resource
  temporarily unavailable`, tries again for 15 seconds, and then ends the script or subshell
  with status 254; a prompt only drops the line. A pipeline that can't have a pipe says `pipe
  error: Too many open files` and ends the script with status 129, and a substitution
  says `cannot make pipe for command substitution` and is empty. A pipeline has only the pipes
  between the commands it is starting open, so it can be longer than the limit on open files.
- In the iOS and Mac apps a command is a task inside the app. There can be 1,000 at a time, in
  all tabs together, and fewer when a device is short of memory. `ulimit -u` shows the
  limit and lowers it for a shell and what it starts. `ulimit -n` is each task's own limit on open
  files; the app as a whole has 10,240.
- `/proc` in the apps shows those tasks. `/proc/PID` is there as long as its task is, with the
  task's own `cwd`, `limits`, `fd` and `status`. `/proc/self` is the task that reads it, and a
  builtin with a redirection is one of its own: `read x < /proc/self/stat` reads that of `read`,
  whose parent is the shell. `/proc/$$` is the shell's.
- A command substitution runs in the shell's own process, so that
  `tid=$(builtin ThreadSpawnBuiltin ...)` leaves the thread where the script can wait for
  it. Otherwise it behaves as a subshell: `exec cmd` in one runs the command and ends only
  the substitution, `exec 3> f` in one lasts until it ends, and its background jobs are not
  the shell's afterwards. The shell's jobs are no children of its own: it can list them,
  `wait` does not wait for them, and `wait -n` gives 0 at once for each, then 127, as
  bash does. It reads to end of file, so it waits for a job that still holds
  its output, as bash does, and an interrupt ends that wait. Still different: an `EXIT`
  trap set in a substitution does not run, and a trap it sets takes that signal even when
  it was sent to the shell. On iOS `x=$(a | b > f &)` also waits for the job, whose last
  stage keeps a copy of the pipe.
- `{name}> f`, with any redirection operator, lets the shell pick a descriptor from 10 up
  and puts its number in `name`, which may be an array element. It stays open after the
  command until the script closes it with `{name}>&-`. That goes for `exec`, a builtin, a
  function and a compound command. On a program, a stage or a job it ends with them and
  the shell never hears of the number, as under bash, where each of those is a process;
  with no command at all it only makes the file. In a substitution it ends with the
  substitution. `command prog` counts as the program, and `shopt -s varredir_close` closes
  the descriptor when the command ends, all but `exec`'s, and leaves the name set. A
  word that a `{name}` before it can change, or that holds `$(...)`, expands when its
  redirection's turn comes, so `exec {a}> f {b}>&$a` works. Other words still expand
  before any redirection acts, and that only shows through `${x:=...}`, whose assignment
  stays in the shell on a program, where under bash the process has it.
- Shell control builtins (`cd`, `pwd`, `exit`, `alias`, `export`, `setenv`,
  `unset`, `unsetenv`) and an interactive `help` builtin for listing and
  describing available commands. The directory-stack helpers (`dirs`, `pushd`,
  `popd`) mirror Bash: they maintain `$PWD`, print the stack after each
  mutation, and reject unsupported flag combinations so parity tests stay
  precise.
- Pipeline helpers (`__shell_exec`, `__shell_exec_body`, `__shell_pipeline`,
  `__shell_and`, `__shell_or`, `__shell_subshell`, `__shell_loop`, `__shell_if`).
  A subshell, and any compound command that is a pipeline stage or in the
  background, compiles to a chunk of its own that `__shell_exec_body` starts as one
  command. It runs apart from the shell: a forked child on a host, a thread and
  vproc with a private environment and definitions on iOS. A builtin or function in
  the background or as a stage runs the same way there, so what it changes stays
  there, its file mask with the rest. A simple command in the background or as a
  stage expands its words on the shell before it starts when all they do is read
  variables, and an expansion that fails there (`set -u`) is that command's failure,
  not the shell's. When its words can do more (`$(...)`, `$((...))`, `${v:=x}`,
  `${v:?x}`, a subscript, `$RANDOM`, `$BASHPID`) or the command is `exec`, it starts
  as a body too, so they expand in it. The command then becomes the job or stage: an
  exec with no fork on a host, the job's own thread and vproc on iOS. So `$!`, `wait`
  and `kill` mean the command, as they do for a job whose words are plain. `jobs`
  names such a job by its words as written. `__shell_subshell` only
  opens and closes the redirections of a compound command. When that command is all
  a body runs, nothing runs after its redirections, so no copy of what they replaced
  is kept: a background job that sends its output elsewhere does not hold the caller's
  stdout open.
- The complete PSCAL builtin catalog (HTTP, sockets, JSON, extended math/string
  groups, optional SQLite/SDL bindings) via `registerAllBuiltins()`.
- Command-dispatch diagnostics such as `hash` and `enable` let
  scripts inspect the cached PATH table or enumerate disabled builtins without
  leaving the shell.

The `builtin` shell command bridges these catalogs into scripts. Invoke it with
the VM builtin name followed by any arguments. Values are treated as strings by
default; prefix a token with `int:`, `float:`/`double:`/`real:`, `bool:` or
`str:` to coerce the argument to the corresponding VM type. Supplying `nil` (or
`nil:`) passes the VM's `nil` value directly. When the target builtin returns a
value, `builtin` prints it to `stdout`; procedures that return `void` simply set
`EXSH_LAST_STATUS` to `0` on success.

High-level control-flow syntax (`if`, `while`/`until`, and `for`) lowers to the
loop helpers above, which cooperate with real VM jump opcodes. The runtime
evaluates conditions using shell truthiness rules and only executes the branch
or loop body whose guard succeeds.

Job control follows Bash's conventions. `jobs` collates the active table,
`disown` removes entries without killing them, `fg`/`bg` resume stopped
pipelines, and `wait`/`kill` honour `%`-style specifiers while normalising
signal names and integers. All helpers consult the shared job ledger so output
stays stable when pipelines fork or launch nested processes.
With job control off, in a script, a subshell or a shell with no terminal, a command stays
in the shell's process group, as under bash. So the terminal's keys reach the script's shell
and its command together, `kill 0` reaches the whole script, and `kill -- -$!` says no such
process. Ctrl-C ends the script if it ended the command; a command that dealt with it leaves
the script going, though a trap still runs. Ctrl-Z stops them all, and they go on together.
A job started with `&` ignores Ctrl-C and Ctrl-\, and if the terminal is its stdin it reads
`/dev/null`. `kill %1` signals the job's commands one by one. `set -m` turns job control on
in a script, for its subshells too, and `set +m` turns it off at a prompt. Such a script has the
terminal only if it is in front itself: started with `&`, it leaves the terminal with the prompt,
and a command of it that uses the terminal is stopped. With job control `kill %1` reaches
everything the job has started, and `wait` is done with a job that has stopped: its status is
128 + the signal, and `wait -f` waits for its end. A prompt's user hears of a job that stops: at once if it was
in front, or else before the next prompt. A script run as a command, as `sh file` or
`./file`, has no job control however it was started; on iOS it runs on a thread of its own, so
Ctrl-Z parks it and `fg` goes on. The last stage of a pipeline runs on the prompt's own thread
there, which cannot park, so Ctrl-Z ends a script in that place, and the prompt shows it stopped. A
simple command started with `&` reads `/dev/null` there at a prompt too, where bash stops one that
reads the terminal; a subshell, as in `(cat) &`, is stopped.

## Accessing core and extended builtins

`shellRunSource` registers the full PSCAL builtin catalog before compiling a
script, so every shell run has access to the same VM services as the Pascal and
C-like front ends. Shell-specific helpers are
compiled into the runtime and exposed through builtin handlers such as `cd`,
`jobs`, `fg`, and `bg` for job control, along with `builtin` for invoking VM
routines directly.

The `builtin` command accepts the VM builtin name followed by arguments. Prefix
tokens with `int:`, `float:`/`double:`/`real:`, `bool:`, `str:`/`raw:`, or
`nil`/`nil:` to coerce shell words into the expected VM type; otherwise values
are passed as strings. Return values are printed automatically when the
underlying builtin reports success.

Extended builtin groups are linked at build time. You can inspect the compiled
inventory by running `exsh --dump-ext-builtins`, which produces the same
category/group/function listing used by other front ends.
Available categories include math, system, SQLite, graphics, yyjson, and other
optional modules controlled by the `-DENABLE_EXT_BUILTIN_*` CMake flags.

EXIT traps now run with a clean execution context. The runtime snapshots exit
and loop flags before invoking the trap body, merges any new requests after it
finishes, and only escalates deferred `set -e` failures once conditional guards
have had a chance to handle them. This keeps `&&`, `||`, and `if` short-circuits
behaving like Bash while preserving pending exits when the trap requests an
override.
An EXIT trap sees the redirections around the `exit` that ended the script, as
under Bash, except those opened inside the text of an `eval`, a sourced file or
a trap, which are undone first. A `return` in a trap's text ends the function or
sourced file the trap broke into. A function starts without its caller's `ERR`
and `RETURN` traps unless `set -E` and `set -T` hand them on, or `declare -ft`
for that one function. No trap runs for what its own text does, though it does for
the text of another, and none is started a second time while it runs.

A signal that ends the shell runs the EXIT trap first, with `$?` as it was, and then the
shell dies of the signal, whatever the trap says. In the apps each signal is noted and
acted on, so that needs nothing more. On a host the shell catches `HUP`, `PIPE`, `ALRM`,
`TERM`, `USR1` and the like only while there is an EXIT trap that has not begun
(`shellRuntimeCatchEndings`). Then whatever it waits for ends at once: these handlers
restart no call, `shellWaitPidUntilEnding` sleeps in `sigsuspend`, and a full pipe
refuses what a builtin still has to write. What it can't break into ends by the signal's
default the second time it comes. Before `exec` it lets go of all it caught
(`shellSignalsForProgram`), and a child does so before it takes any signal
(`shellForkHoldingSignals`). At a prompt `TERM` is caught and passed over.

A trap's signal is noted when it arrives and its command runs at the next command
boundary, after the status of the command that was running is set. Only `wait`
stops early for it, with status 128 + the signal, and the job stays waited for.
On iOS a signal waits on the task table: each builtin, `eval` and sourced file runs
under a vproc that ends with the command, so a trap is set on the task that is the
shell (`shellRuntimeOwnPid`), not on the current vproc, and the shell's thread
collects what waits there at each boundary (`vprocDeliverTaskSignals`). A new stage
or job takes ignored signals from the shell and none of its traps
(`vprocResetCaughtSignals`, as exec would). The shell's thread is never cancelled,
even by way of a stage running on it: what would end the shell waits for it to unwind
(`vprocSetUnwindsItself`).

A substitution runs in the shell's process, where under bash it is a process of its
own that a signal sent to the shell does not reach. So what is sent waits for it, and
the shell takes it when the command the substitution was part of is done: `x=$(cmd)`
assigns, then the trap runs, and its output and its `exit` are the shell's
(`gShellSubstitutionSignals`). A trap the substitution sets itself is its own, and it
takes that signal whichever pid it was sent to, since `$$` and `$BASHPID` are one
process here. What it does to a trap ends with it. Ctrl-C reaches a foreground's whole
group and under bash a substitution's process dies of it, so `SIGINT` and `SIGQUIT`
end the body and the shell's trap runs afterwards. `kill -INT $$` from inside does the
same, where bash's substitution would go on.

## Worker threads and builtin orchestration

`ThreadSpawnBuiltin` lets shell scripts queue allow-listed VM builtins—such as
`dnslookup`, the asynchronous HTTP helpers, and `delay`—onto the shared worker
pool. Pass either the builtin name or numeric id followed by any arguments; the
call returns a thread handle. Pair it with `WaitForThread` to block until the
worker finishes and surface its status through `EXSH_LAST_STATUS`, or call
`ThreadGetResult(handle, true)` to read and immediately clear any cached
payload/status pair so the slot can be reused.

`ThreadPoolSubmit` exposes the same interface but marks the call as
submit-only so interactive scripts can continue processing foreground commands.
Use `ThreadSetName` to attach descriptive labels to workers and
`ThreadLookup("label")` to map those names back to handles from other parts of
the script. `ThreadPause`, `ThreadResume`, and `ThreadCancel` expose cooperative
control over long-running assignments, while `ThreadStats` produces a JSON-ready
snapshot of pool usage for dashboards and logs.

The bundled examples demonstrate these helpers in practice:

- `Examples/exsh/threading_demo` runs a DNS lookup alongside a timer and prints
  the stored result.
- `Examples/exsh/parallel-check` scales the pattern across an arbitrary host
  list, tagging each slot via `ThreadSetName` before reporting success and
  failure counts.

## Grammar coverage

The parser now accepts the broader POSIX grammar expected by automation-heavy
scripts. Here documents honour quoting rules (`<<word` expands variables while
`<<'word'` keeps literal text), brace groups run in the current shell context
and can appear inside pipelines, and leading `!` prefixes invert pipeline exit
statuses. `time` is a keyword in front of a pipeline, with `-p` and `TIMEFORMAT`;
quoted (`\time`) it is the command or applet. Multi-line `for` loops with backslash continuations and complex
`case` clauses split across lines (including pattern alternation with `|`) are
all recognised. Targeted regression scripts under `Tests/exsh/tests/`
exercise these constructs so future grammar work can expand safely.

Because `exsh` feeds every script through the same VM, shell programs can invoke
VM builtins directly—for example calling `HttpRequest` from a pipeline stage or
mixing shell conditionals with VM networking. Extended builtin groups that are
enabled at configure time are linked into the exsh binary automatically and
exposed through the same dispatch table as other front ends.

## Working with examples and tests

Sample scripts demonstrating pipelines, conditionals, and environment-focused
builtins live in `Examples/exsh/`. The regression suite under `Tests/exsh/`
runs these scripts through `build/bin/exsh`, checks stdout/stderr, and verifies
exit codes. The CI workflow executes the new suite alongside the Pascal, CLike,
and Rea test runs.
