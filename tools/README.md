# Tools

- `hw/`: the runs on real sound cards (phase 4b; results and how to repeat
  them: `docs/notes/hardware.md`). `run.sh` starts `breadmixd` on the cards
  named and stops it again, `hwrun.mjs` (Node 22 or later) drives it over the
  WebSocket with everything muted, records a take and logs every `status`
  message, `wavstat.py` (Python 3 with numpy) looks at the track files.
- `test/`: `make check`, `make smoke` and `make check-plan` (bash, git, make
  only; see `docs/TESTING.md`). `check.sh` finds what changed, routes it to
  tests, builds and runs them; `smoke.list` is the smoke suite;
  `selftest.sh` tests the routing, the decision of `make check-plan` (scope,
  next command, when to stop) and that failures reach the exit status.
  `dist_check.sh` (in the smoke suite) extracts `make dist` outside the
  repository and checks that the daemon loads its own bundled encoder, serves
  its page and, with Node (`dist_export.mjs`), exports a take as MP3 of the
  exact length.

`make soak` runs the phase 1 soak directly through `breadmixd`.
