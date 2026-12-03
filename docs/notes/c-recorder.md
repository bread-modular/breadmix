# Phase c: recorder, RF64, recovery — notes

What was built, why some things are the way they are, and what was measured.
The contracts are in `bm_recorder.h`, `bm_rf64.h`, ARCHITECTURE.md 11.1/11.2
and SESSION_FORMAT.md; this file is the commentary.

## Files

| File | What |
|---|---|
| `src/recorder/rf64.c` | header build/parse, buffered writer, reader, repair |
| `src/recorder/recorder.c` | realtime side, disk thread, take start/stop, `take.json`, disk space |
| `src/recorder/recover.c` | `bm_recover_take`, `bm_recover_session` |
| `tests/test_rf64.c` | RF64 unit tests |
| `tests/test_recorder.c` | recorder tests (fed by hand, and through the engine) |
| `tests/test_recorder_long.c` | the 8 h take (`BM_TEST_LONG=1`) |
| `tests/test_recover.c` | recovery, deterministic |
| `tests/os/posix/test_recover_crash.c` | fork, `kill -9`, recover, verify |
| `tests/test_recorder_util.h`, `test_recorder_engine.h` | independent WAV/RF64 reader, counter expectations, engine fixture |

## Decisions

**RIFF first, RF64 in place.** The task text for this phase said "files
start as RF64"; SESSION_FORMAT.md 5.2 and ARCHITECTURE.md 17.8 say a file
starts as RIFF/WAVE with a `JUNK` chunk exactly where `ds64` goes and becomes
RF64 at the first header write past 4 GiB. The documents are the contract
the playback phase reads, so that is what is implemented. The intent is met
either way: the 28 bytes are reserved from the first byte, nothing moves
when a file passes 4 GiB, all sizes are 64-bit internally. Note the exact
line: a mono 24-bit file of 1 431 655 725 frames has odd data, and its pad
byte makes the RIFF size exactly 2^32, so it is already RF64; one frame
less is the largest plain WAV.

**Every write has an explicit offset** (`bm_file_pwrite`), computed from the
frames known to be in the file. A write torn by `ENOSPC`, or cut by
`SIGKILL`, leaves bytes after the known end; nothing later depends on the
file position, and closing truncates.

**Silence is an extension, not a write**, when it is longer than the buffer
(1 MiB). A disk that fell behind gets no extra work for the gap, and the
4 GiB tests can make 5 GiB files in milliseconds through the production
code path. The file's size grows at once (recovery measures by size).

**Flush = drain all, then header + sync each.** Syncing file after file
while later files still hold a whole interval in memory made a kill during
the syncs cost up to interval + sync time on the common length. Draining
all first removed that. In addition the samples go to the OS four times per
interval without a sync. Measured over 600 kills at a 100 ms interval on
ext4: worst loss 237 ms before both changes, 43 ms after.

**Errors end the take in the disk thread**, not at stop. The moment a write
fails, or the free space falls under the reserve, every file is cut to the
common length and closed as a valid file; the marker stays until the
control side calls `bm_recorder_stop`. If the daemon dies in between, the
recovery pass finds finished files and has nothing to cut. Only when closing
fails as well (a disk that takes no writes at all) does the marker stay
after stop.

**The reserve** (64 MiB + 10 s of the take) is larger than anything the
recorder can still have in memory when the watch runs: the writers' buffers
(at most 1 MiB per file, at most one flush interval of audio) are added to
the comparison explicitly. Faster than real time the watch also runs every
reserve/4 bytes written.

**The ring is allocated at create for `max_channels`**, as the phase 1
header said, and used in full. `bm_app` passes 0 = 128 channels, which is
128 MiB of resident memory and gives a 16-track take over 40 s of cover.
If that is too much memory for some machine, `bm_app` can pass the
session's real channel count.

**No preallocation.** `bm_platform.h` has no `fallocate` and none was
added: with the 1 MiB chunks and a sync every 2 s ext4 kept the 16 files of
the long take in large extents, and `FALLOC_FL_KEEP_SIZE` would have made
the free-space accounting and the recovery-by-size rule harder to reason
about. On a spinning disk with 32+ tracks it may be worth doing; it would be
a platform call plus a few lines in `bm_rf64_drain`.

**Recovery follows SESSION_FORMAT.md 8 literally**, including RF64 "if 5.2
says so" (a repaired file under 4 GiB is plain WAV again) and the
automation log rules, although the log belongs to phase f: the pass must
cut it at the same frame. It reads the log's header and record size as
fixed (64, 24) for format 1 and renames anything else to
`automation.bmal.damaged`.

## What a crash can cost

- `kill -9` of the daemon: the frames not yet handed to the OS. At most a
  quarter of the flush interval plus the 20 ms poll plus the time one sync
  round takes.
- Power cut: the frames not yet synced. At most the flush interval plus the
  time one sync round takes (plus what the disk itself lies about).
- In both cases the take is cut to the shortest file, so the tracks stay
  aligned.

## Measurements (development machine, HOST.md; NVMe, ext4)

`make test-long`, 2026-12-03, final run (the commit after the last code
change), with other builds running on the machine:

- **Long take.** 30 000 s (8 h 20 min) × 16 tracks (14 mono + 2 stereo, 18
  channels), 48 kHz / 24 bit, through dummy backend (fast, counter signal)
  → engine → recorder, flush interval 2 s, block 256. 1 440 000 000 frames
  per track, 77.76 GB written in 115 s: 675 MB/s, 260 × real time (real
  time needs 2.59 MB/s; earlier runs: 607 and 767 MB/s). Ring peak 50 %
  (that is the throttle's set point), 0 dropped blocks. All 16 files past
  4 GiB and RF64. Read back with the independent reader in 37 s:
  25 920 000 000 samples, all exact. Files removed afterwards.
- **Crash.** 600 kills at a 100 ms flush interval (134 during take start,
  292 while recording, 169 during stop, 5 after a clean stop), the recovery
  pass itself killed 206 times: 524 takes recovered, every one valid,
  tracks equal, 444.6 million samples exact. Loss: mean 15.3 ms, worst
  200.9 ms. That worst case is longer than the 100 ms interval: the run
  came straight after the 77 GB take, with the kernel still writing it
  back, and one slow `fdatasync` keeps the disk thread for its whole
  length. The test allows interval + 250 ms for that reason. (Quiet
  machine, 160 kills: worst 43 ms.) 48 kills at the real 2 s interval:
  mean 149 ms, worst 482 ms, 159.9 million samples exact.
- **Real full disk** (32 MiB tmpfs in a user namespace): low-space stop with
  an 8 MiB reserve left 6.7 MiB free and never saw an error; without a
  reserve the take hit `ENOSPC` and was valid up to its common length.
- A sparse 5.18 GB stereo file from `bm_rf64` was also given to `ffprobe`
  and `ffmpeg` (not part of the test suite): format, duration and the audio
  past 4 GiB were read correctly.

## Not done / not verified

- No real sound card: everything is the dummy backend.
- No real power cut. The crash test kills processes; what survives a power
  cut also depends on the file system and the drive honouring `fdatasync`.
  On a RAM disk a sync is free, so `BM_TEST_TMPDIR` should point at a real
  disk for the crash test (`make test-long` does that).
- No spinning disk, no USB stick, no network file system. Throughput
  headroom is a number for this NVMe drive only.
- macOS and Windows: the code is portable C11 above `bm_platform.h`; the
  crash test is POSIX only; nothing was built there.
- `bm_app` does not stop the transport by itself when the recorder reports
  an error (see `c-interface-requests.md`): until phase h does that, the
  files are safe but the transport keeps running and the engine counts
  refused blocks.
