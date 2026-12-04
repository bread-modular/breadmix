# Working in BreadMix

C11 and bundled LAME: `make` builds everything offline. The design and module rules
are in [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md); testing in
[docs/TESTING.md](docs/TESTING.md).

## Testing a change

Let `make check-plan` decide what to run; do not pick suites by hand.

1. **Name the change.**
   - Uncommitted work in the working tree: `make check-plan`
   - Committed work, a feature branch before it is merged or pushed:
     `make check-plan BASE=main` (the branch's commits and the working tree)
   - Particular files, or one commit: `make check-plan FILES="a b"`
     (`FILES="$(git diff --name-only HEAD~1)"`)

   The plain form tests the working tree only. On a branch with commits not
   in `main` it says so: a clean tree gets `scope: none-yet` and
   `next: make check-plan BASE=main`; a dirty one passes with
   `CHECK PASSED ... for the WORKING TREE ONLY`. Neither covers the branch:
   before merging or pushing it, plan again with `BASE=main`.
2. **Read its `== decision` block**: `scope` (smoke, targeted,
   targeted+browser, full-native, full-native+browser), `why`, `next`, `stop`.
3. **Run the `next:` command exactly as printed.** If it says `next: none`
   (a `FILES` or `SMOKE_LIST` name with characters a command line cannot
   carry exactly), do what it says; never retype a name shown with `?`. It runs the smoke suite and
   what the change selects: its module's tests, the browser tests that load a
   changed page file (`UI=1`, so they cannot be skipped silently), or every
   test program when the change is shared or unknown.
4. **Stop when it ends with `CHECK PASSED`.** That is the testing for a
   routine merge or push too. Do not add `make test`, `make test-ui` or
   `make test-full`; after a `full-native` scope, `make test` only repeats it.
   - `CHECK FAILED`: fix, run the same command again. A test that fails only
     under parallel load: the same command with `JOBS=1`.
   - `CHECK INCOMPLETE`: tests the change needs could not run here (no Node
     or Firefox). It is not a pass; say so, or run it where they are.
   - `CHECK PARTIAL`: `UI=0` left out browser tests the change needs. Not a
     pass and not ready to merge; run `next:` (it has `UI=1`).
   - Go by that last line, not by make's exit status: the script exits 0
     (PASSED, PARTIAL), 1 (FAILED) or 3 (INCOMPLETE), but make turns any
     non-zero status into `make: *** [...] Error N` and exits 2 itself.
5. **Report** the command you ran and its last lines.

## When to do more

Only in these cases, and say which one applies:

- **A release**: the release gate of docs/TESTING.md: `make test-full`,
  `make san`, `make tsan`, with GCC and with Clang.
- **Someone asks** (the user, a reviewer, the task): run the target asked for.
- **Threads, locks, the ring buffers or memory ownership changed**: also
  `make tsan` or `make san`; they find what no amount of `make test` does.
- **A phase of the module map is finished** (docs/ARCHITECTURE.md, section
  14, rule 7): its "done means" gate, `make test`, `make san`, `make tsan`,
  GCC and Clang.
- **A new module or the routing changed** (`tools/test/`): the plan selects
  `tools/test/selftest.sh`; add the module to `route_path` in
  `tools/test/check.sh`.
- **Long takes, kill -9, full disks** are what the change is about:
  `make test-long` (about 15 min, 80 GB of disk).
- **Real sound cards or MIDI devices**: by hand, docs/notes/hardware.md.
