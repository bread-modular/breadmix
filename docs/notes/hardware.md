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
