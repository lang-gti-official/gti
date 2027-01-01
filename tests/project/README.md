# tests/project

Driver, `gti.toml`, packaging and CLI behaviour. A directory holding a
`test.transcript` is one test; everything else in that directory (and below
it) is the project the commands run against. `gti-test` finds it by walking,
so adding a test edits no registration.

```
tests/project/dependency_warnings/
  test.transcript
  app/gti.toml, app/src/main.gti
  warning-library/…, warning-leaf/…
```

The directory is copied to a temporary location (the transcript itself is
left out) and the commands run there in order, with `HOME`,
`XDG_CACHE_HOME` and `XDG_CONFIG_HOME` inside the temporary directory,
`NO_COLOR=1`, `TERM=dumb` and stdin from `/dev/null`. A failing command stops
the transcript.

```
// The first line says what the transcript checks; later `//` lines are
// comments.
$ cd app
$ gti check
stderr: $DIR/app/src/main.gti:2:14: warning[GTI-S2096]
stdout: Diagnostics: 0 errors, 1 warnings
$ gti build --verbose
$ gti build --verbose
stderr: gti: cache hit
$ gti check --profile nosuch
? 65
!stdout: Checked
```

| Line | Meaning |
| --- | --- |
| `$ program args…` | run a command; `gti` and `gti_lsp` are the built tools, other programs come from `PATH`; `"…"` groups words, `$DIR` is the copied directory and `$HOME` the commands' home, and `$GTI` the tested executable path for helper arguments |
| `$ tty: program args…` | run it with stdout and stderr on one pseudo-terminal (80×24, newlines untranslated); its expectations are all `stdout:` |
| `$ cd dir` | change the directory later commands run in |
| `env NAME=value` | set a variable for every later command; `$DIR`, `$HOME` and `$PATH` (the PATH later commands would otherwise see) expand in the value |
| `unset NAME` | remove a variable (also `HOME`, `NO_COLOR`, `TERM`) from later commands |
| `slow` | the slow tier's limit; only under a `slow/` directory (`tests/slow/project/<name>/`, run by `gti_test_slow`) |
| `? N` | the exit code (default 0) |
| `stdout: text`, `stderr: text` | that stream contains `text` |
| `!stdout: text`, `!stderr: text` | that stream does not contain `text` |

In expectation text `\e` is the escape character (colour sequences such as
`\e[1;33m`) and `\\` a backslash; failure output shows escapes as `\e`.

Output is normalised before matching: the copied directory becomes `$DIR`,
the home `$HOME`,
the standard library root `$STD`, the `gti` path `gti`, and durations such
as `0.63s` or `12 ms` become `<time>`. All commands together get 20 s of CPU
(scaled by `GTI_TEST_TIME_SCALE`). The aggregate includes completed child
processes and the final command; exceeding it is a CPU timeout even when each
command exits successfully. Each command also has a wall backstop of four times
the transcript CPU limit. Reaching that backstop reports a wall timeout rather
than claiming the measured CPU was over budget. A test that needs more belongs in
`tests/slow/project/` with a `slow` line (120 s). `--bless` runs every command and rewrites only what it can
know: each `? N` becomes the actual exit code, and a command with no
`stdout:`/`stderr:` lines gains a `stderr:` line per diagnostic header it
printed (at most five). Other expectations are written by hand and are never
rewritten.

A `test.transcript` is a project test only under a directory named
`project`; tidy reports one anywhere else.

A transcript that counts reused work sets `GTI_NATIVE_BORROW_CHECK=0`, because
its counts belong to the earlier borrow checker. `tests/default_checker_rebuild_test.py`
finds these projects and builds each with the default one: again without a
change, after a change, and with an error.
