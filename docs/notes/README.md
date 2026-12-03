# Phase notes

Each phase may keep its own notes here, in files named after the phase:

- `<phase>-*.md`: design notes, measurements, things the next phase should
  know (`a-alsa-ioctls.md`, `c-rf64-tests.md`, ...).
- `<phase>-interface-requests.md`: changes the phase needs in a file it does
  not own (a frozen shared header, `src/engine/`, the Makefile). Describe
  the file, the change and the reason; do not make the change. Phase h or
  the project owner applies it. See ARCHITECTURE.md, section 14.

A phase edits only its own note files.
