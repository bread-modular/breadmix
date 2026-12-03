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
- No fault showed on the cards themselves in the runs below. The faults that
  were found came from fault injection and from reading the code against
  the kernel's behaviour; each has a test on a fake device (section 6).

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
| `kernel_formats`, `kernel_period_rules`, `kernel_enumerate` | section 3.4 and 6.3. |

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
```

`run.sh` writes `build/hw/NAME.daemon.log` (the daemon's last two lines
have the xruns, the block times and the gaps between blocks),
`NAME.jsonl` (every `status` message with the time it came), `NAME.proc`
(the kernel's `hw_params`, `sw_params` and `status` of every open stream,
two seconds after the start) and `NAME.summary`. `hwrun.mjs` mutes the
master and every track before anything else; nothing is played.

## 10. What the macOS backend will need that the interface does not have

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
