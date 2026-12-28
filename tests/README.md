# exsh front-end regression tests

Run the suite after building the project:

```sh
python3 exsh_test_harness.py
```

Use `--list` to enumerate available cases or `--only <id>` to filter by test id
substring. Test definitions live in `tests/manifest.json` and reuse the example
programs under `Examples/exsh/`.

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
