# BreadMix session format

What a session looks like on disk. Format number: **1**.

Written by: the session module (phase d: `session.json`), the recorder
(phase c: take directories, track files, markers, `take.json`), the
automation module (phase f: `automation.bmal`, `automation.mid`). Read by
those and by playback (phase g).

All multi-byte numbers in binary files are **little-endian**. All text files
are UTF-8 without a byte-order mark. Paths inside files are relative to the
directory that contains the file.

## 1. Layout

```
<session>/                        e.g. ~/BreadMix/Friday rehearsal/
  session.json                    the mixer: strips, values, routing, MIDI mappings, settings
  session.json.bak                the previous session.json (kept on every save)
  takes/
    0001/                         one directory per take, numbered from 0001
      take.json                   what the take contains; written once, at its start
      name.json                   optional display name, saved when renamed
      track-0003.wav              one file per recorded track: track-<track id, 4 digits>.wav
      track-0004.wav
      automation.bmal             automation event log, append-only
      automation.mid              the same as a Standard MIDI File, written at stop
      edits.json                  what was deleted in the take, if anything (section 12)
      mix.json                    changes made to the take's mix afterwards; absent without any
      RECORDING                   marker: present while the take is unfinished
      RECOVERED                   marker: present if the take was repaired after a crash
    0002/
      ...
  cache/                          made by BreadMix from the files above; may be
                                  deleted at any time (section 11)
    peaks/0001/track-0003.p0      min/max pairs of a track file, three resolutions
                          .p1
                          .p2
  exports/                        audio files exported from takes (section 13)
    take-0001-20261204-060312-master/
      take-0001-master.wav
      export.json
```

- A directory is a session if it contains `session.json`.
- The next take gets the highest existing number plus one. So the number of a
  deleted take is used again only if it was the highest. Four digits are a minimum
  width (`10000` follows `9999`).
- A renamed take has a `name.json` with `{"name":"Verse 2"}`. It is written
  atomically and does not replace `take.json` or rename the numbered directory.
  Without a valid name the UI uses the take number.
- Track ids above 9999 simply use more digits (`track-12345.wav`).
- **Deleting a take** (`take.delete`): its directory is renamed to
  `takes/.deleted-<number>-<time>`, `takes/` is synced, and then the files in
  it and the directory are removed. A crash in between leaves no half take.
  What is left over is removed when the session is opened the next time. A
  directory inside a take's directory is not BreadMix's: it is not entered, and
  it and the `.deleted-` directory around it stay.
- Anything else in these directories is ignored and left alone, except that
  deleting a take deletes every file in its directory.

## 2. Durability rules

1. **Small files are replaced atomically** (`bm_fs_write_atomic`): write
   `<name>.tmp`, sync it, rename over `<name>`, sync the directory. A reader
   sees the old content or the new, never a mixture.
2. **A take directory is announced before it receives audio.** Order at take
   start, and who does it:
   - the recorder (`bm_recorder_start`): create the directory; create
     `RECORDING`; write `take.json`; create every track file with its
     header; sync each file, then the take directory, then `takes/`;
   - the automation module (`bm_automation_start`, called next with the same
     take uuid and start time): create `automation.bmal` with its header
     and the key frame at frame 0; sync the file, then the take directory.

   Only then does recording start. A crash between the two steps leaves a
   take with a `RECORDING` marker and no log, which recovery accepts (a take
   without `automation.bmal` has no automation).
3. **While recording**, every 2 seconds (the recorder's flush interval) each
   track file's header is rewritten with the sizes so far and the file is
   synced; the automation log is synced on the same schedule.
4. **At a clean stop**: log closed and synced, track files finalised
   (section 5.3) and synced, and last of all `RECORDING` removed and the
   directory synced. `automation.mid` is written after that, from the
   finished log: it can be made again at any time, so a take without it is
   complete.

5. **A take the recorder had to end early** (the disk ran low, or a write
   failed) is finalised by the recorder itself, at once: every track file
   is cut to the length all of them share and closed as in 4. When the
   control side then stops the take the marker is removed as usual; the
   take is complete, only shorter than what was played (the automation log
   is cut at the same frame). Only if closing
   the files failed as well does the marker stay, and the take is repaired
   the next time the session is opened.

So a take without a `RECORDING` marker is complete and valid, and a take
with one needs the recovery pass of section 8 before it is used.

## 3. `session.json`

One JSON object. The shapes of `tracks`, `buses`, `master` and of a MIDI
mapping are the ones of the `state` and `midi` messages in PROTOCOL.md, so
the server's code for them is shared.

```json
{
  "format": 1,
  "app": "breadmix 0.1.0-phase1",
  "name": "Friday rehearsal",
  "saved_ms": 1796262301000,
  "next_id": 21,
  "settings": {
    "sample_rate": 48000,
    "bit_depth": 24,
    "block_frames": 256,
    "master": {"device": "alsa:Scarlett18i20:0", "in_channels": 0},
    "extra": [{"device": "alsa:UMC1820:0", "in_channels": 0}],
    "out": [0, 1]
  },
  "tracks": [
    {"id": 3, "name": "Kick", "channels": 1,
     "input": {"device": "alsa:Scarlett18i20:0", "channel": 0},
     "gain": -3.5, "pan": 0, "mute": false, "solo": false,
     "arm": true, "to_master": true, "source": "live", "group_id": 9,
     "sends": [{"bus": 1, "level": -60, "pre": false},
               {"bus": 2, "level": -12, "pre": false}],
     "inserts": [{"type": "filter", "bypass": false,
                  "params": [1, 60, 0.7071, 1, 0, 16000, 0.7071, 0]},
                 null, null, null]}
  ],
  "buses": [
    {"id": 1, "name": "Bus 1", "role": "return", "channels": 2,
     "outputs": [{"device": "", "left": 0, "right": 0}],
     "gain": 0, "pan": 0, "mute": false, "solo": false,
     "inserts": [null, null, null, null]},
    {"id": 2, "name": "Cue", "role": "return", "channels": 1,
     "outputs": [{"device": "alsa:Scarlett18i20:0", "left": 2, "right": 2}],
     "gain": 0, "pan": 0, "mute": false, "solo": false,
     "inserts": [null, null, null, null]},
    {"id": 7, "name": "Band", "role": "mix", "channels": 2,
     "outputs": [{"device": "", "left": 0, "right": 0},
                 {"device": "alsa:Scarlett18i20:0", "left": 4, "right": 5}],
     "gain": 0, "pan": 0, "mute": false, "solo": false,
     "inserts": [null, null, null, null]},
    {"id": 9, "name": "Drums", "role": "group", "channels": 2,
     "outputs": [{"device": "", "left": 0, "right": 0}],
     "gain": -2, "pan": 0, "mute": false, "solo": false,
     "inserts": [{"type": "glue", "bypass": false, "params": [-10, 0, 5, 6, 0, 40, 100, 20, 0],
                  "sidechain": {"on": true, "track": 3}},
                 null, null, null]}
  ],
  "master": {"gain": 0, "mute": false,
             "outputs": [{"device": "alsa:Scarlett18i20:0", "left": 6, "right": 7}],
             "inserts": [null, null, null,
                         {"type": "limiter", "bypass": false, "params": [0, -1, 100, 1, 1.5]}]},
  "midi": {
    "mappings": [
      {"port": "alsa:nanoKONTROL2:0", "channel": 0, "cc": 0, "t": "track", "id": 3, "p": "gain"},
      {"port": "alsa:nanoKONTROL2:0", "channel": 0, "cc": 16, "t": "track", "id": 3, "p": "send", "bus": 2}
    ]
  }
}
```

Member by member (`bm_model.h` holds the same data):

| Member | Meaning |
|---|---|
| `format` | 1. A reader refuses a larger number (`BM_ERR_FORMAT`). |
| `app` | who wrote it; information only |
| `name` | display name; by default the directory's name |
| `saved_ms` | wall clock of the save, milliseconds since 1970 UTC |
| `next_id` | the id the next new track or bus gets. Ids are never reused, so that take files and automation of a deleted track can never be taken for a new one. |
| `settings.sample_rate` | of the session: recording and playback run at this rate |
| `settings.bit_depth` | of recorded files: 16 or 24 |
| `settings.block_frames` | engine block size |
| `settings.master`, `extra` | clock-master device and further input devices; `device` `""` = backend default, `in_channels` 0 = all |
| `settings.out` | output channels of the master device for master left, right |
| `tracks[]`, `buses[]` | in display order; members as in PROTOCOL.md 4.2. Sends and mappings name a bus by its **id**. |
| `buses[].role` | `"return"` (a send bus, fed by sends), `"mix"` (a mix bus, fed by the main outputs of the tracks whose `group_id` names it) or `"group"` (ARCHITECTURE.md 5.3); absent = `"return"`, as in files written before groups. Anything else: the file is damaged. |
| `buses[].channels` | the width of a bus or group: `1` (mono) or `2` (stereo); absent = `2`, as in files written before widths. Anything else: the file is damaged. |
| `buses[].outputs` | where it plays (ARCHITECTURE.md 5.4): up to 4 entries. `device` `""` or absent = into the master, at most once; otherwise a direct out on outputs `left` and `right` (from 0, any two) of that sound card. `right` absent = the output after `left`; `channel` is read for `left` (below). `[]` = it plays nowhere. Absent = the master alone. Not an array, an entry that is no object, more than 4, the master twice, or a channel that is no whole number from 0 to 65534: the file is damaged. |
| `buses[].output` | as files were written before a bus could have several outputs: one, `{"device", "channel"}`, `channel` and `channel + 1`. Read when there is no `outputs`; never written. |
| `master.outputs` | the master's further outputs, besides `settings.out`: up to 3 direct outs as in `buses[].outputs`, each with a `device`. Absent = none. |
| `tracks[].group_id` | id of the group or mix bus the track's main output feeds; `0` or absent = the master. A track names it, so membership does not depend on the order of `tracks`. |
| `inserts` | of every track, bus (a group too) and the master: the effects in its insert slots, slot 0 first; `null` = empty. `type` names the effect (`bm_fx.h`, PROTOCOL.md 4.1 `fx`), `bypass` whether it is switched out, `params` its parameter values in the effect's order, `sidechain` its external side-chain (PROTOCOL.md 4.2, 5.9): `on` and the keying track's `track` id; written only for an effect that has one, when it is not off with no track. Written through the last occupied position, with a minimum of four entries. Earlier holes stay `null`. |
| `midi.mappings[]` | as in PROTOCOL.md 4.5 |

Rules:

- Levels in dB, −60 = off. Values outside a parameter's range are clamped on
  load. Unknown members are ignored and (in v1) not preserved on the next
  save. A missing member takes its default (`bm_model_init`,
  `bm_model_add_track`).
- **Slots are not stored.** On load, tracks get slots 0, 1, 2, ... in file
  order, and so do buses; a send's or mapping's bus id is translated to that
  bus's slot (`bm_send_model` and `bm_midi_mapping.index` are indexed by
  slot in memory).
- A track whose `input.device` is not open keeps its setting and is silent.
  So does an output of a bus or the master whose `device` is not the card
  the engine plays on, or the side of it whose channel that card does not
  have: it is not moved to the master.
- Widths and outputs did not change `format`: a reader from before them
  loads every bus as stereo on the master, and does not keep `channels` and
  `outputs` when it saves. A reader from before the lists of outputs (one
  `output`) loads a bus written with `outputs` on the master, and the
  master without its further outputs.
- Mix buses did not change `format` either, but a reader from before them
  does not know the role `"mix"` and refuses a file that has such a bus
  (the role "is neither"). A session without a mix bus opens there as
  before.
- No `sends` entry names a mix bus, as none names a group; one that does
  is left out with a warning, like a MIDI mapping of such a send.
- Groups are buses: they take a slot of `buses` and an id like any strip.
  No `sends` entry names a group; one that does (an edited file) is left out
  with a warning, and so is a MIDI mapping of a send to a group. A `group_id`
  that names no group (gone, or an ordinary bus) is left out with a
  warning: the track feeds the master.
- Groups did not change `format`: a reader from before groups loads such a
  session with every group as an ordinary bus that nothing feeds and every
  member on the master, and does not keep `role` and `group_id` when it saves.
- **Inserts.** A strip without `inserts` (every session written before
  there were effects) has all its slots empty; so has a slot that is `null`
  or whose `type` is `""`, and the slots after a shorter array. An effect
  this BreadMix does not have leaves its slot empty, with a warning in the
  log; the rest of the session opens. A missing `bypass` is `false`.
  Missing `params` (at the end, or all) take the effect's defaults
  (`{"type": "compressor"}` alone is the Compressor as it is put in a
  slot: switched in, fully wet, every setting at its default); extra
  ones are left out, with a warning; values beyond a parameter's range are
  clamped, and those of kind `bool` and `enum` are rounded to a whole
  number. The session is not opened (`BM_ERR_FORMAT`, like any malformed
  `session.json`) when `inserts` is not an array, has more than 32
  entries, the session has more than 128 occupied positions beyond the
  first four of its strips, an entry is neither `null` nor an object, `type` is missing or
  not a string, `bypass` is not a boolean, or `params` is not an array, has
  more than 32 entries (`BM_FX_MAX_PARAMS`) or holds something other than
  numbers, whether the effect is known or not. Adding `inserts` did not
  change `format` (section 10). This release still reads four-slot sessions;
  a release with the old four-slot parser cannot open a session that uses
  later positions.
- **Side-chains.** A missing `sidechain`, `on` or `track` is off, `0`
  (none). `sidechain` that is not an object, `on` that is not a boolean or
  `track` that is not a whole number 0 .. 2147483647 is damage
  (`BM_ERR_FORMAT`). A `track` that names no track of the session is kept:
  the slot is keyed by silence, as after the track was removed, and
  `next_id` is raised past it so that no new strip takes that id. An effect without a
  side-chain input ignores it with a warning. The session format is unchanged.
  Older versions that only support bus and master sidechains ignore track sidechains.
- On save, the existing `session.json` is first copied to
  `session.json.bak`, then the new one replaces it atomically.

## 4. `take.json`

Written once by the recorder when the take starts and never changed (so the
recorder needs to write JSON but never to read it: it uses its own small
writer and escapes strings per RFC 8259).

```json
{
  "format": 1,
  "app": "breadmix 0.1.0-phase1",
  "take": 4,
  "uuid": "6f1c2a9e0b7d4c53a1e08f44d2b9c761",
  "start_ms": 1796259301000,
  "sample_rate": 48000,
  "bit_depth": 24,
  "tracks": [
    {"id": 3, "name": "Kick", "channels": 1, "file": "track-0003.wav"},
    {"id": 4, "name": "Overheads", "channels": 2, "file": "track-0004.wav"}
  ]
}
```

- `uuid`: 32 lower-case hex digits; the same 16 bytes are in every track
  file's `bmix` chunk and in the automation log's header.
- `tracks` is in take channel order (ascending slot at record time); `name`
  is the track's name when the take started.
- **The take's length is not stored here.** It is the frame count of its
  track files, which are all equal once the take is complete or repaired.

## 5. Track files

One file per recorded track: PCM, interleaved, little-endian, 16 or 24 bits,
1 or 2 channels, at the session's sample rate. 24-bit samples are 3 bytes
(packed). Float to integer conversion is `bm_float_to_s24` /
`bm_float_to_s16` (`bm_types.h`); no dither is applied (24-bit input from a
card passes through unchanged).

The file is a WAV file that can grow into an RF64 file (EBU Tech 3306)
without moving a byte of audio.

### 5.1 Header: always 128 bytes

| Offset | Size | Content |
|---|---|---|
| 0 | 4 | `"RIFF"`, or `"RF64"` once large |
| 4 | 4 | u32 RIFF size = file size − 8; `0xFFFFFFFF` when RF64 |
| 8 | 4 | `"WAVE"` |
| 12 | 4 | `"JUNK"`, or `"ds64"` when RF64 |
| 16 | 4 | u32 = 28 (size of the chunk body) |
| 20 | 8 | u64 RIFF size (64-bit). Zero while the chunk is `JUNK`. |
| 28 | 8 | u64 data size in bytes. Zero while `JUNK`. |
| 36 | 8 | u64 sample count = frames. Zero while `JUNK`. |
| 44 | 4 | u32 table length = 0 |
| 48 | 4 | `"fmt "` |
| 52 | 4 | u32 = 16 |
| 56 | 2 | u16 format tag = 1 (PCM) |
| 58 | 2 | u16 channels (1 or 2) |
| 60 | 4 | u32 sample rate |
| 64 | 4 | u32 byte rate = sample rate × block align |
| 68 | 2 | u16 block align = channels × bits ÷ 8 |
| 70 | 2 | u16 bits per sample (16 or 24) |
| 72 | 4 | `"bmix"` (private chunk; other programs skip it) |
| 76 | 4 | u32 = 40 |
| 80 | 4 | u32 bmix version = 1 |
| 84 | 4 | u32 track id |
| 88 | 16 | take uuid |
| 104 | 8 | i64 take start, wall clock, ms since 1970 UTC |
| 112 | 4 | u32 flags = 0 |
| 116 | 4 | u32 reserved = 0 |
| 120 | 4 | `"data"` |
| 124 | 4 | u32 data size in bytes; `0xFFFFFFFF` when RF64 |
| 128 | … | the samples |

Frame *n* of the take starts at byte `128 + n × block_align`: always.

### 5.2 WAV or RF64

Let `data_size` be the number of audio bytes and `riff_size = 120 +
data_size` (plus 1 if `data_size` is odd, for the pad byte of 5.3).

- While `riff_size ≤ 0xFFFFFFFF` the file is plain WAV: `"RIFF"` with the
  real 32-bit sizes at offsets 4 and 124, and a `"JUNK"` chunk of zeros.
- From the first header write at which `riff_size > 0xFFFFFFFF` it is RF64:
  `"RF64"`, `0xFFFFFFFF` at offsets 4 and 124, `"ds64"` with the three
  64-bit numbers. It is never switched back.

Sizes for orientation: a 24-bit 48 kHz mono file reaches 4 GiB after 8 h
17 min, a stereo one after 4 h 8 min.

### 5.3 Header updates and the end of the file

- The header is rewritten in place (`bm_file_pwrite` at offset 0, all 128
  bytes at once) at every flush and at close, always describing all
  complete frames written so far.
- RIFF chunks have even length. At close, and after a repair, one zero byte
  follows the audio if `data_size` is odd (24-bit mono with an odd frame
  count); it is counted in the RIFF size, not in the data size. During
  recording that byte is not there yet, which is harmless: the take still
  has its `RECORDING` marker.
- All track files of a complete take have the same number of frames.
- A long run of silence that the recorder inserts (blocks the disk was too
  slow for, or the padding at a stop) is not written but made by extending
  the file, so on most file systems it is a hole: it reads as zeros and
  takes no room on the disk. Nothing about the layout changes.

### 5.4 Reading

A reader (`bm_rf64_open`) accepts exactly this layout: the three chunks in
this order at these offsets, either `RIFF`/`JUNK` or `RF64`/`ds64`. It takes
the frame count from the header when the take is complete. Importing foreign
WAV files is not part of v1.

## 6. Automation log: `automation.bmal`

A header followed by fixed-size records, append-only.

### 6.1 Header: 64 bytes

| Offset | Size | Content |
|---|---|---|
| 0 | 4 | `"BMAL"` |
| 4 | 4 | u32 format = 1 |
| 8 | 4 | u32 header size = 64 |
| 12 | 4 | u32 record size = 24 |
| 16 | 4 | u32 sample rate |
| 20 | 4 | u32 key frame interval in frames (60 s × sample rate) |
| 24 | 16 | take uuid |
| 40 | 8 | i64 take start, wall clock, ms since 1970 UTC |
| 48 | 16 | reserved, zero |

A reader uses the header size and record size from the file, so later
formats can extend both.

### 6.2 Record: 24 bytes

| Offset | Size | Content |
|---|---|---|
| 0 | 8 | u64 take frame at which the change took effect |
| 8 | 4 | u32 strip id (track or bus id; 0 for the master) |
| 12 | 1 | u8 strip kind: 0 track, 1 bus, 2 master |
| 13 | 1 | u8 parameter: 0 gain, 1 pan, 2 mute, 3 solo, 4 send (the numbers of `bm_param`) |
| 14 | 1 | u8 flags: bit 7 always 1 (valid record); bit 0 = key frame |
| 15 | 1 | u8 reserved = 0 |
| 16 | 4 | f32 value: dB for gain and send, −1..1 for pan, 0.0 / 1.0 for mute and solo |
| 20 | 4 | u32 bus id for a send, else 0 |

This is `bm_auto_event` (`bm_automation.h`).

Rules:

- Records are in non-decreasing frame order.
- **Key frames.** At frame 0, and then every key frame interval, the writer
  emits the current value of *every* automatable parameter of every strip
  that existed at take start, each flagged as key frame, all with the same
  frame number. To find the state at frame *F* a reader goes to the last key
  frame group at or before *F* and applies the records up to *F*. Because
  records are fixed-size and ordered, the group is found by binary search.
  At a clean stop the groups stand at every interval up to the end of the
  take. A crash may leave the last ones out, and a reader must not count on
  them: it takes the last *complete* group at or before *F*. A group is
  complete when it has as many records as the one at frame 0; only the last
  one in the file can be cut short, and recovery removes it.
- **Frame 0.** The key frame at frame 0 is written before the recording
  starts. Faders that moved in the meantime are in ordinary records at
  frame 0 behind it. The state at frame 0 is therefore the key frame *and*
  the records at frame 0, like at any other frame.
- Only changes made while recording are logged, as they are applied by the
  realtime thread (PROTOCOL sources `ui`, `midi`); replayed automation is
  not logged. Every change is one record: several moves of one fader
  within a block are several records with the same frame, the last one
  counts.
- A change that repeats the value a parameter has is not a change.
- **Overload.** When the writer cannot keep up, changes are dropped and
  counted (`queues.automation_dropped`, a notice at the end of the take).
  The newest value of every parameter concerned is logged as soon as there
  is room, stamped with the frame at that moment.
- Strips are named by id. An event for a strip that no longer exists is
  skipped on replay.
- A record whose flags byte has bit 7 clear is not a record: the file ends
  before it (section 8).

## 7. MIDI export: `automation.mid`

Written when a take stops, from the log. It is a convenience for other
programs; BreadMix itself never reads it.

- Standard MIDI File, format 1, division 960 ticks per quarter note.
- Track 0: tempo 120 BPM (`FF 51 03 07 A1 20`), time signature 4/4, a text
  event `BreadMix take <n>`. With that tempo one second is 1920 ticks:
  `tick = round(frame × 1920 ÷ sample_rate)`.
- Then one MIDI track per strip that has events, in the order tracks, buses,
  master, each with a track name event (`FF 03`) carrying the strip's name.
  All events are on MIDI channel 1.
- **The table below holds for every parameter, whether it has a MIDI
  mapping or not.** The controller a fader was moved with (or that it was
  moved with the mouse) does not appear in the file: the controllers are
  always the ones of the table, each strip on its own MIDI track.
- To line up with the audio, import the file at the start of the take in a
  project at 120 BPM (or let the program take the tempo from the file). The
  error is at most half a tick, 0.26 ms.
- Names and the order of the buses are not in the log (it holds ids). They
  come from the session model given to `bm_automation_export_mid`: at stop
  that is the model the take was recorded with. A strip the model no longer
  has is named `track <id>` / `bus <id>`; a send to a bus the model no
  longer has is left out.

| Parameter | Controller | Value |
|---|---|---|
| gain | CC 7 | `bm_db_to_cc(dB)`: the fader taper, 0 = off, 127 = +12 dB |
| pan | CC 10 | `round((pan + 1) × 63.5)`, 64 = centre |
| mute | CC 12 | 0 / 127 |
| solo | CC 13 | 0 / 127 |
| send to the *k*-th bus (k from 0, session order) | CC 20 + k | as gain |

- The key frame at frame 0 is exported (the starting values); later key
  frames are not. Consecutive events that give the same 7-bit value are
  written once.
- Values are 7 bits, so the export is coarser than the log.

### 7.1 Changes to the mix: `mix.json`

```json
{
  "format": 1,
  "edits": [
    {"t":"track","id":3,"p":"mute","v":1},
    {"t":"track","id":3,"p":"send","bus":2,"v":-12},
    {"t":"master","p":"gain","v":-3.5}
  ]
}
```

What the user changed in the mix of the take after the recording
(`include/breadmix/bm_take_mix.h`). An edit is one value of one parameter
for the whole take, in place of what `automation.bmal` says; the log itself
is never changed. Strips and parameters are named as in PROTOCOL.md 4.3;
only parameters of the log occur (`gain`, `pan`, `mute`, `solo`, `send`).
Written atomically; removed when the last edit is taken back. Entries that
make no sense, or whose strip is no longer in the session, are passed over;
a file that cannot be read is reported and the take plays as recorded.
Nothing else depends on this file: without it the take is complete.

## 8. Recovery

When a session is opened, every take directory is checked
(`bm_recover_session`). A take **with** a `RECORDING` marker was cut short
and is repaired as follows (`bm_recover_take`); a take without it is not
touched.

1. For every `track-*.wav` in the directory: read the first 128 bytes. If
   they are not a header as in 5.1 (wrong magic, impossible `fmt`), the file
   is noted as unreadable and takes no further part. Otherwise
   `frames = floor((file_size − 128) ÷ block_align)`. The header's own size
   fields are ignored: they are up to one flush interval old.
2. `L` = the smallest `frames` over the readable files. (After a crash the
   files differ by at most what was written between two syncs.)
3. For every readable file: cut it to `128 + L × block_align` bytes, append
   the pad byte if needed, rewrite the header for `L` frames (as RF64 if
   5.2 says so), sync.
4. `automation.bmal`, if present and its header is valid: cut the file to
   `64 + 24 × floor((size − 64) ÷ 24)` bytes; then, scanning from the end,
   drop every record that is not valid (flags bit 7 clear), whose frame is
   `≥ L`, or whose frame is smaller than its predecessor's; then, scanning
   from the start, cut at the first record that is not valid or whose frame
   is smaller than its predecessor's (a power cut can leave a hole of zeros
   between records that did reach the disk). If a record was not valid, the
   last one kept is dropped too when it lies across a 4096 byte boundary of
   the file with only zeros behind it (its first half was written, the rest
   was not). A last key frame with fewer records than the one at frame 0 is
   dropped. Cut the file there and sync. If the header is not valid the log is renamed
   `automation.bmal.damaged` and the take has no automation.
5. Write `RECOVERED` (atomically): a short text file, for people:

   ```
   breadmix recovery
   take_frames=13824000
   seconds=288.000
   files_repaired=16
   files_unreadable=0
   automation_records=1042
   recovered_ms=1796262301000
   ```

6. Sync the directory, remove `RECORDING`, sync the directory again.

The pass can be interrupted and run again at any point: every step either
has no effect when repeated or is completed by repeating it. A take that
ends up with `L = 0` or with no readable track file is left in place (empty
but valid) and reported.

`automation.mid` is not written by recovery; `take.export_midi` (PROTOCOL
5.4, `bm_automation_export_mid`) makes it for a repaired take afterwards. The log holds ids, not names, so
an export made later takes the strips' names and the order of the buses
from the session as it is at that time (section 8).

What is lost in a crash: the audio after the last sync (at most the flush
interval of 2 s plus what was still in the recorder's ring), cut to a
common length. Nothing before it.

## 9. Markers

| File | Written | Removed | Meaning |
|---|---|---|---|
| `RECORDING` | by the recorder, before the first audio; content: the take's uuid and start time as text | by a clean stop, or by recovery | the take is unfinished: do not play, repair first |
| `RECOVERED` | by recovery | never (by BreadMix) | the take's end was lost; shown in the take list |

Both are plain text and their content is informational: only their presence
matters.

## 10. Versions

`format` in `session.json` and `take.json`, the format field of
`automation.bmal` and the `bmix` version in track files are each 1. A reader
that meets a larger number refuses that file with `BM_ERR_FORMAT` and a clear
message rather than guessing. Additions that old readers can ignore (new
JSON members, bytes in reserved fields) do not change the number.

## 11. Peak cache: `cache/peaks/<take>/track-<id>.p0 .p1 .p2`

Min/max pairs of every track file for the arrangement view (PROTOCOL.md 9).
A cache and nothing else: every byte can be computed from the track file,
nobody but the arrangement module (`src/arrange/`) reads or writes it, and it
can be deleted at any time, also while a session is open. It is kept outside
`takes/` so that nothing about it touches a take directory. Directories are
`cache/peaks/<take number, 4 digits>`, files `track-<track id, 4 digits>`.

The three levels hold one **bin** per 256 (`.p0`), 4096 (`.p1`) and 65536
(`.p2`) frames. A bin is, per channel, i16 min and i16 max (little-endian);
24-bit samples are divided by 256, the min rounded down, the max rounded up.
Bin *b* of a level covers frames `b·2^s .. (b+1)·2^s − 1` of the take,
`s` = 8, 12, 16. It starts at byte `64 + b × 4 × channels`. The last bin of a
finished take may cover fewer frames. All levels together are about 0.56 % of
the audio at 24 bits.

Header, 64 bytes, the same in every file:

| Offset | Size | Content |
|---|---|---|
| 0 | 4 | `"BMPK"` |
| 4 | 4 | u32 format = 1 |
| 8 | 4 | u32 header size = 64 |
| 12 | 4 | u32 `s` of this file |
| 16 | 4 | u32 channels |
| 20 | 4 | u32 flags: bit 0 = complete |
| 24 | 8 | u64 frames of the take (0 while not complete) |
| 32 | 4 | u32 track id |
| 36 | 4 | u32 sample rate |
| 40 | 16 | take uuid |
| 56 | 8 | 0 |

Rules:

- **While a take is recorded** a thread of its own reads the track files as
  they grow, up to what the recorder has handed to the OS, and appends
  finished bins. It is not synced. The recorder takes no part in it.
- **When the take ends** the rest is read, the partial bins are written, the
  three files synced, then their headers written with `complete` and the
  length, and synced.
- **A cache is believed** only if all three files have the header above with
  `complete` set, the track file's id, uuid, rate, channels and length, and
  exactly the size that length gives. Anything else (missing, left
  incomplete by a crash, belonging to another length after a repair, damaged
  in length) is replaced by building it again from the track file. That
  happens in the background when the session is open, newest take first, not
  while a take is recorded.
- **When a take is deleted** while its session is open its cache files go too.
- **When it cannot be written** (or less than 256 MiB are free on its volume:
  the cache gives way long before the recorder's reserve is reached) the
  track has no waveform; the recording goes on. It is tried again when the
  take has ended, at the next change of the list of takes and when the
  session is opened the next time.

## 12. `edits.json`: what was deleted in a take

Written by `bm_app` (`take.cut`, `take.undo`, `take.redo`), atomically, into the
take's directory; read by playback and the arrangement view. A take without it
is whole. The track files are never changed by it.

```json
{
  "format": 1,
  "applied": 1,
  "cuts": [
    {"from": 480000, "to": 960000, "tracks": [3, 4]},
    {"from": 0, "to": 13824000, "tracks": [4]}
  ]
}
```

- `cuts`: every deletion, oldest first, at most 4096. Take frames `from` ..
  `to − 1` of the tracks with these ids are gone.
- `applied`: the first `applied` cuts hold; those behind them were undone and can
  be redone. A new cut takes their place.
- Cuts may overlap. What is missing from a track is the union of those that hold.
- A file that is damaged or of a newer `format` counts as no cuts: the take plays
  as it was recorded, with a `notice`, and is not edited (`format`), so the file
  is not overwritten.

## 13. `exports/`: audio exported from takes

Written by the export (`src/export/`, PROTOCOL.md 10); nothing else reads
it, and nothing in a take depends on it. Each export is a directory
`take-<take, 4 digits>-<UTC yyyymmdd-hhmmss>-<master|stems|track>`
(`-2`, `-3`, ... when that name exists):

```
take-0001-20261204-060312-stems/
  take-0001-master.wav            with "master": true only
  take-0001-track-03-Kick.wav     take-<take>-track-<id, 2+ digits>[-<name>].<wav|mp3>
  take-0001-track-04.wav          (a track without a name, or one no longer in the mixer)
  export.json
```

- **Atomic.** The directory is written as `exports/.<name>.part/`; its files
  are synced, `export.json` is written, and the directory is renamed to
  `<name>` and `exports/` synced. A directory whose name starts with a dot
  is unfinished: what a crash left is removed when the next export starts.
  A failed or cancelled export leaves nothing.
- **WAV files** have the 128-byte header of section 5.1 (2 channels, the
  take's rate, 16 or 24 bit) with a `bmix` chunk of zeros, and become RF64
  past 4 GiB like a track file. **MP3 files** have no ID3 tag; their first
  frame is LAME's Info tag.
- **`export.json`**, for a person who finds the directory:

```json
{"format_version":1,"take":1,"what":"stems","from":0,"to":96000,
 "take_sample_rate":48000,"format":"wav","bits":24,"sample_rate":48000,
 "created_ms":1796259301000,
 "files":[{"name":"take-0001-track-03-Kick.wav","kind":"track","track":3,
           "bytes":576128,"clipped":0,"peak":0.5}]}
```

  For MP3, `kbps` instead of `bits`, and `sample_rate` is the file's.
- Exports stay until they are deleted (from the page, or by hand: the
  daemon keeps no record of them on the disk besides these directories).

