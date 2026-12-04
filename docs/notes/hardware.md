# Phase 4b: the Linux backends on this machine's sound hardware

What was found when the ALSA audio backend and the raw MIDI backend were run
on the real devices of the development machine on **2026-12-03**, what was
fixed, and what could not be verified here. The scripts are in `tools/hw/`,
the tests in `tests/os/linux/`; every number below can be made again with
them (section 9).

The short version:

- The machine has **two HDA cards and nothing else**: no USB sound card, no
  MIDI device, no loopback module. One device has inputs (the laptop's own
  codec, 2 in / 2 out); eight more are HDMI outputs with no monitor behind
  them. So the 16-track, several-USB-cards case this program is for **could
  not be run on hardware here**. What could: one duplex device, playback-only
  masters with 8 channels, and two real clocks (the graphics card's HDMI as
  clock master with the codec's inputs through the drift resampler).
- The user may open every device (group `audio` and a logind ACL).
- PipeWire leaves the devices closed while nothing plays, so the daemon can
  simply open them; when PipeWire has one, the daemon says so (section 4).
- Realtime priority is not permitted for this user, and all numbers are at
  normal priority.
- **Found on the cards and fixed**: without realtime priority the codec had
  4 xruns in half an hour, and a second card's drift corrector started
  again every few seconds as soon as the machine was busy (184 times in 8
  minutes). The backend now keeps 12 ms in hand when it gets no realtime
  priority (section 3.3); after that, no xrun and no resync in any run,
  busy or not.
- **Found by fault injection and by reading, and fixed** (each with a test
  on a fake device): a card that opens but does not work stopped the
  engine's clock; nobody told the user that a card had gone; a card the
  user may not open was not even listed; "busy" was all the page said;
  an output-only master could gain latency (sections 3.4, 4, 6).
- What is right as far as it could be checked: the negotiated parameters
  (against `/proc/asound`), the sound (three quiet tones out of the
  loudspeakers and back through the microphones: no frame slipped), the
  drift between the two cards (−2.2 ppm by the corrector, −2.5 ppm by
  the cards' clocks against the machine's; +0.2 ppm where both devices are
  on one clock, section 5), an hour's take of 8 tracks (section 8).
- What could not be checked at all: MIDI, USB cards, 24-bit sample formats,
  more than 2 inputs, a real unplug, realtime priority (the list is in
  section 11).

## 1. What is there

Read from `/proc/asound`, `/dev/snd`, `getfacl`, `wpctl` and `amixer`
(reading only). Nothing was installed, no module was loaded, no mixer
control was written, `sudo` was not used.

```
 0 [NVidia ]: HDA-Intel - HDA NVidia         (snd_hda_intel, PCI 02:00.1, the graphics card)
 1 [PCH    ]: HDA-Intel - HDA Intel PCH      (snd_hda_intel, PCI 80:1f.3)

00-03, 00-07, 00-08, 00-09: HDMI 0..3 : playback 1
01-00: ALC287 Analog       : playback 1 : capture 1
01-03, 01-07, 01-08, 01-09: HDMI 0..3 : playback 1
```

| Device id | Capture | Playback | Notes |
|---|---|---|---|
| `alsa:PCH:0` | 2 ch; S16_LE, S32_LE; 44100, 48000, 96000, 192000 Hz | 2 ch; S16_LE, S32_LE; **48000 Hz only** | Realtek ALC287. One substream per direction. The capture source is the laptop's **digital microphone pair** (codec pin 0x12), the playback goes to the **built-in loudspeakers** (switched on, at 100 %). |
| `alsa:PCH:3/7/8/9` | none | 2..8 ch; S16_LE, S32_LE; 32000..192000 Hz | Intel HDMI; `monitor_present 0` on every pin: nothing is heard. Same controller, so the same clock, as `PCH:0`. |
| `alsa:NVidia:3/7/8/9` | none | 2..8 ch; S16_LE, S32_LE; 32000..192000 Hz | The graphics card's HDMI; no monitor either. A controller, and a clock, of its own. |

- **No USB audio device** (`lsusb`: hubs, camera, Bluetooth, keyboard
  controller), though `snd_usb_audio` is loaded. So: no S24_3LE and no S24_LE
  card, no card with more than 2 inputs, no card that refuses the block as
  its period, no card that can be unplugged.
- **No raw MIDI device**: no `/dev/snd/midiC*D*`, no "raw midi" line in
  `/proc/asound/devices`. The sequencer has only the kernel's `Midi Through`
  and PipeWire's clients; BreadMix does not use the sequencer.
- **`snd-aloop` and `snd-virmidi` are not loaded**, and loading a module
  needs root.
- **Permissions.** Every node under `/dev/snd` is `root:audio 0660` with an
  ACL entry `user:azero:rw-` (from logind, for the session at the seat), and
  the user is in the group `audio` as well. The daemon opens them without
  privileges. What happens when neither holds is in section 6.3.
- **Mixer state as found** (not touched): `Capture` +30 dB and `Internal Mic
  Boost` +30 dB on the microphone, `Speaker` on at 0 dB, `Master` −13.5 dB,
  `Headphone` off. With 60 dB of gain the microphones' signal is mostly the
  laptop's own fan (a line at 48 Hz and its neighbourhood) and it **clips**:
  section 3.

## 2. Realtime scheduling

Not available to this user: `ulimit -r` is 0 (no `rtprio` entry in
`/etc/security/limits.conf`, no `limits.d`), `ulimit -l` is 8 MiB, and
`rtkit-daemon` is not running. `breadmixd` therefore runs its audio thread at
normal priority (`SCHED_OTHER`), says `audio thread normal priority` in its
last line, and the page shows "Realtime: no" with a badge. Every measurement
in this file is at normal priority, on a machine that did little else.

How a user gets it (none of this was done):

- a file `/etc/security/limits.d/audio.conf` with
  `@audio - rtprio 95` and `@audio - memlock unlimited`, and a new login
  (the daemon asks for `SCHED_FIFO` at 70 % of the range and locks its
  memory when the limit allows it); or
- for a daemon started by systemd: `LimitRTPRIO=95` and
  `LimitMEMLOCK=infinity` in its unit.

rtkit would not help as it is: asking it for realtime priority is a D-Bus
call, and BreadMix speaks no D-Bus (no libraries). PipeWire gets its own
priority that way; BreadMix needs the limit.

## 3. Each device through the daemon

### 3.1 What is negotiated

`breadmixd --backend alsa --device <id>` at its defaults (48000 Hz, block
256, 24-bit files), against `/proc/asound/card*/pcm*/sub0/{hw,sw}_params`
while it ran (`build/hw/*.proc`):

| Device | The daemon's log | The kernel |
|---|---|---|
| `alsa:PCH:0` | `2 in (S32_LE, of 2), 2 out (S32_LE, of 2), 48000 Hz, period 256, buffer 4096, linked` | capture and playback: `S32_LE`, 2 channels, `48000 (48000/1)`, `period_size 256`, `buffer_size 4096`, `avail_min 256`; both have the same `trigger_time` to the nanosecond (the link) |
| `alsa:PCH:3` | `0 in, 8 out (S32_LE, of 8), 48000 Hz, period 256, buffer 4096` | `S32_LE`, 8 channels, 48000, 256 / 4096; `avail_min` = buffer − prefill (the thread is woken when the queue is down to the prefill) |
| `alsa:NVidia:3` | the same | the same |

They agree everywhere. The same for one HDMI device (`alsa:NVidia:7`, 8
channels, S32_LE) at each of 32000 / 128, 44100 / 256, 48000 / 64,
48000 / 1024, 96000 / 256 and 192000 / 512 (rate / block), six seconds
each: the kernel has the rate, the block as period and 16 periods of
buffer each time, and no xrun.

- **Sample formats.** Both cards offer `S16_LE` and `S32_LE` only. The
  backend takes the widest by itself; `hw_formats` in
  `tests/os/linux/test_alsa.c` narrows the choice and runs the codec once
  as each (results below). 24 bits in three bytes (`S24_3LE`, what USB
  cards have) and in four (`S24_LE`) **do not exist on this machine**; they
  run on the fake kernel (`kernel_formats`: each format alone, the widest
  of several, a format BreadMix does not speak beside one it does) and on
  the simulated cards, with a counter as the signal so that a byte out of
  place shows. Not verified on a device.
- **Rates.** The codec captures at 44100, 48000, 96000 and 192000 Hz but
  plays at 48000 only, so as a duplex clock master it runs at 48000 Hz and
  nothing else, and is listed with that one rate. Asking for another gives
  `unsupported`, and the log says what the card has.
- **Different channel counts for capture and playback, capture-only
  cards, more than 2 inputs, a card that refuses the block as its
  period**: not on this machine. On the fake kernel (`kernel_period_rules`:
  a card with a fixed period, one with periods of whole milliseconds, one
  with a small buffer) and the simulated cards (`sim_one_direction_masters`).
  Playback-only masters are real here (HDMI) and work.
- **Latency reported.** With the block at 256 and no realtime priority
  (3.3): output 1024 frames (21.3 ms: the prefill), the master's inputs
  256 (one block), the inputs of a further card 1112 frames (23.2 ms: its
  drift buffer and the filter). With realtime priority it would be 512,
  256 and 664. This is what the backend buffers; what the converters add
  is not known to ALSA and not in the figure (measured in 3.5).

### 3.2 Half an hour and more on each

All at 48000 Hz, block 256 (5.33 ms), 24-bit files, normal priority (no
realtime, section 2), master muted. "Block time" is what the audio thread
needs for one block (read, engine, write); "block to block" is the time
from one block to the next, nominally 5.33 ms: what is above that is how
late the thread came.

| Run | Devices | Length | xruns | Block time: mean / 99.99 % / worst | Block to block: 99.99 % / longest |
|---|---|---|---|---|---|
| A | `PCH:0` duplex, take of 2 tracks, **4 ms slack (as it was)** | 1863 s | **4** | 25 µs / 262 µs / 2.88 ms | — / 8.42 ms (without the four gaps that were xruns) |
| A | `PCH:3`, 8 outputs, 4 ms slack | 1863 s | 0 | 22 µs / 49 µs / 1.11 ms | — / 10.62 ms |
| B | `NVidia:3` master + `PCH:0` inputs, take of 2 tracks | 1309 s | 0 | 32 µs / 360 µs / 2.55 ms | 10.49 ms / 13.04 ms |
| S | `PCH:3`, all 24 processors compiling beside it | 483 s | 0 | 24 µs / 180 µs / 2.27 ms | 10.49 ms / 12.34 ms |
| C | `NVidia:3` master + `PCH:0` inputs, take of 2 tracks; the last 4 minutes with the compiler, the test suite and both sanitizer builds beside it | 1926 s | 0 | 27 µs / 213 µs / 1.93 ms | 9.44 ms / 15.59 ms |
| C | `PCH:3` at the same time | 1928 s | 0 | 21 µs / 53 µs / 2.87 ms | 9.44 ms / 12.77 ms |
| D | `PCH:0` duplex, take of 8 tracks, one hour (section 8) | 3663 s | 0 | 28 µs / 107 µs / 0.76 ms | 6.29 ms / 8.50 ms |
| N | `PCH:3` master + `PCH:0` inputs (one clock, section 5), take of 2 tracks | 333 s | 0 | 34 µs / 360 µs / 0.66 ms | 6.29 ms / 6.78 ms |

Runs B to D and N have the 12 ms of 3.3. The engine's load was 0.1 to 0.4 % of
a block (there is nothing to mix with every track muted; the 16-track load
is the integration phase's measurement, on the dummy backend); the "worst"
column is the thread being taken off the processor in the middle of a
block, once or twice in a run. The disk never fell behind (`dropped_blocks` 0, the recorder's
ring at most 2.3 % full in runs A to C, under the compiler's load, and
6.2 % in run D).

### 3.3 Fault: xruns without realtime priority, and resyncs under load

The four xruns of run A came at 1427 s, 1718 s, 1737 s and 1740 s, with the
engine at 0.3 % load: the audio thread was simply scheduled late. One block
in ten thousand comes 4 to 5 ms late on this machine at normal priority,
and the longest wait was 3 to 5 ms in an idle half hour and 7 to 10 ms
with a compiler running (table above). The backend kept **4 ms** in hand:
with a block of 256 the playback queue of a duplex master holds 5.3 ms at
the moment the thread is due, so anything later is an underrun. (An
output-only master is woken a block earlier and had 10.7 ms; its longest
wait in run A was 5.3 ms.)

Worse for a second card: its drift corrector kept half a period (2.7 ms)
for a late capture thread. In run B that was enough while the machine was
idle (13 minutes, no resync) and not at all when a compiler ran beside it:
**184 resyncs in 8 minutes**, each one a dropout of a block or two on that
card's inputs (187 silent blocks in the take's files).

Fixed (commit "alsa: 12 ms in hand instead of 4 when the process gets no
realtime priority"): the backend asks, with a probe thread, whether the
process gets realtime priority; when not, the playback prefill and the
drift corrector's target both have 12 ms of slack instead of 4 ms / half a
period. The price is latency, reported as such (3.1), and only where there
is no realtime priority; the status says "Realtime: no". Runs S, C and D
are the check: no xrun and no resync, with every processor busy for part
of them. `sim_late_threads` in `test_alsa_sim.c` is the test: both threads
8 ms late every 17th and 23rd block (25 xruns and 40 resyncs in 2.5 s
before, none after).

12 ms is a measured figure for this machine and this kernel, not a
guarantee: a thread at normal priority can wait longer (the longest seen
was 10.3 ms late, in run C under load). The remedy that needs no slack is
the realtime limit of section 2; **with realtime priority nothing could be
measured here**.

### 3.4 Other faults found on the way

- **An output-only master could gain latency** (commit "alsa: a master
  without capture writes only when its queue is down to the prefill"):
  after a wake-up for another reason than the queue (a signal) it wrote a
  block that then stayed in the queue for good. Not seen on the cards
  (their queue stood at 500 to 540 frames after ten minutes); found by
  reading, tested on the fake kernel with forty signals.
- **The numbers were not there to be had**: the backend now measures its
  own thread (commits "alsa: the audio thread measures its own timing" and
  "… the time from block to block, and how late an xrun was found") and
  logs the line the table above is made of when the stream stops.
- **"Why not" was not said**: a failed open now names the card, the side
  (capture or playback) and what the card has instead (commit "alsa: the
  log says why a device could not be opened"); the page gets words for
  the code (section 4).

### 3.5 Is the sound right?

There is no cable from an output to an input. What the hardware gives: the
microphones hear the laptop's own loudspeakers, and they hear its fan.

- **By tone** (`hw_round_trip`, `BM_HW_TONE_DB=-40`: three tones near 2.9
  kHz, together at −40 dBFS, for 20 s; with the mixer as found that is
  barely audible at the keyboard). The tones came back at −37.6 dBFS, 21 dB
  above the noise beside them. Their phase against the engine's frame
  counter, over 55 windows of 16384 frames, moved by at most 0.33, 0.34 and
  0.44 rad, where one frame is 0.37 rad: **no frame was lost, repeated or
  out of place on the way out and back in 18.8 s**, and no block (a block
  of 256 would turn the first tone by a quarter of a circle). The round
  trip took 117, 158 and 176 frames (2.4 to 3.7 ms) more than the reported
  output latency in three runs: the converters and their filters, and the
  scatter of a measurement in fan noise. At −50 dBFS, with the fan at full
  speed, the tones were 6 dB above the noise and the test declined to judge.
- **By the files** (`wavstat.py`, the 31-minute take of run A and the
  32-minute take of run C): RIFF, 24-bit, all tracks of a take the same
  length to the frame; no run of zeros longer than 2 samples, no silent and
  no repeated block; the step from one sample to the next is the same at
  block borders as anywhere else (ratio 0.9995 to 1.003: **no click at
  period borders**); DC at −59 dBFS and below. The level says something
  about the mixer, not about BreadMix: with `Capture` and `Internal Mic
  Boost` at +30 dB each the microphones sit at −6 to −1.5 dBFS RMS on fan
  noise and **8 to 18 % of all samples are at full scale**. That clipping
  happens in the codec; the same numbers come from each sample format
  (`hw_formats`: −1.3 dBFS RMS as S32_LE and −2.6 as S16_LE, a moment
  apart; a mistake in a format's scaling would be 48 or 96 dB).
- **Channel order**: not verifiable by signal (two microphones 2 to 5
  samples apart that hear the same fan). On the fake kernel and the
  simulated cards every channel carries its own counter, and a swap fails
  the test.
- **The four xruns of run A cannot be found in its files** by these means:
  a gap of a few milliseconds in fan noise looks like fan noise. The
  recorder's contract is that the gap is in the file as it was heard.

## 4. The sound server

PipeWire 1.6.11 with WirePlumber runs in the user's session (`pipewire-pulse`
is not active, there is no PulseAudio and no JACK). It knows both cards; its
default sink and source are the codec (`alsa:PCH:0`).

**While nothing plays or records through it, PipeWire has the devices
closed** (`/proc/asound/card*/pcm*/sub0/status`: `closed`): WirePlumber
suspends a node a few seconds after its last stream ends. So the daemon
opens the card without anybody being asked, and every run in this file was
made that way, PipeWire untouched. While BreadMix has the card, PipeWire
cannot open it: a desktop sound then does not play (it is not queued, and
PipeWire is not harmed).

**When PipeWire has the card**, the other way round. Tried with a stream of
digital silence (`pw-play --volume 0` of a silent file), which made PipeWire
open the codec's playback device (`state: RUNNING`, `owner_pid` = pipewire):

- `breadmixd --list-devices` shows `alsa:PCH:0 … [busy]`, the page's device
  list has `"busy":true` ("in use by another program" beside the device).
  The capture side was free and could still be asked, so the channel counts
  are right; had both been taken it would be listed as stereo (a-alsa.md).
- Starting the engine on it fails with `busy`. The log says which side:
  `alsa: alsa:PCH:0 (HDA Intel PCH: ALC287 Analog): its playback is in use
  by another program. If that is the desktop's sound server (PipeWire,
  PulseAudio), stop what plays or records there, or switch the card's
  profile to "Off" in its mixer (pavucontrol; with PipeWire also: wpctl
  status, then wpctl set-profile <card number> 0)`.
- **In the page this was not clear, and was fixed**: `engine.set` answered
  `{"code":"busy","msg":"busy"}` and the page showed "Audio settings: busy"
  (its own wording for the code is used only when `msg` is empty, which it
  never was). Now `msg` is "another program is using the sound card. If it
  is the desktop's sound server (PipeWire), stop what plays there or set
  the card's profile to Off in its mixer", and `access`, `not_found` and
  `unsupported` have words too (commit in `src/server/commands.c`, phase
  d's file). When the engine was running on another card it goes on running
  there, as PROTOCOL.md says.

**Asking PipeWire to let go of a card, and giving it back.** What was done,
exactly, with the silent stream still playing:

```sh
wpctl status                       # Audio > Devices: "46. 800 Series Chipset Family Audio Context Engine (ACE) [alsa]"
pw-cli enum-params 46 Profile      # index 1, "output:analog-stereo+input:analog-stereo": remember it
pw-cli s 46 Profile '{ index: 0, save: false }'     # profile "off": PipeWire closes the card
#   /proc/asound/card1/pcm0p/sub0/status: closed; wpctl status: no sink, no source
#   breadmixd --list-devices: alsa:PCH:0 ... [default], and it runs on it
pw-cli s 46 Profile '{ index: 1, save: false }'     # the card is PipeWire's again
#   wpctl status: the sink and the source are back, both the default, volumes as before
```

`save: false` matters: `wpctl set-profile 46 0` (and the profile menu of
pavucontrol) do the same with `save: true`, and WirePlumber then remembers
"off" for that card in `~/.local/state/wireplumber/default-profile` across
logins. That is the right thing for a user who gives an interface to
BreadMix for good, and the wrong thing for a test: here nothing was saved
(the state directory has no `default-profile` file, before or after), and
the card was given back within the minute.

**What a user has to do**, in order of preference:

1. Nothing, if the card is one PipeWire is not using at the moment.
2. For a card BreadMix should always have (the multi-channel interface): set
   its profile to "Off" in the desktop's mixer once. PipeWire never opens it
   again, and the laptop's own card stays the desktop's.
3. To take the card the desktop uses, for a session: stop what plays, or
   the `pw-cli` line above, and the second one afterwards.

**What the daemon cannot do**: take the card away from PipeWire by itself.
The polite way is the device reservation protocol
(`org.freedesktop.ReserveDevice1` on the session bus, which makes
WirePlumber close the card and keep away while the name is held); it needs
a D-Bus client, which is a library or a few hundred lines of protocol.
Until then the daemon says what is in the way and what to do, as above.

## 5. Two clocks

Only one device here has inputs, so "several input cards beside a master"
cannot be had. What can: the graphics card's HDMI output (`alsa:NVidia:3`,
a controller and a crystal of its own, no inputs) as the **clock master**,
and the codec's two inputs (`alsa:PCH:0`) as a **further card through the
drift corrector**. Engine, recorder and files then run on the graphics
card's clock, and the microphones are resampled onto it.

Run C, 1926 s (32 minutes), a take of 2 tracks, with the fix of 3.3:

| | |
|---|---|
| Drift the corrector reports (`drift_ppm`, one reading a second, after the first minute) | mean **−2.24 ppm**, standard deviation of a reading 1.7 ppm, all readings within −9.8 … +3.9 ppm; by five-minute stretches: −2.43, −2.57, −2.27, −1.89, −2.10, −2.18 ppm |
| The same, measured without the corrector | `clockwatch.py` on this run and on a run of `alsa:PCH:3` (the codec's controller) at the same time: the graphics card runs **+2.35 ppm** against `CLOCK_MONOTONIC_RAW`, the Intel controller **−0.15 ppm**. Difference **−2.50 ppm**; each figure is good to about 0.3 ppm over half an hour. |
| Resyncs (buffer ran dry or over) | **0**, including the last four minutes with every processor busy |
| xruns on the master | 0 |
| Drift buffer (frames in the ring when the engine takes its block) | between 576 and 1026, target 1088. It climbs by 0.105 frames a second: that is the 2.2 ppm, as the place of the codec's period border slides through the master's block. The ring's content is by design the target less what the card has captured but not yet handed over (0 to 256 frames) and less the block being taken; it wraps every 256 frames (about 40 minutes at this drift), it does not run away. Run B shows the same from 119…388 to 177…446 with the old target of 640. |
| Latency of those inputs, reported | 1112 frames (23.2 ms); 664 with realtime priority |
| The files | both 92159488 frames (1919.99 s), no silent or repeated block, no run of zeros, no step at block borders (0.9995, 1.0017) |

So the measured drift is right to the accuracy this machine can check it
with (0.3 ppm), the ratio follows it without wandering (the corrector's
integral term *is* the reported figure), and nothing over- or underflowed in
32 minutes. Run B before the fix: 13 minutes idle with −2.12 ppm and no
resync, then 184 resyncs in 8 minutes of compiling (3.3).

**The null test** (run N, 333 s, a take of 2 tracks): `alsa:PCH:3` (HDMI)
as the master and the codec, `alsa:PCH:0`, as the further card. Both hang
on the Intel controller and so on one clock: the drift is 0, whatever the
corrector says beyond that is its own error. It said **+0.16 ppm** (mean of
271 readings after the first minute; standard deviation of a reading
2.1 ppm, all within −5.2 … +5.6 ppm; by 90-second stretches +0.43, +0.03
and +0.08 ppm). No resync, no xrun; the buffer stood at 582 to 847 frames,
in two places 256 frames apart (presumably the codec's period border lies near
the master's wake-up and a reading falls on either side of it; that was not
looked into). The files are both 15840000 frames (330.000 s), no silent or
repeated block, no run of zeros, no step at block borders (1.0028, 0.9997).
Before it has settled the corrector reads further off: −71 … +231 ppm in the
first seconds, the last reading beyond ±20 ppm after 18 s, the last beyond
±10 ppm after 24 s (231 ppm is 0.4 cent of pitch). So of the −2.2 ppm of
run C at most a few tenths can be the corrector's own error.

What a hand-made check adds: `hw_two_cards` in `test_alsa.c` runs this pair
for 10 s in every `make test` on a machine that has the cards.

**Not verified here:**

- **Alignment of tracks from two cards against each other by signal.** It
  needs one sound in the inputs of both cards, and only one card has
  inputs. What is verified is each half: the corrector's delay is constant
  and reported (its buffer is steered on time stamps, not on its content),
  on the simulated cards a tone through a card 400 ppm off arrives
  whole (`sim_two_cards`), and `test_resample_drift.c` measures the delay
  through the corrector against the reported latency by demodulating a
  tone, to a thousandth of a frame.
- **Drift of the size USB cards have.** These two crystals are 2.5 ppm
  apart; 20 to 100 ppm is common between USB interfaces. Larger drifts run
  on simulated cards only (±400 ppm) and in `test_resample_drift.c`.
- **More than one further card, a further card with more than 2 inputs, a
  further card on USB** (whose time stamps come in bursts of a microframe
  and are noisier than HDA's).
- **Hours.** 32 minutes is what was run with two clocks. The buffer's
  slow sawtooth above did not complete one turn in that time.

## 6. A card that goes away

A cable cannot be pulled from here, the machine has no card that can be
pulled, and unbinding a driver in sysfs is for root. So this was done by
reading the code against what the kernel does, and by fault injection on a
**fake kernel**: `alsa_kernel.c` now makes its system calls through a table
(`alsa_sys`), and `tests/os/linux/test_alsa_kernel.c` puts a small kernel
there whose streams have the kernel's states and whose every call can be made
to fail with any errno, once or for good. (`test_alsa_sim.c`, from phase a,
replaces the layer above and never ran `alsa_kernel.c`.)

### 6.1 What each error does

What the kernel does on a disconnect (`snd_card_disconnect`, by reading; not
seen here): the file operations of every open descriptor of the card are
replaced, so that from then on every ioctl answers `ENODEV` and `poll` gives
`POLLERR | POLLNVAL` at once; a sleeping `poll` is woken. A transfer that
was already inside the PCM code can still answer `EBADFD` once.

| Where | `EPIPE`, `ESTRPIPE`, `EBADFD`, `EIO` | `ENODEV`, anything else | `EINTR` | `EAGAIN` |
|---|---|---|---|---|
| read, write | recover in place: drop, prepare, prefill, start; one xrun counted, the next block flagged | the card is gone | the call is made again | nothing moved: for a block that `poll` announced, treated as an xrun |
| status | the same; so is any state but RUNNING and PREPARED (XRUN, SUSPENDED after a resume, SETUP) | gone; so is the state DISCONNECTED | | |
| prepare, start (inside a recovery) | the recovery failed: gone | gone | made again | |
| drop | ignored (the prepare that follows decides) | ignored | made again | |
| `poll` | — | `POLLNVAL`, or an error of `poll` itself: gone. `POLLERR`: the status that follows says which | "look at the stream" (was: a timeout, see 6.2) | |
| `poll` timing out | 200 ms without a block, five times: restart the stream; a master that needs a third such restart is gone | | | |
| open, HW_PARAMS, SW_PARAMS | `EBUSY` / `EAGAIN` → `busy`, `ENOENT` / `ENODEV` / `ENXIO` → `not_found`, `EACCES` / `EPERM` → `access`, `EINVAL` → `unsupported`, others → `io`; nothing stays open | | | |

"Gone" means: the realtime thread stops touching the streams and hands the
device to the supervisor thread (normal priority), which closes them and
tries to open the device again by its id every 250 ms. Meanwhile:

- **A further card**: its inputs are silent (its drift corrector delivers
  silence), nothing else notices.
- **The clock master**: the audio thread runs the engine on the monotonic
  clock at the nominal rate, block after block, with the master's inputs
  silent and its outputs discarded. The frame counter does not stop.
- **A take being recorded goes on**, with silence where the card is missing,
  and ends when the user stops it: files complete, all of one length, the
  `RECORDING` marker removed. This is ARCHITECTURE.md section 10 as phase a
  built it; it was kept (a take with a second card in it is still worth
  having, and a card that is plugged back in continues in the same take).
  If a take should rather *stop* when its clock master goes, that is a
  decision for `bm_app` and one line there (`bm_tp_stop` on the transition).
- **The user is told**: a `notice` (the page shows it as a toast, level "error")
  "Sound card alsa:… (the clock master) stopped responding: nothing is heard
  and its inputs are silent; the take goes on", and "… is back" afterwards;
  the status table shows GONE; the daemon's log has both lines too.
- **It is picked up again** when it is back, by its id (`alsa:<card id>:…`,
  from the card's id string, not its number). It then counts as present only
  after a block of it went through (6.2).
- **Nothing spins and nothing hangs**: with the card gone the whole process
  makes a few system calls a second (measured in the test: fewer than 200 in
  a second, less than 150 ms of CPU), and `stop()` returns within the 200 ms
  a realtime thread waits at most.

What was run on the fake kernel (`build/tests/os/linux/test_alsa_kernel`):

| Test | What it does |
|---|---|
| `kernel_errors_recovered` | `EPIPE`, `ESTRPIPE`, `EIO`, `EBADFD` three times in a row from read, write and status of a running duplex stream; `EINTR` from `poll`; both streams SUSPENDED (a resume). The card stays, an xrun is counted and flagged, the captured count goes on in order. |
| `kernel_unplug_at_every_call` | `ENODEV` first from read, from write, from status, from `poll`, and from everything at once; then the card is back. Present goes false, the descriptors are closed, the engine gets 48000 frames a second of silence, calls and CPU time are counted, the card is taken up again, `stop()` with the card away returns. |
| `kernel_error_storm` | every read (status, start, prepare, write) fails for good, then works again (6.2). |
| `kernel_setup_errors` | each error at open and at the parameters; a card that cannot link its streams. |
| `kernel_take_while_cards_go` | `bm_app`, the engine and the recorder on two fake cards: the further card goes and comes back, the master goes and stays away, the take is stopped with the master away. Two notices that name the cards, files well-formed and of one length, silent where a card was away, the count in order elsewhere, the take as long as the time it ran. |
| `kernel_shutdown_while_master_gone` | the daemon is destroyed while a take records and the master is away: within 3 s, the take finished, not left for recovery. |
| `kernel_formats`, `kernel_period_rules`, `kernel_enumerate` | sections 3.1 and 6.3. |

### 6.2 Faults found this way, and fixed

1. **A card that opens but does not work stopped the engine's clock**
   (commit "alsa: a card that opens but does not work is given up, not
   restarted for ever"). With every read of a running master failing (`EIO`
   or `EPIPE`: a wedged USB card), the audio thread restarted the stream for
   every block, 186 times a second, and the engine got **no block at all**:
   the timeline stood still for as long as the card was in that state. The
   same for a master that the supervisor had re-opened and that then
   delivered nothing: a second of standing still for every try. Now more
   than 8 restarts in a row without a block mean "gone"; a re-opened card is
   on probation (twice its period and 30 ms for a first block), is "present"
   and "back" only when that block went through, and the supervisor waits
   longer before each further try (250 ms doubling to 2 s). Measured on the
   fake kernel with the fault left on: the engine runs at its rate, at most
   a handful of xruns counted in a second instead of 186, and the stream is
   back within 3 s of the card working again.
2. **A signal during `poll` counted towards "the card has stalled"**
   (`EINTR` was returned as a timeout; five timeouts restart the stream). It
   now means "look at the stream". (In the commit that adds the fake
   kernel.)
3. **Nobody told the user** that a card had gone (commit in
   `src/engine/app.c`, phase h's file): the status table had it, the log had
   it, the page said nothing. Now a notice.

### 6.3 A card the user may not open

Every node under `/dev/snd` has the same owner, group and ACL, the control
device too. A user who is not in `audio` and has no session at the seat
(a login over ssh, a service) gets `EACCES` from all of them, so the card
could not even be listed and the daemon said "no audio device found by the
alsa backend". That is how many distributions are set up by default (no user
in `audio`, access by logind's ACL only).

Now (commit "alsa: a card the user has no permission for is listed, and says
so"): the card's devices are read from `/proc/asound/card<n>/id` and
`/proc/asound/pcm`, which everybody may read, and listed as not openable
with "(no permission)" in the name; the log names the group once; opening one
gives `access`, for which the page says "no permission". Tested on the fake
kernel (`kernel_enumerate`); on this machine the user has access, so it was
not seen for real.

### 6.4 Not verified

- **A real unplug and replug**: no card that can be removed, and no
  permission to unbind one. In particular: that the replugged card has the
  same id string (the kernel gives a second card of the same name the id
  `USB_1` while the first is still held open by anybody; BreadMix closes its
  descriptors within 250 ms, a sound server may take longer), and how long
  PipeWire keeps a new card open while it probes it (the supervisor's tries
  get `busy` until then, and go on).
- **Suspend and resume of the machine**: the `SUSPENDED` state and
  `ESTRPIPE` are recovered on the fake kernel; the laptop was not put to
  sleep (another chat was running tests on it).

## 7. MIDI

There is no raw MIDI device on this machine and none can be made without
root (`snd-virmidi`), so **nothing of section 6 of the task could be run on
hardware**: no CC learn from a real port, no running status from a real
device, no device that appears after the daemon started. What exists is what
phase f tested: the MIDI thread on named pipes in a directory of the test's
own (`test_rawmidi.c`: ports appearing and vanishing, refusals, bytes), the
parser with running status and realtime bytes in between
(`test_midi_parser.c`), learn and a take over the WebSocket
(`test_midi_e2e.c`).

`rawmidi_kernel.c` (137 lines, the ioctls) has still never talked to a
device. It was read again against the kernel's interface:

- `SNDRV_CTL_IOCTL_RAWMIDI_INFO` answers `ENOENT` for a device without
  inputs and `ENXIO` for a subdevice that is not there: handled as written.
- `SNDRV_CTL_IOCTL_RAWMIDI_PREFER_SUBDEVICE` is remembered per control
  descriptor and looked up by the opening *thread's* id, so the control
  device has to be opened, and kept open until the `open` of the MIDI node,
  by the same thread: the code does that.
- `open` with `O_NONBLOCK` answers `EAGAIN` when the subdevice is taken:
  mapped to "in use".
- `SNDRV_RAWMIDI_IOCTL_PARAMS` (64 KiB buffer, `avail_min` 1, no active
  sensing) and `SNDRV_RAWMIDI_IOCTL_STATUS` (`xruns` is the number of bytes
  lost since the last call; the kernel clears it on reading): as used.

On errors (reading `rawmidi.c`): a `read` that fails with anything but
`EAGAIN` or `EINTR`, or returns 0, and a `poll` that reports anything but
`POLLIN` close the port; the look that follows drops it if its node is gone
and opens it again otherwise, but not before 2 s if it had failed within a
second of being opened, so a broken port cannot make the thread spin. After
a disconnect the kernel answers `ENODEV` to `read` and `POLLERR | POLLNVAL`
to `poll`, which is this path. Shutdown wakes the thread through its pipe
whatever the ports do. No fault was found by reading; none of it was seen on
a device.

## 8. An hour on one card

Run D: `alsa:PCH:0` as a duplex clock master (2 in, 2 out), 48000 Hz,
block 256, 24-bit files, normal priority, with the 12 ms of 3.3, **8 mono
tracks** armed on its 2 inputs (track 1, 3, 5, 7 on the first, 2, 4, 6, 8 on
the second), one take, 16:08:51 to 17:09:53 local time on 2026-12-03
(`build/hw/D-pch0-hour.*`).

| | |
|---|---|
| Length | 3663.5 s of audio in 3663.49 s, 175847168 frames, 686903 blocks; the take is 3658.6 s (175611648 frames, the same in all 8 files; the rest is the time before and after it) |
| xruns, dropped commands, dropped events | **0, 0, 0** (the daemon's last line); no notice was sent |
| Recorder | `dropped_blocks` 0, `dropped_frames` 0; ring at most **6.2 %** full; 4.21 GB written |
| Block time | mean 28.2 µs, 99 % 41 µs, 99.99 % 107 µs, worst 0.76 ms (of 5.33 ms); the engine's load at most 0.5 % of a block, one block at 14 % |
| Block to block | 99.99 % 6.29 ms, longest 8.50 ms, which is 3.2 ms more than the period; at a wake-up at most 292 frames (6.1 ms) of capture were waiting beyond the block |
| The card's clock | `clockwatch.py` over 3642 s: **+0.14 ppm** against `CLOCK_MONOTONIC_RAW` (run C said −0.15 for the same controller; the two differ by 0.3 ppm, which is what that measurement is good to) |
| Files (`wavstat.py`) | 8 files of 526835072 bytes, RIFF, 24-bit: no silent block, no repeated block, no run of zeros longer than 2 samples, step at block borders against elsewhere 0.998 and 1.001, DC −62.0 and −63.0 dBFS, and about 18 % of all samples at full scale (the mixer's 60 dB of gain, section 3.5) |
| The 8 tracks | the samples of tracks 3, 5, 7, 9 (by file name) are bit for bit the same, and so are those of 4, 6, 8, 10: one block of each input is written to every track that has it. The two inputs differ, as two microphones do (correlation 0.83 at a lag of 2 samples). |

**What ran beside it.** This was meant to be a quiet hour and was not one:
another chat was running tests on the machine. The load was written down
only from the 25th minute on (`build/hw/D-loadavg.log`, a line every 20 s;
108 lines from 16:34:01 to the end of the run): the one-minute load average
(24 processors) was between 0.8 and 19.1, its median 3.4, with `make san`,
`make tsan` and `make test-long` of that chat in the process list. Twice (16:35:21 and 16:43:02) `test_alsa`,
which tries to open this card, was there as well; run D had it open,
and had neither an xrun nor a notice. So the zeros above are for a machine
in use, and the run is not a measurement of an idle one.

This is an hour on **one** clock and with **no resampler in the path**: the
long run of the two-clock path is the 32 minutes of run C (section 5).

## 9. How to make these numbers again

```sh
make && build/tests/os/linux/test_alsa            # the cards: listing, capabilities, formats, 3 s runs
BM_HW_TONE_DB=-50 build/tests/os/linux/test_alsa  # the same, and the round trip by three quiet tones
build/tests/os/linux/test_alsa_sim                # simulated cards behind the PCM operations
build/tests/os/linux/test_alsa_kernel             # a fake kernel behind the system calls

# half an hour on one card, with a take of its inputs (everything muted):
tools/hw/run.sh pch0 8791 "--device alsa:PCH:0" "--tracks 2 --seconds 1800 --record"
# two clocks: an output-only master and the codec's inputs through the drift corrector
tools/hw/run.sh two 8791 "--device alsa:NVidia:3 --extra alsa:PCH:0" "--tracks 2 --seconds 1800 --record"
python3 tools/hw/clockwatch.py 8791 1800 > build/hw/clock.jsonl &   # the master's clock against the machine's
tools/hw/load.sh 240                                                # something for the machine to do meanwhile
python3 tools/hw/wavstat.py build/hw/sessions/pch0/takes/0001       # what is in the files
# an hour on one card, 8 tracks (run D, with clockwatch.py beside it)
tools/hw/run.sh D-pch0-hour 8791 "--device alsa:PCH:0" "--tracks 8 --seconds 3660 --record"
# the null test: one clock on both sides of the drift corrector (run N)
tools/hw/run.sh N2-pch3-pch0 8792 "--device alsa:PCH:3 --extra alsa:PCH:0" "--tracks 2 --seconds 330 --record"
```

`run.sh` writes `build/hw/NAME.daemon.log` (the daemon's last two lines
have the xruns, the block times and the gaps between blocks),
`NAME.jsonl` (every `status` message with the time it came), `NAME.proc`
(the kernel's `hw_params`, `sw_params` and `status` of every open stream,
two seconds after the start) and `NAME.summary`. `hwrun.mjs` mutes the
master and every track before anything else; nothing is played.

## 10. Interface gaps noted before the macOS backend

These are historical design notes from the Linux hardware pass, not current
Mac setup or validation. The macOS backend checks consent before explicit
capture setup, uses CoreAudio aggregate drift correction, and does not set
shared hardware rates. See [macOS validation](../ROADMAP.md#macos-validation).

`bm_audio_backend.h` was enough to build the ALSA backend, but these came
up on hardware and had to go around it (into a device's name, into the log,
into `bm_app` polling). They are written down here for the phase that
unfreezes the interface; nothing in the shared headers was changed.

1. **Why a device cannot be used.** `bm_audio_device_info.flags` has only
   `BM_AUDIO_DEV_BUSY`. "No permission" is now carried as text in the name
   and the same flag. On macOS this is the first thing a user meets: without
   the microphone permission (TCC) CoreAudio opens the device and delivers
   **silence**, not an error. Needed: a flag (or a small reason code) per
   device, `BM_AUDIO_DEV_NO_ACCESS`, and a way for the backend to say
   "inputs are silenced by the system" on a running stream.
2. **Words for an error.** `open()` returns a code; which card, which side
   and what the card offers instead is known only to the backend and goes to
   the log. The page now gets generic words per code from
   `src/server/commands.c`. Needed: `const char *(*last_error)(backend)`,
   or a text buffer in `bm_audio_stream_info`.
3. **Devices that come and go.** There is no event. `bm_app` now compares
   `bm_audio_stats.dev[].present` at each status tick to send its notice, and
   the device list is only read when the page asks. CoreAudio reports both
   by property listeners (`kAudioHardwarePropertyDevices`,
   `kAudioDevicePropertyDeviceIsAlive`). Needed: a counter in the stats
   ("the device list changed") or a callback on a non-realtime thread.
4. **The device's own latency.** `in_latency_frames` / `out_latency_frames`
   are what the backend buffers. ALSA knows nothing more; CoreAudio does
   (`kAudioDevicePropertyLatency`, `…SafetyOffset`, `kAudioStreamPropertyLatency`)
   and a recorder that aligns overdubs needs it. Needed: say in the header
   whether the two fields include the device's figure, or add two.
5. **The audio thread's timing.** Block time (mean, 99.99 %, worst), the
   longest gap between blocks and how late an xrun was found are measured
   in the ALSA backend and only logged. Needed in `bm_audio_stats`, so the
   page can show them and the macOS backend reports the same figures.
6. **Rate and block size are the device's, not the stream's.** One rate
   list per device is not enough here already (the codec captures at four
   rates and plays at one; the backend lists the intersection). On macOS the
   nominal rate and the buffer size are properties of the device shared with
   every other program: the header must say whether a backend may change
   them, and `block_frames` "always the stream's" then needs a FIFO in the
   backend when the device will not do that size (the ALSA backend has this
   for cards that refuse the block as their period; tested on the fake
   kernel only).
7. **Exclusive or shared.** ALSA devices are held exclusively, hence
   `BUSY`. CoreAudio shares by default; "hog mode" is the exclusive case.
   The interface has no way to ask for either.
8. **Drift when the system does it.** With an Aggregate Device there is no
   `drift_ppm`, `resyncs` or `buffer_frames` to report. Either the macOS
   backend builds the aggregate and reports zeros (the header should allow
   "unknown"), or it runs one IOProc per device and uses `bm_drift` as the
   ALSA backend does: `drift.c` is portable and takes (frames, time stamp)
   pairs, which is exactly what an IOProc gets.
9. **Realtime priority is assumed to be a yes/no the backend finds out.**
   The 12 ms of slack without it (section 3.3) is an ALSA matter; on macOS
   the HAL's thread is always realtime, and `realtime` should simply be true.
10. **Channel names.** CoreAudio and USB cards have them
    (`kAudioObjectPropertyElementName`); the device info has only counts.

## 11. Not verified on this machine

Collected from the sections above; each is "not verified", not "works".

| What | Why not | What stands in for it |
|---|---|---|
| MIDI on a device: CC learn from a real port, running status and realtime bytes from a real device, a port that appears later, `rawmidi_kernel.c` at all | no raw MIDI device, `snd-virmidi` not loaded, loading needs root | named pipes, the parser's tests, the code read against the kernel (section 7) |
| A USB audio interface: `S24_3LE`, 8 to 18 inputs, different channel counts in and out, a card that refuses the block as its period, time stamps in microframe bursts, USB xruns | none plugged in | fake kernel and simulated cards |
| 16 tracks from hardware inputs | 2 inputs | 8 tracks from 2 inputs (section 8); the integration phase's 16 tracks on the dummy backend |
| Several input cards beside a master; alignment between cards by signal; drifts above 3 ppm | one device with inputs, two crystals 2.5 ppm apart | section 5; simulated cards at ±400 ppm |
| A real unplug and replug; the id of a replugged card; PipeWire probing a new card | nothing removable, no root for unbind | fault injection at every system call (section 6) |
| Suspend and resume | the machine was in use by another test | `SUSPENDED` and `ESTRPIPE` on the fake kernel |
| Realtime priority: that the daemon gets it, and the numbers with it | `ulimit -r` is 0, no rtkit; not changed | the code path is phase 1's; every figure here is at normal priority |
| A card the user may not open | this user may open all | fake kernel (`kernel_enumerate`) |
| Channel order by signal | two microphones on one fan | counters per channel on fake devices |
| Rates other than 48000 Hz **with capture** | the codec plays at 48000 only, so duplex is 48000 only | playback-only at 32000 to 192000 (3.1); capture at other rates on fake devices |
| More than 32 minutes on two clocks; more than an hour on one | time | — |

## 12. For the integration phase

Changes outside the Linux backends, each in a commit of its own:

- `src/engine/app.c` (commit "… a notice when a sound card stops responding
  or is back"): at each status tick `bm_app` compares
  `bm_audio_stats.dev[].present` with the tick before and emits
  `BM_APP_EVT_NOTICE` (level error when a card goes, info when it is back).
  No new interface; PROTOCOL.md 4.9 has the two example lines.
- `src/server/commands.c` (commit "… engine.set and engine.start say why a
  card could not be opened"): the `msg` of the errors `busy`, `access`,
  `not_found` and `unsupported` is a sentence the page can show as it is.
- `.gitignore`: `__pycache__/`.
- `docs/ARCHITECTURE.md` (the ALSA paragraphs and the test paragraph) and
  `docs/PROTOCOL.md` (4.3 `busy`, 4.9, 5.3 errors).

Left for a decision there, not changed:

- **A take goes on when its clock master goes away** (silence where the
  card is missing, the timeline on the system clock), and ends when the
  user stops it; the user gets the notice above. That is ARCHITECTURE.md
  section 10 as it was. If a take should stop instead, it is one call in
  `bm_app` where the notice is made. Tested as it is:
  `kernel_take_while_cards_go`, `kernel_shutdown_while_master_gone`.
- **The page shows "Realtime: no" but not what it costs.** Without
  realtime priority the output latency is 21 ms instead of 11 ms at the
  default block (3.3). **The output latency is not in the protocol at
  all**: `state.engine.inputs[].latency` has each input device's figure,
  `bm_audio_stream_info.out_latency_frames` is sent nowhere. A member
  `engine.out_latency` and a hint beside the badge would tell the user
  what the missing realtime priority costs and that section 2 is the way
  out.
- **The audio thread's timing is only in the log** (section 10, item 5).
- `make test` on a machine with a sound card opens it for a few seconds
  (`test_alsa`); a daemon started at that moment gets `busy` (seen once
  here, between two of these runs). The message is right; nothing to fix.
