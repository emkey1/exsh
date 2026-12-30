# exsh front-end regression tests

Run the suite after building the project:

```sh
python3 exsh_test_harness.py
```

Use `--list` to enumerate available cases or `--only <id>` to filter by test id
substring. Test definitions live in `tests/manifest.json` and reuse the example
programs under `examples/exsh/`.

`tests/small_scripts.txt` holds some 960 scripts of a line or two, each with what bash 5.2 prints for it.
`tests/known_differences.txt` holds another 70 with what exsh prints, for the differences that the manual names: one
that fails there has become equal or worse, and in the first case it moves to the other table. `tools/small_scripts.py
SHELL TABLE...` runs them in a second or two, and `run.sh` does so after the manifest. For a new one write its `$` line
into the table and let the table's own shell, bash 5.2 or exsh, fill in the rest with `--write`; the form is described
at the head of the tool. With `--app` the shell is the one of the apps, which leaves out what needs other programs.

`tests/exsh_interactive_test_harness.py` runs the shell on a terminal of its own: the line editor,
Ctrl-C, Ctrl-Z and jobs at the prompt. In the umbrella repo `Tests/run_exsh_ios_host_tests.sh` runs all
of it against the shell as the apps have it. That part alone, with `--only <id>` for one test:

```sh
Tests/run_exsh_ios_interactive_signal_tests.sh
```

The `line_wrap` tests in that harness replay what the line editor sends on a small model of a
terminal and compare the screen with the line printed once, at many widths. `tests/run.sh` without
arguments runs the whole of that harness after the manifest, on either build. By itself:

```sh
python3 tests/exsh_interactive_test_harness.py --executable build/exsh --jobs 4
```
