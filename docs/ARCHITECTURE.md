# BreadMix architecture

BreadMix is a multi-track audio recorder and live mixer with MIDI automation:
a C daemon (`breadmixd`) and a web page it serves on `127.0.0.1`
(or, with `--bind`, to the network).

This document was the contract between the phases that built it. Phase 1
contained the shared interfaces, the lock-free primitives, a dummy backend,
the realtime engine glue and stubs for everything else; the later phases
replaced the stubs. All of them are done, and no stub is left. What is planned
is in [ROADMAP.md](ROADMAP.md). Read section 14 ("Module map") before touching
a file.

Companion documents: [PROTOCOL.md](PROTOCOL.md) (HTTP and WebSocket),
[SESSION_FORMAT.md](SESSION_FORMAT.md) (files on disk),
[UI_STYLE.md](UI_STYLE.md) (look of the web page), [HOST.md](HOST.md) (the
development machine).

## 1. What v1 does

- **Tracks.** Each track takes one sound card input (mono) or two adjacent
  inputs (stereo) and has a fader, pan, mute, solo, an arm switch and one send
  per bus.
- **Buses.** Sends feed virtual buses (2 by default, up to 8), stereo or
  mono; send *k* of every track feeds bus *k*. Buses have a fader, balance
  (a mono bus: pan), mute and solo and a list of **outputs**, up to 4: the
  one **master** (the only one to begin with) and **direct outs**, straight
  to any two outputs of the clock-master card (section 5.4). The master
  goes to two outputs of that card and to further ones of its own.
- **Mix buses.** A bus is a *send bus* (as above) or a *mix bus*: nothing
  sends to it, and tracks choose it as the place their main output goes in
  place of the master (section 5.3).
- **Groups.** A group is a bus with the role *group*: nothing sends to it,
  and the tracks that are its members send it their main output in place of
  the master (section 5.3). Flat (no group in a group), membership by track
  id, sharing the 8 bus slots.
- **Live mode.** The inputs are heard through the mixer in real time.
- **Several sound cards for input.** One card is the clock master and drives
  the outputs. Every other card's input goes through our drift-correcting
  resampler so all tracks share one sample timeline.
- **MIDI.** Any fader or send level can be bound to a MIDI controller with
  "learn". Mappings are saved with the session. With automation replay off,
  controllers move nothing while no take is selected (LIVE).
- **Recording.** Armed tracks only, pre-fader (the dry input), one file per
  track, 48 kHz / 24-bit by default, hours long. Fader, pan, send, mute and
  solo moves are recorded alongside, stamped with the same 64-bit sample
  counter as the audio.
- **Playback.** Play, stop and seek of a recorded take through the same
  mixer, with the automation replayed into the mixer and the controls left
  alone. With a take selected the tracks are that take, with none their
  live inputs. No overdubbing: the transport is
  either recording or playing, never both.
- **Insert effects**: every strip has a grow-on-demand chain with a fixed
  block-processing interface (section 12), not automated.

## 2. Hard rules

1. **C11 core, no external build dependencies beyond the system toolchain.**
   The export module links the bundled LAME encoder. The OS adapters use system
   libraries and frameworks. The macOS microphone consent adapter is the
   small Objective-C exception. WAV/RF64, MIDI files, MIDI parsing, the
   resampler, HTTP, WebSocket (with SHA-1 and base64) and JSON are ours.
2. **The portable code never touches the OS.** Everything outside `src/os/`
   reaches the OS only through three interfaces: `bm_platform.h` (threads,
   time, files, sockets), `bm_audio_backend.h` and `bm_midi_backend.h`.
   `make lint` (part of `make test`) fails the build when a portable file
   includes an OS header. Linux uses ALSA; macOS uses CoreAudio and
   CoreMIDI. Windows is planned.
3. **Realtime rules.** On the realtime audio thread: no locks, no `malloc` /
   `free`, no system call that can block, no file or socket access, no
   logging. Reading the monotonic clock is allowed. Everything it needs is
   allocated, and its pages touched, before the stream starts. It talks to
   the rest of the program through lock-free single-producer /
   single-consumer queues only (`bm_ring.h`, `bm_ctl.h`).
4. **Fixed block size.** The backend calls the engine with exactly
   `block_frames` frames every time. A backend whose OS delivers varying
   sizes adapts inside itself.
5. **No warnings.** `-Wall -Wextra -Wpedantic -Wshadow -Wstrict-prototypes
   -Wmissing-prototypes -Wvla -Werror`, GCC and Clang.
6. **Stubs never pretend.** A stub returns `BM_ERR_NOT_IMPLEMENTED` (or
   silence where a signal is expected). The recorder stub refuses to start;
   it must never look as if it recorded.

## 3. Threads

| Thread | Priority | Created by | Does | Must not |
|---|---|---|---|---|
| **audio** (`bm-audio`) | realtime | audio backend | runs `bm_engine_process` once per block | block, lock, allocate, log |
| **capture *n*** (`bm-cap<n>`) | realtime | audio backend (Linux, one per extra card) | reads a non-master card, pushes into its drift buffer | the same |
| **device supervisor** (`bm-alsa`) | normal | audio backend (Linux) | closes and re-opens a card that stopped responding (unplugged), hands it back to its realtime thread | touch a stream a realtime thread owns |
| **disk writer** (`bm-rec`) | high | recorder (c) | ring → RF64 files, header flush, sync | hold anything the audio thread waits for (nothing can: the ring never blocks) |
| **automation writer** (`bm-auto`) | normal | automation (f) | event queue → `automation.bmal` | |
| **disk reader** (`bm-play`) | high | playback (g) | RF64 files → ring, automation log → timed queue | |
| **MIDI** (`bm-midi`) | high | MIDI backend (f) | raw bytes → parser → mapping → control queue, through `bm_app` (section 8) | call into the audio thread; wait for an operation in progress |
| **server** (`bm-http`) | normal | server (d) | HTTP, WebSocket, `bm_app_poll`, meters | block on a slow client |
| **peaks** (`bm-peaks`) | normal | arrangement (i), via the server | reads the growing track files and the automation log of the take being recorded, builds missing peak caches | anything while a take is recorded except follow that take at a limited pace |
| **view** (`bm-view`) | normal | arrangement (i), via the server | answers the arrangement view's queries from disk | |
| **main** | normal | — | start-up, signals, shutdown | |

"realtime" and "high" are requests (`bm_thread_create`); when the OS refuses
(see HOST.md: no realtime permission on the development machine) the thread
runs at normal priority and the status shows it.

Who talks to whom:

```
   server thread ──┐                         ┌──> disk writer ──> track files
   MIDI thread  ───┼─> bm_app (mutex) ──┐    │       (recorder ring)
   main thread  ───┘        │           │    │
                            │ control   │    │
                            │ queue     ▼    │
                            └────────> AUDIO THREAD <── capture threads
                                        │  ▲  ▲          (drift buffers)
                     event queue        │  │  │ timed queue + playback ring
   bm_app_poll <────────────────────────┘  │  └──────────── disk reader
   server      <── meter ring ─────────────┘
   automation writer <── automation queue ─┘
```

Every arrow into or out of the audio thread is a lock-free SPSC queue. The
control side (`bm_app`) uses mutexes (section 8); the audio thread never sees
them.

## 4. Data flow in one picture

```
 card A (clock master) in ─────────────────────────────┐
 card B in ─> capture thread ─> drift resampler ───────┤  flat input channels,
 card C in ─> capture thread ─> drift resampler ───────┘  one timeline
                                                        │
                    ┌───────────────────────────────────┤
                    │ armed tracks, dry                 │ per track: live input
                    ▼                                   ▼ or take or silence
              recorder ring ─> disk writer        ┌───────────┐
                                                  │   MIXER   │─> card A out
   disk reader ─> playback ring ─────────────────>│           │
                                                  └───────────┘
```

## 5. The mixer graph

```
 track:   source ─> [inserts] ─┬─> direct gate ─> fader ─> pan ─┬─> to_master ─> master sum, or its group's sum
                               │                                └─> send k, post-fader ─> send gate k ─┐
                               ├─> send k, pre-fader (centre pan) ──────────────────> send gate k ─────┤
                               └─> key: only to the detector of a bus / master insert keyed by it (12.1)
                                                                                                       ▼
 bus k:   sum of sends k ─> [inserts] ─> bus gate ─> fader ─> balance ──────> master sum and / or its direct outs
 group g: sum of its members' outputs ─> [inserts] ─> bus gate ─> fader ─> balance ─> the same
 master:  sum ─> [inserts] ─> mute ─> fader ─> out_left, out_right and its further outputs
```

A *gate* is the place where mute and solo act: open (1) or closed (0), never
a level. The mixer (`src/mixer/mixer.c`, phase b) implements exactly this:

- **Source**: what the engine hands the mixer for the track: the live input,
  the take, or silence. The recorder taps the live input before the inserts.
  The mixer never writes to a source buffer (it copies it before the
  inserts), so what is recorded cannot be changed by anything in the mixer.
- **Channels**: a track, a bus and a group are mono or stereo (5.4 for the
  mono bus); the master is stereo.
- **Fader and send levels** are in dB, `BM_GAIN_MIN_DB` (−60) to
  `BM_GAIN_MAX_DB` (+12). −60 is "off": the gain is exactly 0.
  `bm_db_to_gain` is the one conversion. At 0 dB everywhere a signal passes
  bit for bit.
- **Pan**, −1..+1 (`bm_mixer_pan_gains`). Mono track: constant power,
  `L = cos(θ)`, `R = sin(θ)`, `θ = (pan + 1)·π/4`: −3.01 dB on both sides at
  the centre, exactly 1 and 0 at the ends. Stereo track and bus: balance,
  the channel on the far side is attenuated linearly to 0 at the extreme,
  centre is unity on both. A mono bus is panned into the master like a
  mono track.
- **Sends**, one per bus, are post-fader, post-pan by default (stereo into
  the stereo bus). A pre-fader send (`BM_PARAM_SEND_PRE`) takes the signal
  after the inserts, before the fader, at centre pan: a mono track at −3 dB
  to both sides, a stereo track left to left and right to right at unity.
  Both kinds pass the send gate, so a muted track sends nothing. A send to
  a mono bus is taken before the pan (5.4).
- **`to_master`** (default on): the track's own post-fader output (its *main
  output*) feeds the master, or its group (5.3). Switched off, the track
  reaches the master only through buses.
- **Mute** closes every gate of its strip: a muted track's direct output and
  all its sends (pre-fader ones too), a muted bus's output, the master's
  output, unless the strip itself is soloed: its own solo overrides its
  mute (section 5.1).
- **Solo**: section 5.1.
- **Insert chains**: `bm_insert_chain_process` is called for every strip
  that is switched on, at the place the picture shows, on the strip's
  channel count; also when the strip's input is silent, if a slot is
  occupied (an effect may have a tail).
- **Meters** (`bm_meters.h`). For every strip, since the previous snapshot:
  the peak absolute sample, the RMS, and the number of samples beyond full
  scale (clip detection; not zero exactly when the peak is above 1.0).
  Measured at: track input (the source, before the inserts: the level that
  is recorded), track output (after gate, fader and pan, whatever
  `to_master` says), bus output (after the bus fader and balance; of a
  mono bus its one channel after the fader, the right side reads 0;
  wherever the bus plays), master output (what goes to the card).
- **What is a signal.** A sample whose magnitude is below `BM_MIX_FLOOR`
  (10⁻¹⁵, −300 dBFS) or above `BM_MIX_CEIL` (10⁹), or that is not a number,
  is silence: every strip's input maps it to 0 (the track's source, and
  again after an occupied insert chain; the bus and master sums after their
  inserts). A gain coefficient below −200 dB is 0. With these two rules no
  operation in the mixer can meet or produce a denormal number, so there are
  no denormal slowdowns on any CPU and the floating-point mode is never
  touched; NaN and Inf from a broken source or effect stop at the strip they
  come from. No sample of a real signal is changed.

The mixer allocates all `BM_MAX_TRACKS` and `BM_MAX_BUSES` strips at creation.
Adding a track is a `BM_CTL_TRACK_CONFIG` message that switches a slot on;
nothing is allocated or freed while audio runs.

- A strip switched on starts from the model's defaults (0 dB, centre, sends
  off) and fades in from silence; the parameter messages that follow its
  configuration in the same block set the real values. No gain passes above
  its target on the way, so a strip that starts muted, turned down or not
  routed to the master is never heard fading in. The master itself starts
  silent and opens in 20 ms, for the same reason: a session whose master is
  down or muted makes no sound when the engine starts.
- A configuration message that repeats what the slot already is (the
  controller re-sends it when the input routing changes) changes nothing.
- A bus switched off fades out and takes the sends to its slot with it.
- A track switched off fades out in the mixer, and the engine keeps its source
  coming for those 10 ms. A change of a track's input or of its channel count
  crossfades from the old input to the new one (section 11.4, "Sample
  accuracy and fades").

### 5.1 Solo

Solo is solo-in-place and **additive**: each soloed strip adds what a mixing
engineer expects to hear from it, and nothing else is heard.

- Soloing a **track** means: this track, directly and through every bus it
  sends to (its reverb stays with it).
- Soloing a **bus** means: this bus, with everything that feeds it. The dry
  tracks are not heard, only what they send to that bus.
- Soloing a **group** (5.3) means: the group, and each of its members as if
  it were soloed, with every bus it sends to. A member that is muted stays
  muted.

The exact rules. *Soloed* means the solo switch is on and the strip is
switched on (a strip that is removed stops soloing); a track is also soloed
when its group is. *Solo is active* when at least one track or bus (a group
included) is soloed.

| Gate | Solo not active | Solo active |
|---|---|---|
| track *t* direct (to the master or its group) | open | open if *t* is soloed |
| send of track *t* to bus *k* (pre- or post-fader) | open | open if *t* is soloed or *k* is soloed |
| bus *k* output (a group's too) | open | open if *k* is soloed or any track is soloed |

and in every case a gate is closed while its strip is **muted** and not
soloed (the track for the first two rows, the bus for the third). A strip's
own solo overrides its mute: a muted strip that is soloed is heard, as if it
were not muted, and silences the others; when its solo is cleared its mute
holds again. A group's solo does not override a member's mute: only the
member's own switch does. The master has no solo.

What follows from the table:

| Soloed | Heard at the master |
|---|---|
| track A | A direct; A through every bus it sends to. No other track, neither directly nor in any bus. |
| tracks A and B | the same for both |
| bus 1 | bus 1 carrying the sends of all (unmuted) tracks. No direct track output, no other bus. |
| buses 1 and 2 | both buses with all their sends; no direct track output |
| track A and bus 1 | A direct; A through every bus it sends to; every other track's send to bus 1 |
| group G | G with all its (unmuted) members; each member through every bus it sends to. No other track. |
| a member A of group G | A through G (G carries nothing else) and through every bus it sends to |

Solo changes what is heard, never what is recorded (the tap is before the
mixer). The solo switches themselves are automated like the faders.

### 5.2 Smoothing and timing

- **One coefficient per path.** Every way a signal can go (a track side to
  its output, that output to the master, a track side to a bus side, a bus
  side to its output, that output to the master and to each of its direct
  outs, the master, the master to each of its further outputs) has one gain
  coefficient: the product of
  the gate, fader, pan and send level on it. A coefficient is recomputed
  from the parameter values whenever one of them changes, never updated
  incrementally, so the mixer's state cannot drift from the values however
  long it runs.
- **Ramps.** The audio never sees a coefficient jump: it moves on a
  per-sample linear ramp from the value it has to the new one. The *n*-th
  sample after the change has the gain `old + (new − old)·n / N`, the *N*-th
  is the new value exactly. *N* is 20 ms for fader, pan, send level, send
  mode, `to_master` and an output of a bus or the master that is switched
  on or off, 10 ms for mute, solo and a strip switched on or off
  (`bm_mixer_ramp_frames`). A new target during a ramp restarts it from
  where the gain is; the same target again does not. That is what prevents
  zipper noise and clicks.
- **When.** A message with `BM_FRAME_NOW` (everything from the control
  queue) starts its ramp on the first sample of the next block. A parameter
  message stamped with a frame (replayed automation, section 6) starts its
  ramp on exactly that sample: the mixer keeps stamped changes in frame
  order (up to `BM_MIX_MAX_TIMED`) and mixes the block in segments that end
  where one is due. Changes always happen in frame order and, on the same
  frame, in the order they were handed over. The mix therefore does not
  depend on the block size: the same changes at the same frames give the
  same output samples, bit for bit, at any block size.

### 5.3 Groups

A group is a bus slot with the role *group* (`BM_BUS_ROLE_GROUP` in
`bm_model.h`, `BM_BUS_CONFIG_GROUP` in `BM_CTL_BUS_CONFIG`). Everything of a
bus holds for it: fader, balance, mute, solo, insert chain, meters,
automation (as `BM_STRIP_BUS` with its id), MIDI learn. What differs is what
feeds it.

- **Members.** A track's `group_id` names the group its *main output* (after
  the direct gate, the fader and the pan, switched by `to_master`) goes to;
  0 is the master. That output goes to one place: the group *instead* of the
  master, never both, so a grouped track is heard once. Membership is by
  track id: it does not depend on the order of the strips on the page.
- **Sends stay.** A member's sends to buses are what they were: its reverb
  send does not go through the group. Nothing sends to a group: a send to a
  group's slot is refused by the model and `bm_app` (`BM_ERR_INVALID`) and
  ignored by the mixer; `state` lists no such send.
- **Flat.** A group is never in a group and never sends anywhere but the
  master. The mixer mixes every track before any bus, so a group's sum is
  complete when it is processed; there is no ordering problem. For the
  same reason a side-chain key (section 12.1) is always a track's: it is
  complete before any bus, group or master insert runs.
- **Moving a track** in, out or between groups (`BM_CTL_TRACK_OUTPUT`) is a
  crossover: the old place's switch ramps down while the new one's ramps
  up, in 20 ms like `to_master`. The track's source, takes, values and sends
  are not touched. A group that is removed fades out like a bus while its
  members cross over to the master (10 ms); the mixer lets them go itself,
  and `bm_app` routes them there in the same block. A bus slot that changes
  its role in place (an undo can do that) forgets its sends, or lets its
  members go.
- **Mute** of a group closes its own output, as a bus's mute does: its
  members' sends go on. **Solo**: 5.1.
- **Structure.** Creating, assigning and ungrouping are changes of structure
  (not while recording, undo and redo, a `state`), and so is the removal of
  a member track. Ids are never reused. Groups and buses share
  `BM_MAX_BUSES`.
- **Takes** are recorded dry and before the mixer, as always; a take plays
  through the groups the session has now, like through its inserts. Groups
  are not automated; their faders, pans, mutes and solos are, as a bus's.
- **The renderer** (exports, section 19) configures the same groups. A
  member's stem is its own output as it enters its group.
- **Mix buses.** A bus has one of three roles (`bm_bus_role`): *send bus*
  (`BM_BUS_ROLE_BUS`, the default: sends feed it), *group*, or *mix bus*
  (`BM_BUS_ROLE_MIX`). A mix bus is fed exactly like a group, and the mixer
  and the engine know the two as one (`BM_BUS_CONFIG_GROUP`): a track whose
  `group_id` names it sends it its main output in place of the master, no
  track sends to it, and everything above holds for it. A track's main
  output therefore goes to one of: the master (the default), its group, a
  mix bus. What differs is outside the mixer: a group is made with its
  members and stands among the tracks; a mix bus is an ordinary bus that the
  user switched (`bm_app_bus_change`, `role`), stands among the buses, and
  is chosen track by track as its output (`bm_app_group_assign` with its
  id). Switching is a change of structure. *Send to mix*: every track's
  send to it is reset to "off, post-fader" and the MIDI mappings of those
  sends go (`bm_model_set_bus_role`); the mixer forgets the sends when the
  slot changes its role. *Mix to send*: its tracks cross over to the master,
  and every send to it starts off. A group cannot be switched: it is made
  and removed as a group.

### 5.4 Bus width and outputs

Two properties of a bus slot, a group's and a mix bus's as well
(`bm_bus_model.channels` and `.outputs` in `bm_model.h`; `BM_CTL_BUS_CONFIG`
`aux` and `BM_CTL_BUS_OUTPUT` in `bm_ctl.h`). Both are changes of structure:
`bm_app_bus_change`, not while recording, undo and redo, a `state`; saved
with the session. The master has outputs of its own as well (below).

**Width.** A bus is stereo (the default) or mono. A mono bus has one
channel from its sum to its fader:

- **What feeds it is taken before the pan.** A send to it carries a mono
  track at unity and the two sides of a stereo track at half each
  (`(L + R) / 2`), after the track's fader or before it as the send is set.
  A mono group takes its members' main outputs the same way: after the
  member's direct gate and fader (switched by `to_master`), before its pan.
  So what a mono bus gets does not depend on where a track is panned, and
  two equal sides come out at the level of one.
- **Inserts** run on one channel; the processors are made for it. `bm_app`
  makes a bus's effects again when its width changes and sends them after
  the configuration, in the same block; the mixer runs a processor only on
  the channel count the bus had when it was put in, as it does for a track.
- **Into the master** it is panned with the mono track's law (constant
  power, −3.01 dB on both sides at the centre): the bus's `pan` parameter is
  a pan, not a balance. A mono track at the centre therefore arrives in the
  master at the same level through a mono bus as through a stereo one.
- **Meter**: one level, after the fader and before the pan.
- **A change of width** keeps every value and happens with the block: the
  signal moves to the other set of channels and, at the same sample, the
  gains into the bus and out of it go to the other law (no ramp: a gain
  half-way between the laws would mix the new channels wrongly, up to 6 dB
  too loud). What was in the centre stays where it was, sample for sample;
  what was at the side moves, as it must. During a play the bus stays the
  take's: its automation goes on.

**Outputs.** A bus plays to each entry of its list of outputs, up to
`BM_STRIP_OUTPUTS` (4). An entry is the master or a **direct out**; a new
bus has one, the master.

```
 bus k: ... ─> fader ─> balance ─┬─> master sum                         (an output: the master)
                                 ├─> outputs l, r of the card           (an output: a direct out)
                                 └─> outputs l', r' of the card         (another one)
```

- **The master** is among them at most once. A bus without it is *not in
  the master*: the master's inserts, fader and mute do not reach it, and it
  is not in an export of the master. A bus with no output plays nowhere;
  its meter still shows it.
- **A direct out** is the bus after its gate, fader and, if stereo, its
  balance, on two outputs of the card: `left` and `right`, any two channels,
  the same one twice if wanted (they are added). A mono bus plays on `left`
  alone; its pan does not count there. Its own mute and the solo rules of
  5.1 hold for every output alike.
- **Which outputs.** `bm_output_ref` names a sound card by its id and the
  two channels, as `bm_input_ref` names an input. The engine plays on one
  card, the clock master (section 10), so only its outputs can be resolved
  (`resolve_output_locked` in `app.c`; the page lists them from
  `state.engine.outs`). A direct out on another card is kept and silent,
  like a track whose input is not there; a channel beyond the card's is
  silent on that side only. It comes back by itself when an engine start
  finds the card and the channel.
- **The master's own outputs.** The master plays on `out_left` and
  `out_right` of the settings (section 10; changing them restarts the
  engine) and on up to `BM_STRIP_OUTPUTS − 1` **further outputs**
  (`bm_master_model.outputs`, `bm_app_master_set_outputs`): direct outs of
  the same card that carry the master as it leaves it, after its inserts,
  mute and fader. They are a change of structure like a bus's outputs, and
  need no restart.
- **In the realtime path** every output has a switch of its own in the
  mixer: a bus's way into the master (`BM_OUT_MASTER`), each of its
  `BM_STRIP_OUTPUTS` direct outs, each of the master's further outputs
  (`BM_CTL_BUS_OUTPUT`). The engine holds the output channels per switch
  and hands the mixer one buffer per side (`bm_mix_io.bus_out`,
  `.master_out`). The master is written first; the further outputs and the
  direct outs are **added** to what is in their buffers, so several buses
  and the master may share an output.
- **A change** fades: a switch that goes on or off ramps in 20 ms (thrown
  unheard while nothing comes out of the bus, so a bus that starts without
  the master among its outputs never leaks into it). A bus moved from the
  master to a direct out therefore crosses over, one going down as the
  other comes up. The engine keeps the channels of a switch that went off
  until the fade is over. **An output that stays is not touched**:
  `bm_app` (`sync_outs_v`) keeps a table of what each switch plays and
  matches the new list against it by channels, so an output keeps its
  switch while others are added, removed or reordered, and plays on without
  a gap or a bump; one that changes its channels takes a free switch and
  crosses over.
- **The renderer** (exports, section 19) has no such outputs: a bus is in
  the render of the master exactly when the master is among its outputs,
  once however many direct outs it has; the master's further outputs change
  nothing. A track's stem does not depend on its group's width or outputs.

## 6. The clock model

There is one clock: the sample clock of the master card.

- `bm_frames_t` is a 64-bit frame count. It never wraps.
- **Engine frames** count frames since the stream started. The backend stamps
  every block with the engine frame of its first sample
  (`bm_audio_block.frame`); the counter is continuous even across an xrun.
- **Take frames** count frames since the first recorded frame of a take. The
  engine keeps one take-frame counter (`pos` in `engine.c`); it is 0 in the
  block in which recording starts and advances by `block_frames` per block.
- The recorder receives each block with its take frame. Automation events are
  stamped with the take frame of the block in which the realtime thread
  applied them. Both stamps come from the same variable in the same thread,
  so audio and automation cannot drift, whatever the disk or the UI do.
- Wall-clock time (`bm_wallclock_ms`) is used for file metadata only, the
  monotonic clock (`bm_time_ns`) for pacing and for measuring drift. Neither
  is ever used to place audio.
- Commands from the control queue (UI, MIDI) take effect at the next block
  boundary; with the default block of 256 frames at 48 kHz that is a
  resolution of 5.3 ms, and the ramps of section 5 are longer than that.
- Replayed automation is sample-accurate. The engine hands a timed message
  to the mixer in the block that contains its take frame, stamped with the
  engine frame of that very sample (`engine frame of the block + (take
  frame − take frame of the block)`), and the mixer starts the ramp on it.
  A recorded fader move therefore plays back on the sample it was recorded
  at, whatever the block size and wherever the play started.

## 7. One block

`bm_engine_process` (`src/engine/engine.c`) does this, in this order, for
every block. The order is part of the contract.

1. Count an xrun if the backend flagged one.
2. **Commands.** Pop every message from the control queue and apply it:
   parameters and strip configuration go to the mixer
   (`bm_mixer_rt_apply`); source, arm, routing and transport are the
   engine's own state. While recording, every applied automatable parameter
   change is handed to `bm_automation_rt_capture` with the current take
   frame.
3. **Replayed automation.** Take from the timed queue the messages whose take
   frame lies before the end of this block and apply them as origin
   `AUTOMATION`, each handed to the mixer with the engine frame of its
   sample (section 6); report each (`BM_EVT_PARAM`). From then on the take
   holds that parameter: step 2 keeps commands for it from the mixer until
   the play ends (11.4, "Automation replay"), unless its lane is muted
   (`BM_CTL_LANE_MUTE`): then it is reported and not applied.
4. **Take audio.** If playing: `bm_playback_rt_read` fills one buffer per
   matched track.
5. **Sources.** For every track slot choose live input, take buffer or
   silence (`NULL`).
6. **Record.** If recording: gather the live inputs of the tracks that were
   armed when recording started and call `bm_recorder_rt_write` with the take
   frame. A refused block is counted.
7. **Mix.** `bm_mixer_rt_process` with the sources, the two output buffers
   of the master, those of its further outputs and those of the buses'
   direct outs (5.4).
8. **Transport.** Advance the take-frame counter; stop by itself when the
   take has ended.
9. **Meters.** About 30 times a second collect the mixer's peaks into a
   snapshot and push it into the meter ring.
10. **Statistics** (atomics): frames, load, transport state and position.

Any module pointer may be `NULL`; the step is skipped. That is how the engine
is tested without the modules (`tests/test_engine.c` replaces the six
realtime entry points with spies at link time).

## 8. The control path

```
 UI click ─> WebSocket ─> server ─> bm_app_set_param(id ...) ─┐
 MIDI CC ──> parser ──> mapping ──> bm_app_set_param(id ...) ─┤  under bm_app's mutex:
                                                              ├─ model updated
                                                              ├─ bm_ctl_msg pushed (slot ...)
                                                              └─ bm_app_event queued
 audio thread, next block:  pop ─> mixer ramps to the new value
 server, next poll:         event ─> "param" message to the other clients
```

- **The locks of `bm_app`.** `lock` serialises whole operations and may be
  held for seconds (finishing a take, opening a session). `vlock` covers
  what a move needs, the strips in the model and the producing end of the
  control queue, and is held for memory operations only. Everything that
  changes strips holds both; a move from a MIDI controller takes `vlock`
  alone, so a hardware fader works on while the rest waits for a disk.
  `src/engine/app.c` has the exact rules at its head. Measured: 10 µs for
  the slowest of 900 moves while a take was being started on a disk that
  took 0.4 s for every sync.
- **`bm_model`** (`bm_model.h`) is the control side's single source of truth:
  strips, values, routing, MIDI mappings, settings. Plain data, copied whole
  for the `state` message and for `session.json`.
- **Ids and slots.** The protocol and all files address strips by an id that
  is never reused within a session. The realtime tables are indexed by slot.
  Only `bm_app` translates.
- **Queues** (created by `bm_engine_create`):

  | Queue | Producer | Consumer | Carries |
  |---|---|---|---|
  | control | `bm_app`, under its mutex (so one producer at a time) | audio thread | `BM_CTL_*`, applied at the next block |
  | timed | disk reader thread | audio thread | `BM_CTL_PARAM` stamped with a take frame and a play epoch |
  | event | audio thread | `bm_app` (in `bm_app_poll` and friends, under the mutex) | `BM_EVT_*` |
  | meter ring | audio thread | server via `bm_app_read_meters` | `bm_meter_snapshot` |

- **Full queues.** A push to a full control queue fails and is counted
  (`ctl_dropped` in the status); while the stream runs `bm_app` first waits
  up to half a second for room, so the counter means commands that were
  lost. The realtime thread never waits. A full meter ring drops the
  snapshot. A full event queue loses a `BM_EVT_PARAM` (the report of a
  replayed move: the TAKE side of the pages is behind until the next one or
  the stop) and counts it in `evt_dropped`; the two
  events the control side cannot do without, `BM_EVT_TRANSPORT` and
  `BM_EVT_INSERT_RETIRED`, are held by the realtime thread and delivered
  by a later block (or by `bm_engine_flush_events` once the stream has
  stopped).
- **The play epoch.** Every play and every seek gets a new number. Timed
  messages carry the epoch they were read for and the realtime thread drops
  the others, so automation queued for the old position is never applied
  after a seek (`rt_drain_timed` in `engine.c` has the exact rule).
- **Handing objects to the realtime thread.** A processor for an insert slot
  is prepared on the control side and travels as a pointer in
  `BM_CTL_INSERT_SET`. The realtime thread swaps pointers and sends the old
  one back in `BM_EVT_INSERT_RETIRED`; the control side destroys it. Nothing
  is ever freed on the audio thread. What happens to them when the engine
  stops: [notes/h-inserts.md](notes/h-inserts.md).

## 9. Several sound cards: drift correction

Two cards set to 48000 Hz differ by up to a few hundred parts per million. A
second card left alone would gain or lose a sample every few seconds against
the master and its tracks would slide.

The backend hides this. The engine sees one stream; the extra cards' channels
are already on the master's timeline. Per extra card (Linux; on macOS the
Aggregate Device does it):

```
 card B ─> capture thread ─> SPSC ring (interleaved float) ─> resampler ─> block_frames frames
              bm_drift_push()                                 bm_drift_pull()   per master block
```

`bm_resample.h` (phase a, portable, `src/resample/`):

- **Resampler.** Kaiser-windowed sinc with a continuously variable ratio
  near 1 (0.99..1.01): 512 filter phases, linear interpolation between
  neighbouring phases, 48 taps by default (16 to 128), cut-off at half the
  sample rate. Because the ratio is so close to 1 no change of cut-off is
  needed. The read position is fixed point (48 fractional bits), so the
  input a block consumes is exact and known in advance. Its group delay is
  constant (taps / 2) and reported. Measured: flat within 0.00001 dB and
  114 dB signal-to-noise or better from 20 Hz to 20 kHz, 128 dB at 1 kHz.
- **Controller.** The ratio is steered so that the ring stays at a target
  fill: one master block plus one capture period plus a margin (half a
  period, at least 2 ms); 640 frames with blocks of 256 at 48 kHz. The raw
  fill jumps by a whole period whenever either side runs, so it is not used
  directly: both sides give a time stamp with their frames (the capture
  side: when the last frame of a period was captured, from the driver; the
  master: the block's time stamp), a delay-locked loop per side turns those
  into smooth estimates of both clocks, and a PI controller on the smoothed
  fill error sets the ratio. Its bandwidth starts at 0.5 Hz, so it locks
  within seconds, and narrows to 0.03 Hz; the integral term is the drift
  estimate and is kept across a resync. The ratio is limited to ±1000 ppm
  (the whole range is 1.7 cents) and its rate of change is limited too, so
  the pitch modulation stays far below audibility.
- **Loss of lock.** If the ring runs empty or far over its target (the card
  stalled, was unplugged, had an xrun of its own, or the master stalled)
  the pull delivers silence, counts a `resync`, re-centres the ring and
  locks again with a one-block fade-in. The master's timeline and every
  other track are unaffected: the pull always returns exactly
  `block_frames` frames. A drift beyond ±1000 ppm cannot be held: it shows
  as a resync every few seconds rather than as a delay that grows.
- **Latency.** Inputs of an extra card are later than the master's by the
  target fill less one block, plus the resampler delay (408 frames, 8.5 ms,
  with the defaults). What is reported per device
  (`bm_audio_stream_info.in_latency_frames`) is the time from the converter
  to the callback: one block for the master, target fill plus resampler
  delay for the others. v1 does not compensate. Where the process gets no
  realtime priority the ALSA backend sets the target fill itself (block +
  period + 12 ms; 1112 frames reported with the defaults): the half period
  the corrector keeps for a late capture thread was not enough there
  (`docs/notes/hardware.md`, 3.3).
- **Status.** Per device: present, drift in ppm, fill, resyncs
  (`bm_audio_stats`), shown in the UI.

Tested without hardware by two simulated clocks (`tests/test_resample_drift.c`):
a tone pushed at a rate offset comes out with no discontinuity, a delay that
stays within a frame or two of its nominal value for as many simulated hours
as asked (`BM_TEST_DRIFT_HOURS`), and frame counts that add up. The same on
the backend's real threads with simulated cards: `tests/os/linux/test_alsa_sim.c`.
Numbers: `docs/notes/a-resampler.md`.

## 10. Audio and MIDI backends

`bm_audio_backend.h` is the whole interface: enumerate, open, start, stop,
close, statistics. `bm_audio_dummy.h` documents the dummy backend.

**Linux (phase a)**, `src/os/linux/audio/`: the ALSA *kernel* interface, no
alsa-lib. `alsa_kernel.c` is the only file with ioctls; `alsa_backend.c`
(threads, recovery, the multi-card path) is written against a table of PCM
operations (`alsa_io.h`), which the tests also implement with simulated
cards. Details and measurements: `docs/notes/a-alsa.md`.

- Devices: the control device `/dev/snd/controlC<n>`
  (`SNDRV_CTL_IOCTL_CARD_INFO`, `SNDRV_CTL_IOCTL_PCM_NEXT_DEVICE`,
  `SNDRV_CTL_IOCTL_PCM_INFO`). A device id is `alsa:<card id>:<device>`,
  built from the card's id string ("PCH", "USB"), not its number, so it
  survives a reboot or a replug into another port. Channel counts and rates
  are asked of each stream with `HW_REFINE`. The suggested master is the
  first free device with inputs and outputs.
- Streams: `/dev/snd/pcmC<c>D<d>c` and `...p`, opened `O_NONBLOCK`,
  `SNDRV_PCM_IOCTL_HW_PARAMS` / `SW_PARAMS` / `PREPARE` / `START`, transfer
  with `READI_FRAMES` / `WRITEI_FRAMES`, `poll` as the only wait, time stamps
  from `SNDRV_PCM_IOCTL_STATUS` on the monotonic clock. The card's period is
  the block where the card allows it; a card that does not is read in blocks
  all the same. Formats: S32_LE, S24_LE, S24_3LE, S16_LE, the first the card
  offers; conversion has one scale (`bm_types.h`), so 24-bit samples go
  through float unchanged. Capture and playback of the master card are
  linked (`SNDRV_PCM_IOCTL_LINK`) so they start on the same sample, with a
  prefill of silence in the playback buffer: two blocks, at least one block
  plus 4 ms, or plus 12 ms when the process does not get realtime priority
  (the audio thread then waits its turn like any other thread, and came
  later than 4 ms several times in half an hour on the development
  machine: `docs/notes/hardware.md`). That prefill is the output latency
  (`bm_audio_stream_info.out_latency_frames`).
- An xrun (`EPIPE`) is recovered in place with `DROP`, `PREPARE`, prefill,
  `START`; it is counted, the next block carries `BM_BLOCK_XRUN` (once,
  however many xruns it took) and the frame counter stays continuous. An
  xrun of an extra card is that card's business: silence on its channels and
  one resync.
- A device held by PipeWire or another program fails with `EBUSY` →
  `BM_ERR_BUSY`, and is listed with `BM_AUDIO_DEV_BUSY`; a direction that
  could not be asked for its channels is listed as stereo. BreadMix does not
  talk to PipeWire (HOST.md; what the user does about it is in
  `docs/notes/hardware.md`, section 4). A card the user has no permission
  for (`EACCES` from every node, the control device too) is listed from
  `/proc/asound`, flagged the same way with "(no permission)" in its name,
  and fails with `BM_ERR_ACCESS`. Why an open failed (which card, which
  side, what the card offers) is in the log. A device that is missing when the stream is
  opened is `BM_ERR_NOT_FOUND`, a rate or channel count it does not have
  `BM_ERR_UNSUPPORTED`; nothing is left open after a failure.
- A device unplugged while the stream runs: its realtime thread hands it to
  the supervisor thread, which re-opens it by id when it is back
  (`bm_audio_device_stats.present` meanwhile false). An extra card's
  channels are silent until then. Without the **master** the audio thread
  keeps calling the engine at the nominal rate on the monotonic clock, with
  the master's inputs silent and its outputs discarded (one xrun counted and
  flagged): the frame counter never stops, the other cards are still
  recorded, and the stream resumes when the card returns. `start()` without
  the master is an error (`BM_ERR_NOT_FOUND`); without an extra card it
  starts and waits for it. A card that the supervisor re-opened is on
  probation until a block of it went through: only then is it `present`
  again, and if no block comes within twice its period and 30 ms it goes
  back to the supervisor, which waits longer before each further try (up to
  2 s). A running card that needs more than 8 restarts in a row without a
  block between them counts as gone as well. So a card that opens but does
  not work never stops the engine's clock and is never restarted block
  after block. `bm_app` sends a notice when a card goes and when it is back.
- The audio thread measures itself (a histogram of the time a block takes,
  the time from block to block, the backlog at a wake-up); the numbers are
  logged when the stream stops and every five minutes at debug level.
- `alsa_kernel.c` makes its system calls through a table (`alsa_sys`), so
  that `tests/os/linux/test_alsa_kernel.c` can put a kernel of its own
  there: cards with formats and period rules the development machine does
  not have, and any errno from any call.

**Linux MIDI (phase f, done)**, `src/os/linux/midi/`: raw `read` on
`/dev/snd/midiC<c>D<d>`; every input port is opened. One thread sleeps in
`poll` on the ports, an inotify watch of `/dev/snd` and a wake-up pipe, so it
costs nothing while nothing moves. A port's id is
`alsa:<card id>:<device>[:<subdevice>]` with the card's id string, which the
kernel derives from the device's name: a controller that returns on another
card number keeps its id. Two identical controllers get ids by the order in
which they were plugged in (`X`, `X_1`). The backend delivers raw bytes; the
parser is portable (`bm_midi.h`).

**macOS.** `--backend coreaudio` selects CoreAudio and CoreMIDI input behind
the shared audio and MIDI interfaces. CoreMIDI feeds MIDI 1 bytes to the C
parser. `make run` selects CoreAudio on Darwin; the daemon invoked without
`--backend` still selects `dummy`.

For distinct non-aggregate system defaults the audio backend creates a private
CoreAudio aggregate, with the output as clock source and drift correction for
the input. An explicitly selected duplex or user-created Aggregate Device is
opened directly. macOS handles drift for aggregate members rather than the
Linux resampler. The engine rate must match the active endpoints' current
nominal rate; the backend does not change shared device rates.

The macOS-only Objective-C adapter checks microphone consent during explicit
non-realtime setup of capture routes, not during listing or automatic recovery.
Darwin builds link system frameworks and embed the microphone usage description
in the `breadmixd` executable. This does not change the C11 core or introduce
an app bundle. See [Mac setup](MACOS.md) and
[macOS validation](ROADMAP.md#macos-validation).

**The dummy backend (phase 1)**: test signals that are a pure function of
(channel, frame) (`bm_dummy_sample`), so anything recorded or mixed can be
checked sample for sample. Three paces: real time, *fast* (as fast as the CPU
goes, with a `throttle` callback for back-pressure from the disk) and
*manual* (the test steps blocks itself, exactly repeatable).

## 11. Recording, recovery, automation, playback

### 11.1 Recording (phase c)

Requirements: many tracks for many hours with no glitch; a crash or power cut
loses at most a few seconds; tracks stay aligned whatever the disk does.

- **One ring, one record per block.** The audio thread writes each block as
  one record into a single `bm_ring`, as a transaction
  (`bm_ring_wtx_begin/put/commit`), so the disk thread sees whole blocks
  only:

  ```
  record = { u64 take_frame, u32 nframes, u32 n_chans }  then  n_chans × nframes float32
  ```

  A channel without input is written as zeros. If the record does not fit,
  nothing is written, `bm_recorder_rt_write` returns false and the block is
  counted as dropped.
- **The disk thread** wakes every 20 ms (it is never signalled from the audio
  thread), takes records and appends the samples, converted to the session's
  PCM format, to one RF64 writer per track. It writes in large chunks.
- **Silence fill.** The disk thread knows the take frame it expects next. A
  record with a later frame means blocks were dropped: it first writes that
  many frames of silence to *every* file. Files therefore always have equal
  length and every sample sits at its take frame. The dropped frames are
  counted and shown. A long gap is not written but made by extending the
  files, so a disk that is already behind gets no extra work.
- **Sizing.** The ring holds 4 s of audio at the recorder's `max_channels`
  (`bm_app` asks for the most a session can have, 128 channels: 128 MiB);
  a take with fewer channels has in proportion more time (16 mono tracks at
  48 kHz are 3 MB/s as float: over 30 s). The disk needs 2.3 MB/s for the
  same take at 24 bits; 8 hours are 66 GB.
- **Batching.** Each track's samples are collected in a buffer of 1 MiB and
  written in one piece when it is full or at the next flush, each piece at
  its own offset in the file.
- **Flushing.** Every 2 s (configurable) the thread hands every file's
  buffered samples to the OS, then rewrites each file's header with the
  current sizes and syncs the file (`bm_file_sync`). After a crash at most
  the flush interval plus the ring content is missing. Between two files'
  syncs the thread goes on taking records from the ring, and four times
  per interval the samples alone are handed to the OS (no sync), so a slow
  sync round does not fill the ring and a killed process loses less than a
  power cut would.
- **RF64.** A file starts as RIFF/WAVE with a `JUNK` chunk where `ds64` will
  be and is switched to RF64 in place when it passes 4 GiB (mono 24-bit at
  48 kHz: after 8.3 hours; stereo: 4.1 hours). Layout in SESSION_FORMAT.md.
- **Disk space.** At every flush the thread looks at the free space. When
  less than a reserve is left (64 MiB plus ten seconds of the take) it ends
  the take while there is room to do it properly. `bm_recorder_start`
  refuses to begin without that reserve. The time left is in
  `bm_recorder_stats` during a take and comes from `bm_recorder_time_left`
  before one.
- **Errors.** A full disk or an I/O error ends the take in the disk thread:
  no more audio is accepted (`bm_recorder_rt_write` returns false at once),
  every file is cut to the length all of them share and closed as a valid
  file, and the reason is in `bm_recorder_stats.error`. The control side
  then stops the transport; `bm_recorder_stop` returns that error and
  `frames_written` is the take's length.
- **Stop.** `bm_recorder_stop(take_frames)` drains the ring, pads (or cuts)
  to exactly the length the engine counted, finalises headers and removes
  the `RECORDING` marker.

### 11.2 Recovery (phase c)

A take directory that still has its `RECORDING` marker was not closed. The
recovery pass (`bm_recover_session`, run when a session is opened) needs no
JSON and no other state: each track file names its take and track in its
`bmix` chunk. It computes each file's frame count from its size, cuts all
files of the take to the shortest, rewrites the headers, cuts the automation
log at the same frame, and replaces the marker by `RECOVERED`. Exact steps in
SESSION_FORMAT.md.

### 11.3 Automation (phase f)

- **Capture.** `bm_automation_rt_capture` (audio thread) pushes
  (take frame, message) into a queue (131072 places); a writer thread
  empties it every 20 ms and appends 24-byte records to `automation.bmal`,
  by strip id; every 2 s it syncs. At take start the value of every
  automatable parameter is written as a key frame at frame 0, and again once
  a minute, so a seek never reads more than a minute of log.
- **The state at frame 0.** The key frame is written while the take's files
  are created, and a controller may move meanwhile. At the moment the engine
  is told to record, `bm_automation_update_start` queues what has changed
  since, with `vlock` held, so nothing can slip in between.
- **Overload.** A full queue never blocks: the audio thread notes the newest
  value of the parameter, counts the change as dropped, and queues the noted
  values when the queue is half empty again.
- **Disk errors.** A write that fails is tried again; the queue takes what
  comes meanwhile. What is lost in the end is counted and said.
- **Sources.** UI and MIDI changes are captured alike (they arrive through
  the same control queue). Replayed automation is never re-captured.
- **`.mid` export** on stop: a Standard MIDI File made from the log
  (SESSION_FORMAT.md). The log is the master copy; the `.mid` is for other
  programs and has 7-bit values.

### 11.4 Playback and the transport (phase g)

**The transport** (`bm_transport.h`, `src/transport/transport.c`) is the one
place where stopped, playing and recording and the ways between them are
defined. It is pure logic that `bm_app` owns and steps under its lock. It
keeps three things apart: what the realtime thread is doing (as its events
have told), the one command that is in flight, and what was asked for last.
Commands only change what is wanted, or are refused; `bm_tp_next` names the
one thing to do now; nothing is sent while a command is in flight. Any order
of commands from any number of pages therefore ends with the engine doing
what was asked last (`tests/test_transport.c` drives 300 000 random commands
against a simulated engine). There is no overdubbing: record is accepted
only from a full stop, play and seek are refused while recording.

**Disk streaming** (`bm_playback.h`, `src/playback/playback.c`).
- A reader thread streams the selected take's files (matched to the current
  tracks by track id) into one lock-free ring, in block-sized records
  stamped with their take frame, two seconds ahead. All tracks of a block
  are in one record, so they cannot drift apart. `bm_playback_rt_read`
  takes the record for the current position: no disk, no lock, no
  allocation. Memory does not grow with the take (the ring, one read
  buffer); a file is never loaded.
- **Seek** is stop, locate, play: the ring may only be refilled while
  nobody reads. `bm_playback_locate_begin` tells the reader thread where to
  go; the play starts when 60 ms are buffered (`bm_tp`'s WAIT step; a disk
  that does not deliver within the patience is not waited for: the play
  starts with silence). A seek is a `pread` at an offset computed from the
  frame: RIFF and RF64 files have the same 128-byte header, so the cost does
  not depend on the position or the length.
- **Underrun**: if the record for a block is not there, the block is silent,
  `underruns` / `underrun_frames` count it and the position keeps moving.
  Records that arrive too late are skipped by their stamp, so the take is
  in sync again as soon as the reader has caught up; the first block after
  a gap fades in. A read error is counted (`read_errors`) and that file is
  silent for the stretch; the other tracks go on.
- **Deleted stretches** (`bm_edits.h`, SESSION_FORMAT.md 12): the reader thread
  silences them after the disk and before the ring, with 5 ms fades that depend
  on the frame alone. An edit of a take that plays changes the list and then
  seeks to where the play is, because the ring holds two seconds as they were.
- A track file that is missing, is not a track file, belongs to another
  take or is shorter than the take plays as silence where there is nothing
  (`bm_take_info.n_unreadable`, `n_short`, `problem`). The last 10 ms of a
  take are faded out.
- A take whose sample rate differs from the engine's is refused
  (`BM_ERR_UNSUPPORTED`); nothing is converted in this version.
- Several takes: `bm_app` keeps the session timeline (takes end to end in
  ascending number, PROTOCOL.md 9.1) and plays one take at a time; a
  position on the timeline is a take and a frame in it.
- **Loop** (`bm_playback_set_loop`, `bm_app_set_loop`). A play that loops is
  counted in its **own frames**, which go on past the loop's end; the take
  frame is `bm_loop_take_frame` of it (`bm_ctl.h`), the one rule the reader
  and the engine share. The reader reads at the take frames, in pieces where
  the play comes round, and stamps the ring's records and the replayed
  automation with the play's frames; so the realtime thread, the timed
  queue, the epoch and the late-record logic see a play that simply does not
  end, and the seam is sample-accurate whatever the block size. The audio
  fades out over 5 ms before the loop's end and in behind its start (in the
  reader, like a cut). Each round of automation begins with the values the
  loop changes (the state at the start where it differs from the state at
  the last frame, read once per locate) and then the loop's events again,
  from a place in the log kept at the locate (`bm_replay_log_tell` /
  `_rewind`): no search per round. The engine gets the same loop in
  `BM_CTL_TRANSPORT_LOOP` with the order to play (one `bm_ctlq_push_n`)
  and reports take frames (events, stats, meter snapshots), so `bm_app`, the
  transport state machine, the server and the page never see a play's own
  frames. A loop that changes while it plays is a seek: the reader has read
  two seconds ahead with the old one.

**Sample accuracy and fades** (`bm_source_fade.h`, `src/engine/engine.c`).
A play starts every take track on the same frame of the same block. A
track's source is live × g_live + take × g_take + previous input × g_old,
each g moving in a straight line over 10 ms: a fade-in at play, a fade-out
before the transport stops (the stop is carried out when it is over), a
crossfade when the source changes (LIVE / TAKE) or a track's input is changed,
and a fade of a removed track's signal while the mixer fades the strip.
While nothing moves the mixer is handed the buffers themselves.

**Automation replay** (`src/playback/replay_log.c`).
- The reader thread also reads the take's `automation.bmal` ahead and pushes
  each change into the engine's timed queue, converted from ids to slots,
  stamped with its take frame and the play epoch; the engine hands it to
  the mixer with the engine frame of that sample (5.2). The reader is the
  queue's only producer.
- **State after a seek**: the last key frame group at or before the frame
  (found by bisection; records have one size) plus the records up to the
  frame. At most one key frame interval is read, whatever the length of the
  take. A locate queues that state first, so a play begins with the take's
  values on its first sample. A seek that no play follows (and
  `take.select`) changes no parameter.
- **The take has the mixer, the user has the controls** (`rt_auto` in
  `engine.c`). The first replayed change of a parameter makes the take hold
  it. A move by hand (page or MIDI controller) of a held parameter goes into
  the model and to the clients as always; the engine only remembers it. When
  the play ends, by a stop or by itself, the engine sets every held parameter
  to where its control stands, before the inputs come back. The model never
  follows the replay, so nothing of it is saved with the session either.
- A parameter the take has no automation for is not held: it follows the
  hand. The same goes for a strip that is added during the play.
- **A seek while playing** is a stop and a play. The stop says so (`aux` of
  `BM_CTL_TRANSPORT_STOP`) and the mixer keeps the take's values in between;
  otherwise the user's mix would be heard for a moment at every seek. If the
  play does not come, `bm_app` sends a plain stop (`give_back_locked`).
- **Edits of the take's mix** (`bm_take_mix.h`, "The mix of the take" in
  `app.c`). One value for the whole take in place of the automation.
  `bm_app` sends them before every order to play (`BM_CTL_TAKE_CLEAR`,
  `BM_CTL_TAKE_PARAM`) and during a play as they are made; the engine holds
  such a parameter from the first sample on and lets its automation run on
  unheard (`rt_auto.take`), so that taking an edit back leads to where the
  automation is by then. The edits are saved half a second after the last
  change, by `bm_app_poll`.
- **What the pages see of the take.** `bm_app` keeps the take's recorded
  values at the transport's position: read from the log through a reader of
  its own at every select, seek and stop (`mix_follow_locked`), and from
  `BM_EVT_PARAM` while the take plays. The page shows either this or the
  model: **LIVE / TAKE** (`web/js/modes.js`), which is whether a take is
  selected (`tp.take`), the same on every page. MIDI controllers always move the model.
- Replayed changes are not captured again; with `transport.set`
  `automation: false` nothing is replayed and nothing is held.

**Live listening.** A track's source is not a choice of its own:
`sources_follow_locked` in `app.c` puts every track on `live` while no take is
selected and while recording, and on `take` otherwise. A track on `take` is
silent unless the take plays and has a file for it. The session file is saved
with every track on `live`, and a session opens with no take selected.

## 12. Insert slots

`bm_insert.h` fixes the interface of an effect; the model holds what each
slot has (`bm_fx_slot_model`), `bm_app_insert_*` change it, and how a processor
is made, handed over, given back and destroyed, live and offline, is in
[notes/h-inserts.md](notes/h-inserts.md).

```c
typedef struct bm_processor_vtbl {
    const char *type;                                               /* "eq4" */
    int      (*prepare)(bm_processor *, const bm_proc_setup *);     /* control */
    void     (*reset)(bm_processor *);                              /* RT */
    void     (*process)(bm_processor *, bm_sample_t *const *io,
                        uint32_t channels, uint32_t nframes);       /* RT, in place */
    void     (*set_param)(bm_processor *, uint32_t param, float v); /* RT */
    uint32_t (*latency_frames)(bm_processor *);
    void     (*destroy)(bm_processor *);                            /* control */
    void     (*process_keyed)(bm_processor *, bm_sample_t *const *io,
                              uint32_t channels, const bm_sample_t *const *key,
                              uint32_t key_channels, uint32_t nframes); /* RT; NULL: none */
} bm_processor_vtbl;
```

Every strip owns a `bm_insert_chain` of occupied nodes in ascending slot
order. The mixer claims and returns nodes from one pool shared by all strips,
allocated and touched at mixer creation. The audio thread neither allocates
nor frees processors; the control queue installs prepared processors and the
retirement event hands old ones back. Empty positions cost no per-block work.

There are 32 addressable positions per strip. The session model retains the
four original positions inline and stores only occupied later positions in a
128-entry shared pool. The model remains independently copyable for undo,
autosave and export. A full pool rejects an addition without changing the
chain, and clearing an insert gives the entry back. The mixer pool has room
for all original positions plus those 128 entries. Restore sends removals
before additions so the transition also fits at capacity.

The built-in effects (`bm_fx.h`, `src/fx/`) are such processors: a registry
of five mastering devices (`filter`, `limiter`, `multiband`, `compressor`,
`glue`) with a descriptor of every parameter, from which a host can build
itself. Their parameters are numbered by their place in the descriptor;
`set_param` clamps and smooths, the output does not depend on the block size,
and the limiter's latency is constant (5 ms). Design notes and measurements:
[notes/fx-effects.md](notes/fx-effects.md).

### 12.1 External side-chain

An insert with a detector input (`compressor`, `glue`, `multiband`) on any
track, bus, group or the master can listen to a track instead of to its own
input. The audio routing is unchanged.

- **Taps.** Both are after input trim and before mute, fader, pan and output.
  Inserts on tracks use a pre-insert tap, prepared for all sources before
  processing any track. Buses and master use the original post-insert tap.
  The mixer prepares each needed tap once per segment and meters input once;
  the key is read by detectors only and does not enter the audible mix.
- **Timing.** Key frame *i* matches audio frame *i*, including at stamped
  changes, live and offline. Pre-insert keys do not depend on the order of
  tracks or on another track's processed output, so reciprocal keys need
  neither feedback nor a block of latency.
- **Control.** `BM_CTL_INSERT_KEY` (value: a track slot, `BM_KEY_SELF`,
  `BM_KEY_SILENT`); `BM_CTL_INSERT_SET` leaves a slot `BM_KEY_SELF`.
  The model stores the switch and the track's **id**
  (`bm_fx_slot_model.sidechain`, `.key_track`); `bm_app_insert_sidechain`
  changes them and `bm_app` sends the key after every processor it hands
  over and whenever tracks come and go (remove, undo / redo, open, engine
  start). A track that is gone keys silence; its id stays in the slot.
- Notes, measurements and the coordination with the insert and group work:
  [notes/sc-sidechain.md](notes/sc-sidechain.md).

## 13. Orchestration

What `bm_app` (`src/engine/app.c`) does for the operations that span modules.
The code is written against the modules' entry points.

**Engine start** (`bm_app_engine_start`): create engine → backend `open` with
`bm_engine_process` → create mixer, recorder, automation, playback for the
opened rate and block → `bm_engine_prepare` → queue the whole model
(`sync_all_locked`) → backend `start`.

**Record** (`bm_app_record`): needs a running engine, stopped transport, open
session, at least one armed track. Build the take spec (armed tracks in
ascending slot order, which is the order the engine uses) →
`bm_recorder_start` (creates directory, marker, `take.json`, files; syncs
them, the directory and `takes/`) → `bm_automation_start` (given the same
take uuid and start time; writes the log header and the key frame at 0;
syncs the log and the take directory) → save `session.json`, so a crash during the take still has the mixer state →
push `BM_CTL_TRANSPORT_RECORD`. A take that cannot be started is deleted again
(`bm_recorder_cancel`).

**Stop after recording**: push `BM_CTL_TRANSPORT_STOP` → the engine answers
with `BM_EVT_TRANSPORT` carrying the take length it counted →
`bm_automation_stop(length)` (the recorder's length if it ended the take
early) → `bm_recorder_stop(length)`, which removes the marker, last of all →
`bm_automation_export_mid` (given the model for names and bus order) →
select the new take for playback → `BM_APP_EVT_TAKES` → save `session.json`.
The `.mid` export of a log above 4 MiB runs on a thread of its own (`bm-mid`).
The rest of the finalising runs where the stop is noticed, usually the server
thread. The transport stops by itself when `bm_recorder_stats.error` is set,
which is also how a nearly full disk ends a take.

**Play** (`bm_app_play`): `bm_playback_locate(from, ++epoch)` → push
`BM_CTL_TRANSPORT_PLAY`. **Seek while playing**: stop, and when the engine
confirms, locate and play.

**Open session** (`bm_app_session_open`): `bm_recover_session` →
`bm_session_load` → restart the engine with the loaded model → hand the MIDI
mappings to `bm_midi_control`.

**MIDI learn** (`bm_app_midi_learn`): arm `bm_midi_control_learn(target)`;
the MIDI module reports the next controller through its sink, on the MIDI
thread, which only leaves it there; at the next poll `bm_app` stores the mapping (one controller per parameter, one parameter per
controller) and passes the table back with `bm_midi_control_set_mappings`.
A mapped controller arrives through the sink and takes the same path as a UI
change (model, control queue, event), so it is smoothed, broadcast and
recorded as automation alike; only the first lock is left out (section 8).
Learn ends when its strip or bus is removed or another session is opened.

## 14. Module map

Phases a to e run in parallel in separate chats. **A phase creates and
changes only the files in its row.** The Makefile finds sources and tests by
wildcard, so nobody needs to edit it.

| Phase | Owns | Its stubs to replace |
|---|---|---|
| **1** (done) | `Makefile`, `.gitignore`, `README.md`, `docs/*.md`, `docs/notes/README.md`, `tests/bm_test.h`, `tests/bm_test_util.h`, the shared headers `bm_types.h bm_ring.h bm_ctl.h bm_platform.h bm_util.h bm_audio_backend.h bm_audio_dummy.h bm_midi_backend.h bm_insert.h bm_meters.h bm_model.h`, `src/core/`, `src/os/posix/`, `src/backend/`, tests `test_ring test_ctl test_platform test_dummy test_insert test_model` | — |
| **a** Linux ALSA + drift | `include/breadmix/bm_resample.h`, `src/os/linux/audio/`, `src/resample/`, `tests/test_resample*.c`, `tests/os/linux/test_alsa*.c` | `src/os/linux/audio/alsa_stub.c`, `src/resample/resample_stub.c` |
| **b** mixer (done) | `include/breadmix/bm_mixer.h`, `src/mixer/`, `tests/test_mixer*.c`, `tests/test_mixer_rig.h` | — (`src/mixer/mixer.c` replaced the stub) |
| **c** recorder, RF64, recovery | `include/breadmix/bm_recorder.h`, `bm_rf64.h`, `src/recorder/`, `tests/test_rf64*.c`, `tests/test_recorder*.c`, `tests/test_recover*.c` | `src/recorder/recorder_stub.c` |
| **d** server, JSON, sessions | `include/breadmix/bm_server.h`, `bm_json.h`, `bm_session.h`, `src/server/`, `src/json/`, `src/session/`, `tests/test_json*.c`, `test_session*.c`, `test_http*.c`, `test_ws*.c`, `test_sha1*.c`, `test_base64*.c`, `test_server*.c` | `src/server/server_stub.c`, `src/json/json_stub.c`, `src/session/session_stub.c` |
| **e** web UI | `web/` | `web/index.html` (placeholder) |
| **f** MIDI, learn, automation, `.mid` (done) | `include/breadmix/bm_midi.h`, `bm_automation.h`, `src/midi/`, `src/automation/`, `src/os/linux/midi/`, `tests/test_midi*.c`, `tests/test_automation*`, `tests/os/linux/test_rawmidi*.c`, `tests/os/posix/test_automation*.c` | — (replaced) |
| **g** playback, transport | `include/breadmix/bm_playback.h`, `bm_transport.h`, `bm_source_fade.h`, `src/playback/`, `src/transport/`, `tests/test_playback*.c`, `test_transport.c`, `test_source_fade.c`, `tests/web/transport.mjs` | — (`src/playback/playback.c` replaced the stub) |
| **i** arrangement view | `include/breadmix/bm_arrange.h`, `src/arrange/`, `src/server/arrange_routes.c`, `web/js/{arrange,raster,tiles,timeline,mock_arrange}.js`, `tests/test_arrange*`, `tests/web/{arrange.mjs,timeline.test.js}` | — |
| **r** offline renderer | `include/breadmix/bm_render.h`, `src/render/`, `tests/test_render*` | — |
| **x** export | `include/breadmix/bm_export.h`, `src/export/`, `src/server/export_routes.c`, `tests/test_export*` | — |
| **fx** built-in effects | `include/breadmix/bm_fx.h`, `src/fx/`, `tests/test_fx*` | — |
| **h** integration, soak | `src/engine/`, `src/daemon/`, `include/breadmix/bm_engine.h`, `bm_app.h`, `tests/test_engine.c`, `tests/test_app.c`, `tests/test_integration*.c`, `tests/test_soak*.c`, `tools/`, and from then on the Makefile and the shared headers | — |

Every phase may also write `docs/notes/<phase>-*.md` (its own notes; see
`docs/notes/README.md`).

Rules that keep parallel work from colliding:

1. **Shared headers are frozen.** The headers in the phase 1 row, and
   `bm_engine.h` / `bm_app.h`, are not edited by phases a to g.
2. **A module's own header may grow, its GLUE may not change.** Functions
   whose comment says `GLUE` are called by `src/engine/` or `src/daemon/`;
   their names, parameters and meaning stay. Anything else in the header may
   be added or reshaped by its owner (`bm_json.h` is explicitly a proposal).
3. **Need a change outside your row?** Do not make it. Write it down in
   `docs/notes/<phase>-interface-requests.md`: the file, the change, why.
   Phase h (or the project owner) applies it. If you can work around it
   inside your module meanwhile, do.
4. **Replace your stub file, do not keep it.** Delete `<module>_stub.c` in
   the same commit that adds the real implementation of its symbols,
   otherwise the link has two definitions.
5. **Tests.** One or more `tests/test_<module>*.c` files using
   `tests/bm_test.h`; OS-specific tests under `tests/os/<os>/`. Tests that
   need hardware must skip (and say so) when it is absent or busy, never
   fail. Tests write only under `bm_test_tmpdir()`.
6. **`tests/test_engine.c` defines the six realtime entry points itself**
   (link-time spies). Do not call other functions of the mixer, recorder,
   playback or automation modules from that file.
7. **Done means** `make test`, `make san` and `make tsan` pass with no
   warnings, with GCC and with Clang (`make CC=clang BUILD=build-clang test`).

Directory layout:

```
Makefile  README.md
docs/            ARCHITECTURE PROTOCOL SESSION_FORMAT UI_STYLE HOST, notes/
include/breadmix/  every public header (bm_*.h)
src/core/        ring, control queue, insert chain, model, utilities      [1]
src/os/posix/    platform layer for Linux and macOS                       [1]
src/os/linux/audio/   ALSA PCM backend                                    [a]
src/os/linux/midi/    raw MIDI backend                                    [f]
src/os/macos/audio/   CoreAudio backend
src/os/macos/midi/    CoreMIDI input backend
src/os/macos/privacy/ Objective-C microphone consent adapter and usage plist
src/backend/     dummy audio + MIDI backends, backend registry            [1]
src/resample/    resampler, drift corrector                               [a]
src/mixer/       mixer                                                    [b]
src/recorder/    recorder, RF64, recovery                                 [c]
src/json/ src/session/ src/server/                                        [d]
                 (src/session/: also the edits of a take, deleting takes)
src/midi/ src/automation/                                                 [f]
src/playback/    disk streaming, automation log reader                    [g]
src/transport/   transport states, source fades                           [g]
src/arrange/     peak cache, automation queries, their threads            [i]
src/render/      offline renderer: a take's mix, as playback plays it     [r]
src/export/      WAV / MP3 files of takes, their thread                   [x]
src/fx/          built-in effects, the insert processors                  [fx]
src/engine/      realtime engine (engine.c), controller (app.c)           [1 → h]
src/daemon/      breadmixd main()                                         [1 → h]
web/             the UI page                                              [e]
tests/           bm_test.h, test_*.c, os/<os>/test_*.c
tools/           soak and maintenance scripts                             [h]
```

The Makefile selects the OS directories by `uname`: Linux and Darwin both
use `src/os/posix/` plus their own adapters. `src/os/windows/` is planned.

## 15. The server (phase d)

One thread, non-blocking sockets, `bm_socket_poll` with a short timeout as
its clock. Everything that changes state goes through `bm_app`. Besides
`bm_app` the server uses only: the read-only listings `bm_session_list` and
`bm_session_list_takes` (its own module; no state involved), `bm_json`, the
platform layer, plain file reads under the web root and under the open
session's directory (`/api/takes/<n>/automation.mid`), the names of folders
for the page's folder picker (`dir.list`, `src/server/dirs.c`), `bm_arrange`
(section 18) and `bm_export` (section 19). It never calls the
engine, a backend, the mixer, the recorder, playback, MIDI or automation.

What `bm_app_poll` hands it and what it broadcasts: `BM_APP_EVT_STATE` →
`state`; `_PARAM` → `param`; `_TRANSPORT` → `transport`; `_MIDI` → `midi`;
`_NOTICE` → `notice`; `_TAKES` → `takes` (list them again); `_DEVICES` →
`devices` (enumerate again). Error codes come from `bm_err_code`.

- Per tick: accept, read, parse; for each complete WebSocket message call the
  matching `bm_app_*` function; `bm_app_poll` → broadcasts;
  `bm_app_read_meters` → keep only the newest snapshot → one binary frame per
  client at most 30 times a second; once a second a `status` message.
- A slow client never blocks the others and never grows memory without
  bound: meter frames are dropped, not queued, when its send buffer is not
  empty; `param` messages waiting for the same parameter are replaced by the
  newest; beyond a limit the client is closed.
- Limits and security (PROTOCOL.md): binds `127.0.0.1` unless told otherwise
  (`--bind`; there is no password), checks `Host` and `Origin`, caps on
  header size, message size and client count.

## 16. Testing and soak

- `make check` (after every fix, and before merging): lint, the smoke suite
  of `tools/test/smoke.list` and the tests of the modules the working tree
  changed; `make smoke` only the suite; `make check-plan` the scope a change
  needs and the command to run. Which command when, the workflows
  covered and the routing: [TESTING.md](TESTING.md).
- `make test`: lint, every `tests/test_*.c` and `tests/os/<os>/test_*.c`
  binary, then `breadmixd` for ten minutes of 16-track audio in fast mode.
  The tests that open a real sound card (`tests/os/linux/test_alsa.c`) skip,
  saying so, when the card is missing or held by another program; one of
  them plays quiet tones and listens for them, and only when
  `BM_HW_TONE_DB` is set. The ALSA backend is tested on three levels: on
  simulated cards behind its table of PCM operations (`test_alsa_sim.c`),
  on a fake kernel behind its system calls (`test_alsa_kernel.c`, which
  also records takes through `bm_app` while cards are unplugged), and on
  the machine's cards. Longer runs on real cards are made with the scripts
  in `tools/hw/` (`docs/notes/hardware.md`).
- `make san` (AddressSanitizer + UBSan) and `make tsan` (ThreadSanitizer)
  run the same. The two-thread tests of the ring, the control queue, the
  engine and the controller exist for `tsan`.
- The mixer's tests run with the rest: `tests/test_mixer.c` (exact values),
  `tests/test_mixer_bench.c` (prints the cost of one block for 64 tracks and
  8 buses at every block size and rate; `BM_BENCH_MS` for longer runs) and
  `tests/test_mixer_soak.c` (two hours of audio through the dummy backend,
  the engine and the mixer with random changes, six minutes under a
  sanitizer; `BM_SOAK_HOURS=24 BM_SOAK_TRACKS=64` for a long one). The soak
  asserts no NaN, Inf or denormal in the output and the meters, no slowdown
  on denormal input, and no drift: at every checkpoint a mixer made from the
  parameter values alone must produce the same bits.
- `make soak`: eight hours of 16 tracks through the dummy backend in fast
  mode. In phase 1 this exercises the engine, queues and controller (about
  half a minute on the development machine). Phase h extends it to record to
  disk with the `counter` signal, throttled by the recorder's ring, and to
  verify the files sample for sample, past the 4 GiB RF64 switch.
- `make test-long`: the recorder's long tests. A take of 8 h 20 min and 16
  tracks (14 mono, 2 stereo) recorded through the engine with the `counter`
  signal, throttled by the recorder's ring, every file past the 4 GiB RF64
  switch, verified sample for sample (78 GB, written under `LONG_TMP` and
  removed); hundreds of `kill -9` runs with recovery; the full-disk tests
  on a real 32 MiB file system. `make test` runs the same test binaries in
  their short form.
- The MIDI and automation tests: `test_midi_parser` (with a fuzz run),
  `test_midi_control`, `test_rawmidi` (the Linux thread on named pipes),
  `test_automation_log`, `test_automation_mid`, `test_midi_e2e` (learn and a
  take over the real WebSocket), `test_automation_replay` (a replayed log
  gives the recorded mix bit for bit), `test_automation_kill` (kill -9 and
  recovery). `test_automation_long` is in `make test-long`: eight hours of
  5100 moves a second on 51 parameters with the recorder running, every
  record checked (70 GB on the disk meanwhile); `make test` runs two minutes
  of it.
- The whole daemon as one product (phase h): `test_integration` (to the
  sample), `test_integration_kill` (`kill -9` of `breadmixd`, a full disk under
  it), `test_integration_long` (8 h 20 min, 16 tracks, in `make test-long`),
  `tests/os/linux/test_rt_faults` (the audio thread takes no page fault), and
  `tests/web/acceptance.mjs` (the page on a real daemon). Results:
  `docs/notes/integration.md`.
- Tests that write large files use `BM_TEST_TMPDIR` to choose the disk.

## 17. Decisions taken in phase 1

These go beyond, or interpret, the product brief. Change them deliberately,
not by accident.

1. **Tracks are mono or stereo.** The brief says "takes a sound card input";
   stereo sources (keyboards, stereo pairs) need two. A stereo track uses two
   adjacent channels of one device, records one 2-channel file, and its pan
   is a balance.
2. **A track also feeds the master directly** (`to_master`, default on), as on
   any mixer. With it off the brief's literal routing (tracks → buses →
   master only) is obtained.
3. **Send *k* feeds bus *k*.** The number of sends per track is the number
   of buses; adding a bus adds a send to every track.
4. **Arm switch per track** (default on). "Records tracks only" is read as
   "every armed track"; all are armed unless the user disarms one.
5. **Pan is automated too**, besides the volume, send, mute and solo the
   brief lists.
6. **The record tap is before the inserts** as well as before the fader, so
   takes are dry and play back through the same (future) effects.
7. **Fader range −60..+12 dB**, −60 meaning off, with the taper
   `position = ((dB + 60) / 72)²` shared by UI, MIDI and `.mid` export.
8. **Files start as RIFF/WAVE and become RF64 at 4 GiB**, rather than being
   RF64 from the first byte: short takes open in every program.
9. **Recovery uses no JSON**: marker files plus a private chunk in each track
   file. That keeps the recorder (c) independent of the JSON code (d).
10. **Takes.** A session holds numbered takes; each record pass creates one.
    Playback plays one selected take.
11. **No take deletion, no rename and no file export in the protocol** of v1
    (deleting hours of recordings should not be one WebSocket message away).
    Since then takes can be deleted (`take.delete`) and exported
    (`export.start`, section 19); renaming is still out.
12. **No lock file.** One daemon per machine is enforced by the listening
    port. This does not hold for two daemons on different ports (`--port`): see
    ROADMAP.md, "Known problems".
13. **PipeWire is not negotiated with** (that would need D-Bus). A device it
    holds is reported busy; see HOST.md.

Taken in phase b (the mixer):

14. **Solo is additive across tracks and buses** (section 5.1): a soloed
    bus is heard with everything that feeds it and silences the dry tracks;
    a soloed track keeps the buses it feeds. Phase 1 had the buses solo
    among themselves only, which left the dry tracks audible under a soloed
    bus.
15. **Signals below −300 dBFS are silence** (section 5), instead of setting
    a flush-to-zero CPU mode: portable, and it also stops NaN and Inf.
16. **Replayed automation is sample-accurate** (sections 5.2 and 6); live
    changes stay on block boundaries.
17. **The meter snapshot carries RMS and clip counts** besides the peaks.
    Version 1 of the binary meter frame still sends the peaks only.
18. **Strips fade in** over 10 ms when they are added, the master over 20 ms
    when the engine starts, and a removed bus fades out. (A removed track
    fades too since phase g: see the end of section 5.)

Taken in phase f (MIDI and automation):

19. **A controller move takes its own short lock** (section 8) and never
    waits for an operation in progress.
20. **Learn and mapping rules** for the edge cases are in PROTOCOL.md, 5.5:
    the last one learned wins on both sides; no pick-up mode; mute, solo and
    pan can be learned too, switches are on from 64.
21. **The `.mid` ignores the mappings**: every parameter has a fixed
    controller, every strip its own MIDI track (SESSION_FORMAT.md, 7).
22. **The event log keeps every change**, also several in one block. 24 bytes
    for each: a session with constant movement on 51 parameters writes 5 % of
    the size of its audio.

Taken with groups:

23. **A group is a bus with a role**, not a new kind of strip: the realtime
    tables, the meters, the automation, MIDI, the take's mix and the
    protocol's `t: "bus"` serve it unchanged. Its members' main outputs feed
    it in place of the master; it takes no sends.
24. **Group mute is a bus mute; group solo solos the members** (5.1, 5.3):
    muting a group leaves its members' sends (their reverb) on, as on a
    console; soloing it is soloing its members, with their reverb.
25. **Flat and by id.** No group in a group, and a side-chain keys a bus,
    group or the master by a track only (12.1); membership is
    stored per track as a group id, independent of the page's layout.

## 18. The arrangement view (phase i)

`bm_arrange.h`; formats in SESSION_FORMAT.md 11, routes in PROTOCOL.md 9.

```
 recorder ─> track files ──┐                          ┌─> cache/peaks/
 automation ─> .bmal log ──┤<── reads ── bm-peaks ────┤
                           │                          └─> index of the log (memory)
 page ── HTTP ─> server ── query ─> bm-view ── reads ─┘  ─ answer ─> server ─> page
```

- **No connection to the recording path.** The realtime thread, the recorder
  and the automation writer do not know this module. It finds out what
  happens from the server's copy of `bm_app`'s events (which session, which
  take is being recorded, whether one plays) and reads the files like any
  other program. The frames it may use of a file being recorded are those
  the file's size shows. What it writes is in `cache/`, with its own file
  handles; every failure there costs a waveform.
- **Disk.** While recording it reads audio that was written a moment ago, so
  from the OS's memory, and writes 0.56 % of the audio's bytes, unsynced. If
  it falls behind (which takes a machine busy with something else) it
  catches up at no more than 1 MiB per track and 200 ms. Missing caches are
  built only while nothing is recorded, and with pauses while a take plays.
- **Waveforms** are a pyramid with a factor of 16: bins of 256, 4096 and
  65536 frames. A query for columns of `2^k` frames reads between 1 and 16
  bins per column from the level below (more only above `k` = 20); below 256
  frames a column it reads the audio, at most 128 frames per column.
- **Automation** is read from the log of SESSION_FORMAT.md 6 alone. An index
  in memory has, per block of 512 records and parameter in it, min, max, last
  value and number of changes: a query uses the summary of every block that
  lies within one column and reads only the blocks a column boundary cuts
  through. Indexes are made when a page first looks, and take 4 % of the log
  with sixteen faders moving all the time (6 % for short logs).
- **The browser** holds tiles of 1024 columns (at most 48 MB) at the one
  resolution that is being looked at, plus an overview of each take, and
  paints them into a pixel buffer itself.
- **One take is shown** (`web/js/arrange.js`): the selected one or the one being
  recorded, from 0. What is selected in it (`web/js/selection.js`) can be
  deleted. The layout lists the cuts per track (`take_refresh` reads
  `edits.json`), and the page draws the clips between them; the peak cache does
  not know about cuts.
- **Other editing** (moving clips, drawing automation, overdubs) is not
  built. Its places: `pos` of a take comes from one spot
  (`answer_layout` in `arrange.c`), the page gets positions only from there,
  and automation lanes are addressed by strip and parameter ids. A layout
  that is stored in `session.json` would replace the first; nothing else
  assumes that takes lie end to end, except that the ruler shows no gaps.

## 19. Exports

`bm_export.h`, `src/export/`, `src/server/export_routes.c`; routes and
messages in PROTOCOL.md 10, files in SESSION_FORMAT.md 13.

```
 page ── export.start ─> server: checks the take, copies the mix ──> bm_export (queue)
                                                                          │
     bm-export thread: per file one renderer (bm_render.h) ── 4096 frames ─┤
                       clip count, peak ─> WAV (bm_rf64 writer) / MP3 (LAME)
                       .part directory ─> sync ─> export.json ─> rename
 page <── exports (≤ 4/s) ── server <── revision                          │
 page ── GET /api/exports/<id>/<file> ── server: one file, 64 KiB at a time
```

- **Nothing realtime.** The renderer is a mixer of its own over the take's
  files, run by the `bm-export` thread at normal priority; the audio thread,
  the recorder and bm_app never wait for it and are never called by it. The
  mix it renders is a copy made on the server thread at `export.start`
  (`bm_export_snapshot`: model, take mix, muted lanes, automation replay).
  Downloads are sent by the server thread from the disk like any file.
- **Bounded memory.** Per job: the request and the copy of the mix (60 KB),
  one renderer per file (bm_render.h states its size: about 1 to 2 MiB for
  the master), one chunk of 4096 stereo frames, and per file a writer (the
  RF64 writer's 1 MiB buffer, or 11 KB for LAME and LAME's own state). The
  length of the take changes none of it. At most 8 jobs wait and 32 are
  remembered.
- **Disk.** Before a job starts its estimated size plus 1 GiB must be free
  (`BM_EXPORT_RESERVE`, so that an export never takes the room of a
  recording); every second, what remains plus half of that. While a take is
  recorded an export writes at most 16 MiB/s. A full disk, a read or write
  error, a renderer that fails or a cancel remove the `.part` directory: no
  half file is ever under a final name, and what a crash leaves is removed
  by the next export.
- **No paths from clients.** The directory and file names are made by the
  export from numbers and track names reduced to `[A-Za-z0-9._-]`; a
  download is found by export id and one of its file names, in the open
  session only.
- **MP3** uses the required, dynamically linked LAME 3.100 library. The build
  checks the archive checksum and builds the shared library offline. The private
  library name avoids system LAME; the daemon resolves `lib/` relative to its
  executable (`@loader_path` on macOS, `$ORIGIN` on Linux). `make dist` ships
  the library, complete upstream source archive, and LGPL notices.
- **The renderer** (`bm_render.h`, phase r) is a separate module; the export
  uses it through `export_render.c`, which the Makefile builds against it only
  when `src/render/` is in the tree (`-DBM_HAVE_RENDER`). Tests of the export
  give their own `bm_export_source`, so neither waits for the other.
- **Stems.** A track's stem is its own post-fader, post-pan output as it
  reaches the master directly (or its group: 5.3), gated by mute and solo
  exactly as in the mix (a track silenced by another's solo is silent; a
  soloed track is heard, and so is a member of a soloed group). Its sends,
  the buses, its group's fader, balance, mute and inserts and the master
  fader are not in it. The stems of the tracks that feed the master sum to
  the master's direct part before its fader; those of a group's members to
  the group's input. Groups have no stem of their own, as buses do not.

