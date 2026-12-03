# Tools

- `hw/`: the runs on real sound cards (phase 4b; results and how to repeat
  them: `docs/notes/hardware.md`). `run.sh` starts `breadmixd` on the cards
  named and stops it again, `hwrun.mjs` (Node 22 or later) drives it over the
  WebSocket with everything muted, records a take and logs every `status`
  message, `wavstat.py` (Python 3 with numpy) looks at the track files.

`make soak` runs the phase 1 soak directly through `breadmixd`.
