# exsh changelog

Versions are `MAJOR.MINOR.PATCH` (see [README.md](README.md#versions)): MAJOR for a change that
breaks a script that worked before, MINOR for new features or changed behaviour, PATCH for fixes
only. One entry per release that changes exsh.

## 2.2.0 (PSCAL V.1R37)

- What bash has and exsh didn't, up to a short list in the
  [manual](docs/exsh_overview.md#what-bash-has-and-exsh-doesnt):
  - `select`.
  - `declare -n` and `local -n`, names that stand for another variable, an array or an element.
  - `export -f`: the shells that a script starts have the function. `declare -f`, `type` and `set`
    show a function's text, laid out as bash does.
  - `${x@E}`, `${x@P}`, `${x@A}`, `${x@a}`, `${x@K}`, `${x@k}`, `${x~}` and `${x~~}`, and
    `printf '%(%Y-%m-%d)T'`.
  - `shopt -s globstar`, `lastpipe`, `localvar_inherit`, `cdable_vars` and `extdebug`.
  - `BASH_COMMAND`, `BASH_SUBSHELL`, `BASH_ARGV0`, `BASH_EXECUTION_STRING`, `BASHOPTS`, `SHELLOPTS`,
    `SRANDOM`, `DIRSTACK`, `GROUPS`, `HISTCMD`, `COMP_WORDBREAKS`, `SHLVL` and `$_`, and `RANDOM`,
    `SECONDS` and the like lose their meaning with `unset`.
  - `CDPATH`, `GLOBIGNORE`, `BASH_ENV`, `BASH_XTRACEFD` and `BASH_COMPAT`, and at a prompt
    `PROMPT_COMMAND`, `PS0`, `PROMPT_DIRTRIM`, `HISTCONTROL`, `HISTIGNORE`, `HISTTIMEFORMAT` and
    `IGNOREEOF`.
  - `pushd`, `popd` and `dirs` with their options, `hash -p`, `-d` and `-l`, `enable -s`, `help -m` and
    patterns for `help`, `declare -I` and `-c`, `readonly -f`, `read -e` and `-i`, `test -R`, several
    jobs for `bg`, `set -b` and `-p`.
  - `<(cmd)` and `>(cmd)` set `$!`, and `wait` waits for them.
  - A `DEBUG` trap runs for the head of a `for` and as a function begins under `set -T`, and one that
    fails ends a script under `set -e`. `PS4` is a prompt like the others.
- Adding elements one by one to an array takes the same time however large it is. 20,000 times
  `a+=(x)` took half a minute, and takes a twentieth of a second.
- A function that `export -f` hands on could keep the shell busy for ever as it started, `exit` in a
  `DEBUG` trap lost the `EXIT` trap, and `USER` was set anew on a Mac and on Linux.
- iOS and Mac apps: there is a command `bash`. It is this shell, as `sh` is.
- iOS app: a symbolic link to an absolute path leads there. It led nowhere, and those that exist work after
  the update.
- iOS and Mac apps: `ls -l` and `stat` give a symbolic link the length of what it shows.
- `while ! cmd` and `until ! cmd` do what they say when the command is `[`, `test`, `(( ))`,
  `true`, `false` or `:`. The `!` was ignored, so the loop ran for ever or not at all. A
  function or an alias with one of those names is called in a loop's condition too.
- A command, a `for` list, a `case` and a redirection take a list of any length. What came
  after the 254th word was lost, or run as a command of its own. A script with more than 65,536
  different words is refused with a message that says so.
- `$(<file)` is what the file holds, and `<(<file)` reads it. Both were empty.
- `--native` is accepted and has no effect, and `--build` does what `--bundle` does. Translated to C a
  script ran no faster and took up to a minute to compile, and it ignored `set -e` and `ERR` traps.
- A long loop doesn't grow. Each command kept up to 200 bytes for good, and a string that a loop makes longer kept every
  length it has had.
- iOS and Mac apps: a script that is killed, or whose tab is closed, runs its `EXIT` trap and gives back its memory. A
  script on its own is told of a closed tab with `SIGHUP`, as on Linux, and has up to a second for its traps.
- A failure in the body of a `for (( ))` ends a `set -e` script.
- `$PIPESTATUS` holds the command's own status after `!`, and is set after `(( ))` and `[[ ]]`.
- `set -x` shows `(( ))` as bash does, and a loop's condition. A `DEBUG` trap runs before a loop's
  condition, one set in a function runs there, and `$LINENO` in it is the command's line.
- `hash` accepts a builtin and a function, and fails for a name that is nothing.
- A redirection that fails, and a program that can't be started, are reported with the script's
  name and line.
- `${!x}` takes a name and nothing else. Any other value of `x` was expanded once more, so that it
  could run a command, and `x='!x'` crashed the shell.
- An array's name alone is its first element wherever a variable is set or read. `x=1`, `read x`,
  `for x`, `((x=1))`, `printf -v x`, `declare x=1` and `${x:=1}` threw the other elements away. An
  element set in a function's own array no longer changes the variable outside, and `v=1; v[1]=2`
  keeps the 1.
- Assigning to a read-only variable drops the rest of the line, and the script goes on with the next
  one. It ended the script. `${x:=1}` and `local x` on such a name are refused.
- `local -r`, `declare -r` in a function and `readonly` on a local hold for that call of the function. The
  name stayed read-only for good, `readonly x` emptied a local `x`, and a second `local x=1` could change a
  read-only one. `readonly -p` shows arrays as arrays and the locals too, and there is `readonly -a` and `-A`.
- Extended patterns work in `${x##+( )}`, `${x//+(a)/b}` and `case x in !(a))`, follow
  `shopt extglob`, and match a letter beyond ASCII as one. A `(` that starts no group is a plain
  character, so `case "$x" in *"("*)` finds one. Long texts, which could take for ever, take
  milliseconds. `${x//*/-}` gives one dash instead of two.
- `EPOCHSECONDS`, `EPOCHREALTIME` and `FUNCNEST`.
- `exsh` takes the options of a shell: those of `set`, as in `exsh -eu script` and `exsh -xc 'cmd'`,
  `-o pipefail`, `-O extglob`, `-s`, `-n` to check the syntax, `-i`, `-l`, `--rcfile`, `--norc`,
  `--noprofile` and `--`. It knew `-c` and refused the rest. `$BASH` names the shell that runs the script.
- A script that is started without arguments has none. One without `#!` saw those of the script or
  function that started it.
- The prompt has its terminal back after a command that was killed or stopped while the terminal was
  set up for it. What was typed then didn't show.
- A function that calls itself without end, and commands or expansions thousands of levels deep, end
  with an error. They crashed the shell, or kept it busy for ever.
- `exsh FILE` and `source FILE` refuse a file that is a program, with status 126. A NUL in a script
  is passed over; it ended the script without a word.
- `test` and `[` take a number with blanks after it.
- Ctrl-C at a prompt ends the whole line, also from inside a function, `eval`, a sourced file or
  `$( )`, and `$?` is 130. The rest of the line went on, and `$?` was often 0. Whichever command of a
  pipeline it ends counts, so nothing follows in `sleep 9 | true; echo x` either.
- Whatever the shell itself waits for ends at Ctrl-C: `wait`, `fg`, `read -t`, `mapfile`, `source`,
  `$(<fifo)`, a FIFO without another end, a builtin that writes to a full pipe. On a Mac and on Linux
  these waited on.
- A trap runs while the shell waits in one of them. `exit N` in a trap ends the shell with N wherever
  it came, and after a trap `$?` and `$PIPESTATUS` are what they were before.
- A signal sent right after `cmd &` arrives. When the shell had a trap for it, most of them were lost.
  A background job of a script ignores Ctrl-C although the script has a trap for it, and a foreground
  job that dies of Ctrl-C no longer runs the shell's trap.
- A trap for `EXIT` set inside `$( )` or `<( )` runs when that ends. It never did. The script's own
  runs too when Ctrl-C came during a `$( )`.
- Ctrl-Z ends the loops around the job that it stops, and Ctrl-\ ends only the command. `return 130`
  and `(exit 130)` no longer count as Ctrl-C.
- On a Mac and on Linux the `EXIT` trap runs when `TERM`, `HUP`, `PIPE`, `ALRM`, `USR1` or another
  signal ends the shell, so that a script tidies up when it is killed. The shell died at once, without
  it. `$?` in the trap is what it was before the signal, and the trap runs once, also when another
  signal comes while it does.
- A script that writes to a pipe nobody reads any more ends, as in `while :; do echo y; done | head -1`.
  On a Mac and on Linux it went on for ever, and the programs it started had `PIPE` ignored.
- A signal that comes while `exec` starts a program reaches that program. It could be lost. One that
  comes just as `read` or the prompt starts to wait ends that wait. It could be left until the next key.
- Ctrl-C sent to a shell at its prompt, as by `kill -INT`, drops the line as the key does. The terminal
  was left waiting for whole lines while the shell went on editing one. A trap for `INT` runs at the
  prompt, and after `trap '' INT` the key does nothing there.
- A program that sets up the terminal as it starts, as `stty`, `less`, `vi` and `watch` do, is no longer
  stopped for it now and then.
- In a script with `set -m`, what a subshell or a function in a pipeline runs leaves the terminal to
  the command in front, and can read it when it is in front. It could be stopped for good. A subshell
  has no job control of its own until it says `set -m`, and `kill -- -$!` reaches a whole pipeline.
- A script or a subshell with `set -m` that is started with `&` at a prompt stays behind it. On a Mac and
  on Linux it took the terminal, and the shell that was being typed in ended. In a pipeline, or with its
  input from a file, its commands get the terminal, and keep it while the rest of the pipeline starts. They
  were stopped for using it.
- `kill %1` sends the signal, to all of the job, and is done. With `-CONT` it waited until the job had
  ended, and a job that ignores or handles `TERM` was taken for one that had died of it. A job that is
  stopped goes on when it gets `TERM` or `HUP`, to end of them.
- `wait` is done with a job that has stopped, with 128 + the signal, and `wait -f` waits for its end. It
  waited for ever.
- The shell tells of a job that stops, as `[1]+  Stopped   sleep 30`: right after Ctrl-Z, and before the next
  prompt when it was in the background, as `cat &` is. On a Mac and on Linux only `jobs` showed that, and in
  the apps nothing told of a job in the background.
- `cd` and `pushd` name the folder that they can't go to.
- What a script ignores by `trap '' TSTP`, `TTIN` or `TTOU` the programs it starts ignore too. They were
  stopped, and the script waited for them.
- After `trap '' CHLD`, or started with `CHLD` ignored, the shell knows how its commands ended. Every
  status was 0, and `wait -n` never came back. Only the programs find the signal ignored.
- `trap` lists each trap once, in the order of the signals' numbers. `kill -l` and `trap -l` print bash's
  table, and `kill -l 143` says `TERM`. On Linux the names from `RTMIN` to `RTMAX` can be sent and caught, on a
  Mac `INFO` and `EMT` can.
- `ERR`, `DEBUG` and `RETURN` traps run for what the text of another trap does, and a trap that a
  subshell sets there runs too. A `DEBUG` trap rests while a sourced file runs, unless `set -T` hands
  it on.
- `kill 0` and `kill $$` at a prompt leave the shell running on a Mac and on Linux too: it ignores
  `TERM` there.
- Built from this repository alone on a Mac, the shell takes a `[` that nothing closes as a plain
  character in a pattern, as in `case $x in [)`, and `$(builtin SystemInfo | grep gpu)` has output.
- `break` and `continue` in a function leave the loops of its caller alone. In a subshell without a
  loop they say so and go on, where the subshell ended without a word.
- `read -t N` waits N seconds in all, not for each character, and what came by then is in the
  variable. A limit that is no number is refused. `$TMOUT` limits a `read` without `-t`.
- Descriptors 3 to 9 are free at a prompt too. The shell had a pipe and copies of the terminal there,
  so that `exec 3<> fifo` hung it.
- `exec` says why a folder, or a file that may not be run, can't be started, with status 126.
- A script that uses `builtin ReadKey` or another screen routine keeps its traps.
- When no process can be made, the shell tries again for 15 seconds, as bash does, and then the
  script ends with status 254. It went on at once, and ran the later commands of a pipeline one by
  one without their input. When no pipe can be made the script ends too, and `$(cmd)` says why it
  is empty.
- A pipeline needs a few open files, however long it is. One of more than about 130 commands
  failed on a Mac, where 256 is the usual limit.
- On a Mac functions can call each other four times as deep, some 1,400 levels instead of 380.
- A long script starts sooner: one with 20,000 different commands took 2.4 seconds to compile, now
  0.2.
- `a[i + 1]=x`, `a[${#a[@]}]=x`, `a[b[1]]=x` and `m[two words]=x` are assignments. They were taken for
  commands. A key of an associative array is kept as it is, quotes, backslashes and blanks included, and
  is never run: `k='$(cmd)'; (( m[$k]++ ))` started `cmd`. A subscript is worked out once, where
  `a[i++]+=x` did it twice, and `${a[-1]}`, `a[-1]=x` and `unset 'a[-1]'` count from the highest index.
- `declare -A` and `local -A` work in a function, `m=()` leaves an associative array one, and
  `declare -A m=(key value ...)` takes pairs. `read -a` and `mapfile` fill the function's own array;
  they wrote over the one outside. `mapfile` has all of bash's options.
- `declare`, `local`, `readonly` and `export` take `a[3]=x`, refuse a wrong name and go on with the next.
  Without a value they leave a variable unset, `declare -g` reaches the global one behind a local, and
  `local -` keeps what `set` changes to the function. The attributes `-i`, `-l` and `-u` count for the
  elements of arrays, `read`, `printf -v`, `mapfile` and loops, and end with `unset`.
- `x=$*` and other words that aren't split are joined with the first character of `IFS`. An unquoted
  `&` in `${x/a/<&>}` stands for what was found, as in bash 5.2; `shopt -u patsub_replacement` turns
  that off. `${x^^}`, `${x,,}` and `declare -u` change letters beyond ASCII, `$'\u00e9'` is a letter,
  and `nocasematch` counts for `${x/a/b}` and `=~`.
- `.*` finds no `.` and `..` any more, so `rm -r .*` leaves the directory above alone
  (`shopt -u globskipdots` brings them back).
- `[[ ]]` expands an operand when the test gets to it. What `&&` or `||` leaves out was expanded too,
  so that its commands ran. `[[ -e <(cmd) ]]` works, a test with a mistake in it says so, and an unset
  variable in one ends a `set -u` script.
- `printf '%d' 5000000000` printed 705032704. `printf` writes whole numbers of 64 bits now.
- `for ((...)) { ...; }` and `for x in a b; { ...; }` are loops. `{` and `}` are plain words except where
  a command may begin, so `[ "$c" = } ]` in a function and `case $c in {)` are no syntax errors, and
  `{ echo a }` needs a `;` before its `}`, as in bash.
- `set -x` expands `PS4` each time and repeats its first character in `$(...)`, `eval`, a sourced file and
  a trap. It shows the heads of `for` and `case`, each test of `[[ ]]`, and assignments as written.
- A built-in command refuses an option that it doesn't know with its usage line and status 2, also
  `set -Z`, which did nothing. All of them take `--`. `kill ''`, which signalled the script and
  everything it had started, is refused, `exit 1 2` doesn't end the shell, and `trap EXIT` and
  `trap 2 3` reset those traps.
- `read -t` ends in time though input keeps coming, `read -u` with a number that isn't open fails, where
  it waited for ever on Linux, and `read -p` prompts only at a terminal. `getopts` sets its variable to
  `?` at the end, follows `OPTERR=0`, and names the script in its messages.
- `set -n` stops a script, `set -P` makes `cd` and `pwd` give paths without links, and `set +H` turns
  history expansion off.
- Tab completes names behind `~/`, and the `~` stays in the line. Behind `cd` it offers only directories.
- `help` describes every command, in lines that fit the window, and has `-d` and `-s`. `exsh --help` and
  `--version` print the same as those of PSCAL's other programs, an unknown option gives two lines and
  status 2, and `exsh testjobs` runs the script of that name.
- The manual says [what bash has and exsh doesn't](docs/exsh_overview.md#what-bash-has-and-exsh-doesnt).
- iOS and Mac apps: a pattern keeps what it says itself: `./*` found `-rf` and not `./-rf`, so that
  `rm ./*` took a file of that name for its options. Tab works behind `~/`, where it did nothing.
- iOS and Mac apps: `cd -P` and `pwd -P` give the path without links, `umask` is the tab's own, and
  `type -t` says `file` for the apps' tools, as for any program.
- iOS and Mac apps: each tab has functions, aliases, `shopt` options and `bind` settings of its own.
  They were shared, and two tabs that started at once could end the app.
- iOS and Mac apps: a long pipeline or many jobs no longer run out of files at 256 for the whole
  app, or wait for ever when they do. There can be 1,000 tasks at a time, which `ulimit -u` shows,
  so that a script that starts itself without end gets an error, not the app killed.
- iOS and Mac apps: what a shell starts gets every file the shell has open. It got the first 32
  above stderr. `ls /proc/self/fd` with hundreds of them took minutes.
- iOS and Mac apps: what waits or is busy ends at Ctrl-C, `kill -INT` and `timeout -s INT`, be it a
  tool, a program or a loop. A command that was ended changes no more files: `sort -o f` leaves `f`
  as it was and `rm -r` stops. Its files are closed, and a kill can't hang or end the app.
- iOS and Mac apps: Ctrl-C reaches only the tab it is typed in, and what one tab waits for doesn't
  stop the others or keep their pipes open. A job stopped with Ctrl-Z no longer takes the next key.
- iOS and Mac apps: a program started with `exec` gets its signals like any other, and `set -m` in a
  script counts in the background too.
- iOS and Mac apps: commands that share an input file, as in `{ a; b; } < file`, each go on where the
  one before stopped. A program that read some of it took the rest away.
- iOS and Mac apps: `/proc/PID` goes away with its task, `/proc/self` is always the one that asks,
  and `cwd`, `limits`, `fd` and the names are the task's own.
- iOS and Mac apps: `$$` inside `$( )` is the shell's number in `eval`, a function and a sourced file
  too. It was another task's there.
- iOS and Mac apps: what is typed while a tab starts reaches its shell. The first keys were lost. A
  paste of more than 4 KB arrives in order also when the program doesn't read at once.
- iOS and Mac apps: `command -v`, `type`, `which` and `hash` find every tool. They missed 44,
  `mkdir`, `tar` and `awk` among them. `explore FILE` opens the Code Explorer (since V.1R36).
- iOS and Mac apps: `watch ./script`, `watch pascal prog.pas` and `watch 'ls | wc -l'` show what
  they print. They said "No child processes". `command time ./script` finds the script.
- iOS and Mac apps: a program, or the shell itself, no longer stops now and then as if by Ctrl-C when a
  program beside it or in another tab ends. Ctrl-C can't hang `yes`, `top`, `watch`, `curl` or `tail`.
- iOS and Mac apps: `$(cmd)` waits for everything that can still write into it, as a `>(cmd)` or a job
  that a subshell has left behind. What came late was lost.
- iOS and Mac apps: `wait` finds the script's jobs also in a sourced file, an `eval` or a trap, and behind
  `command`. It came back at once with status 0 while the job went on, `wait -n` never came back, and `fg`
  failed there. A trap for `CHLD` hears of a job's end there too. The same went wrong anywhere after `timeout`,
  `xargs`, `nohup` or `find -exec` had run a script beside the job.
- iOS and Mac apps: a program started inside an `eval`, a sourced file or a trap ignores what was told to be
  ignored there, as after `trap '' HUP`. It had only what was ignored before.
- iOS and Mac apps: a window or a sound belongs to the program, or the shell, that opened it, and goes
  when that ends or is killed. A killed program's window stayed in front of the terminal, and the end of any
  other program could close it. After `kill` at `WaitKeyEvent` no program could open a window again.
- iOS and Mac apps: a tool that is killed while the system loads a library for it no longer takes the app
  with it, as `md5sum` or `ssh` in their first moments.
- iOS and Mac apps: `echo` and `declare -p` of a long text take a hundredth of the time, and a script that
  prints line by line less than half.
- iOS and Mac apps: every program in one of PSCAL's languages took 0.2 seconds longer than it needed. A
  script that runs a hundred of them is 20 seconds faster.
- iOS and Mac apps: the program and the options on a script's first line count, as in `#!/bin/sh -e` and
  `#!/usr/bin/awk -f`, and one that isn't there is an error. All of them ran as scripts of the shell.
- iOS and Mac apps: `env /bin/sh`, `xargs /usr/bin/awk` and `exec /bin/ls` find the tools by path, as a
  command line does.
- iOS and Mac apps: `kill` says "No such process" when there is none. It gave another reason, as "Bad file
  descriptor". `wait` right behind the kill of a stopped job gives that signal, never the one that stopped it.
- iOS and Mac apps: `timeout` ends its command at the limit also where that signal is ignored, as `INT` is for
  what a script starts with `&`. A signal that came just as the command began ended it without its traps.
- iOS and Mac apps: a signal for a script that `env`, `nohup`, `timeout`, `xargs` or `find -exec` runs
  reaches its traps, and `kill -STOP` stops it. The signal ended it without them.
- iOS and Mac apps: `kill`, a stop and Ctrl-C reach every stage of a pipeline that is just starting. The
  first one could go on, and one started by `eval`, `source` or a function could end the app.
- iOS and Mac apps: a trap runs before the next command, also when the signal comes just as a job or a
  subshell ends. It could run one command late. A script that signals its own group, itself included, while
  jobs in it end could end the app.
- iOS and Mac apps: `QUIT` ends a subshell, as elsewhere. It went on.
- iOS and Mac apps: a tool whose reader has gone ends, as in `seq 9999999 | head -1`. Some went on for ever.
- iOS and Mac apps: the last command of a pipeline keeps the terminal while the ones before it start. `stty`
  there could end with "Interrupted system call".
- iOS and Mac apps: `top` keeps to its interval. One second took it 1.4.
- iOS and Mac apps: `timeout` has GNU's options and status: `-k`, `-f`, `-p`, `-v`, 137 after a `KILL`. A
  signal for `timeout` goes to its command.
- iOS and Mac apps: `micro` can be killed, and its tab closed, without ending the app. Two of them no longer
  save new files into each other's folder, and one opens a file with a backup of unsaved text, where it hung.
- iOS and Mac apps: `./notes.txt` is refused with status 126 when the file has no execute bit. It was
  read as a script. A file that starts with `#!` still runs without the bit.
- Ctrl-C while `--native` is still compiling ends the program. It then ran after all, in the VM.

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
