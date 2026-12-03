# The development machine

What this machine has, as found on **2026-12-03** (03:08 UTC). Everything
here was read from `/proc`, `/sys` and version commands; nothing was opened
for I/O, changed or installed. No sound device node under `/dev/snd` was
opened.

Later phases: read this before assuming hardware. There is **no multi-channel
interface, no USB sound card and no MIDI device** on this machine, so the
multi-card and MIDI paths can be developed here only against the dummy
backends and simulated clocks.

## 1. System and toolchain

| | |
|---|---|
| Host | `azero2`, x86_64 laptop, Intel Core Ultra 9 275HX, 24 CPUs, 30 GiB RAM |
| Kernel | Linux 7.3.6-arch1-1 (Arch), `PREEMPT_DYNAMIC` (`CONFIG_PREEMPT=y`), `CONFIG_HZ=1000`; not a `PREEMPT_RT` kernel (`/sys/kernel/realtime` absent) |
| C library | GNU libc 2.44 |
| Compilers | `cc` = `gcc` (GCC) 16.2.1 20260810; `clang` 23.1.5 |
| Binutils | GNU ld / ar 2.47 |
| Make | GNU Make 4.4.1 |
| Kernel UAPI headers | `/usr/include/sound/asound.h`, `/usr/include/sound/asequencer.h` present (what the ALSA backend needs) |
| alsa-lib headers | `/usr/include/alsa/` present; **not used** (no third-party libraries) |
| Home file system | ext4 (`rw,noatime`) on NVMe, 200 GiB free of 251 GiB |

BreadMix builds and passes its tests here with both compilers, with
AddressSanitizer + UBSan and with ThreadSanitizer.

## 2. Sound cards

`/proc/asound/cards`:

```
 0 [NVidia         ]: HDA-Intel - HDA NVidia
                      HDA NVidia at 0x84080000 irq 17
 1 [PCH            ]: HDA-Intel - HDA Intel PCH
                      HDA Intel PCH at 0x4000210000 irq 192
```

`/proc/asound/devices`:

```
  1:        : sequencer
  2: [ 0- 3]: digital audio playback
  3: [ 0- 7]: digital audio playback
  4: [ 0- 8]: digital audio playback
  5: [ 0- 9]: digital audio playback
  6: [ 0- 0]: hardware dependent
  7: [ 0]   : control
  8: [ 1- 0]: digital audio playback
  9: [ 1- 0]: digital audio capture
 10: [ 1- 3]: digital audio playback
 11: [ 1- 7]: digital audio playback
 12: [ 1- 8]: digital audio playback
 13: [ 1- 9]: digital audio playback
 14: [ 1- 0]: hardware dependent
 15: [ 1- 2]: hardware dependent
 16: [ 1]   : control
 33:        : timer
```

`/proc/asound/pcm`:

```
00-03: HDMI 0 : HDMI 0 : playback 1
00-07: HDMI 1 : HDMI 1 : playback 1
00-08: HDMI 2 : HDMI 2 : playback 1
00-09: HDMI 3 : HDMI 3 : playback 1
01-00: ALC287 Analog : ALC287 Analog : playback 1 : capture 1
01-03: HDMI 0 : HDMI 0 : playback 1
01-07: HDMI 1 : HDMI 1 : playback 1
01-08: HDMI 2 : HDMI 2 : playback 1
01-09: HDMI 3 : HDMI 3 : playback 1
```

What that means:

| Card | Id | Codec | Devices | Use for BreadMix |
|---|---|---|---|---|
| 0 | `NVidia` | Nvidia GPU HDMI/DP | 4 HDMI playback devices (3, 7, 8, 9), no capture | none |
| 1 | `PCH` | Realtek ALC287 (analog), Intel Meteor Lake HDMI | device 0: analog **playback and capture** (one substream each); devices 3, 7, 8, 9: HDMI playback | the only device with inputs: the laptop's own microphone / headset jack and speakers |

- The ALC287 reports PCM rates 44100, 48000, 96000 and 192000 Hz at 16, 20
  and 24 bits (from `/proc/asound/card1/codec#0`; some converters list 48000
  only). The channel count of the capture device was not probed (that needs
  the device opened); expect stereo.
- Device nodes: `/dev/snd/pcmC1D0c`, `/dev/snd/pcmC1D0p`, `/dev/snd/controlC1`
  (and the HDMI ones). All are `root:audio 0660` with an ACL entry for the
  user; the user `azero` is in the `audio` group. So the daemon can open
  them without privileges.
- No USB audio-class device is attached (the only USB class 0x0E device is
  the built-in camera). The `snd_usb_audio` and `snd_usbmidi_lib` modules
  are loaded, so a USB interface will appear as card 2 when plugged in.
- The driver stack is `snd_hda_intel` (both cards); SOF modules are loaded
  but card 1 runs as plain HDA.

## 3. MIDI

- **No raw MIDI device**: there is no `/dev/snd/midiC*D*` node and no
  "raw midi" line in `/proc/asound/devices`.
- The sequencer (`/dev/snd/seq`) exists. Its clients are only the kernel's
  `System` and `Midi Through` and two PipeWire clients. BreadMix does not
  use the sequencer: its MIDI backend reads raw MIDI nodes.
- `snd_rawmidi`, `snd_seq_midi` and `snd_usbmidi_lib` are loaded: a USB
  controller will create `/dev/snd/midiC<n>D0` when plugged in.

## 4. Who holds the devices

- **PipeWire 1.6.11** runs in the user session with **WirePlumber**.
  `pipewire-pulse` was `active` at the time of the survey and is not now
  (`docs/notes/hardware.md`, section 4). There is no separate PulseAudio
  daemon and no JACK server. `rtkit-daemon` is not running.
- PipeWire lists both cards as devices; its default sink and source are the
  PCH analog device.
- At the time of the survey every PCM substream was **closed**
  (`/proc/asound/card*/pcm*/sub0/status`): nothing was playing or
  recording, and WirePlumber suspends idle devices, which closes them.
- Consequence for the ALSA backend: the analog device has a single substream
  per direction, so whoever opens it first has it. While any program plays
  or records through PipeWire, a raw open of `pcmC1D0p` / `pcmC1D0c` fails
  with `EBUSY`; while BreadMix holds it, PipeWire cannot use it. BreadMix
  reports this as `BM_ERR_BUSY` / "busy" and does nothing about it (talking
  to PipeWire's device reservation needs D-Bus, which would be a library).
  The user's options, none of which BreadMix performs: stop the other
  program; set the card's profile to "Off" in the PipeWire mixer for the
  interface BreadMix should own; or stop the PipeWire user services while
  working.
- TCP port 8686 (BreadMix's default) was free.

## 5. Realtime permissions

| Limit (shell `ulimit`) | Value | Effect |
|---|---|---|
| realtime priority (`-r`) | 0 | `SCHED_FIFO` is **refused** for this user |
| nice (`-e`) | 0 | no negative nice either |
| locked memory (`-l`) | 8192 KiB | `mlockall` is skipped (`bm_mem_lock_all` returns `BM_ERR_UNSUPPORTED` when the limit is finite) |

There is no `/etc/security/limits.d/`, `limits.conf` has no entries, and
rtkit is not running. So on this machine, as configured, the audio thread
runs at **normal priority**; `breadmixd` reports `audio thread normal
priority` and the status has `realtime: false`. That is enough for
development with the dummy backend and usually for the built-in card at
moderate block sizes, but not a basis for the "no glitches for hours"
requirement on real hardware. Granting realtime priority (an `rtprio` and
`memlock` entry for the `audio` group, or rtkit) is a system change and was
deliberately not made. `kernel.sched_rt_runtime_us` is 1000000 (the default
throttle is in effect once realtime is granted).

## 6. What could not be verified here

- Anything with real audio I/O: no device was opened. The ALSA backend
  (phase a) has only the analog codec to test against, and only while
  PipeWire is not using it.
- Multi-card drift correction on hardware: one card with inputs only.
- MIDI input on hardware: no MIDI device.
- Realtime scheduling behaviour: not permitted for this user.
- macOS and Windows builds: the POSIX platform layer has `__APPLE__`
  branches that were written but never compiled.

## 7. What the ALSA backend found (phase a, 2026-12-03)

The survey above opened nothing. Phase a opened the devices through the
kernel interface (reading their capabilities, and running `alsa:PCH:0` in
full duplex with silent outputs for a few seconds at a time). No mixer
control was read or written; PipeWire and every other service were left
alone.

| Device id | Capture | Playback |
|---|---|---|
| `alsa:PCH:0` (ALC287 Analog) | 2 channels; S16_LE, S32_LE; 44100, 48000, 96000, 192000 Hz | 2 channels; S16_LE, S32_LE; **48000 Hz only** |
| `alsa:PCH:3/7/8/9`, `alsa:NVidia:3/7/8/9` (HDMI) | none | 2..8 channels; S16_LE, S32_LE; 32000 .. 192000 Hz |

- Full duplex on the analog device is therefore possible at 48000 Hz only;
  asking for 44100 or 96000 gives `BM_ERR_UNSUPPORTED`.
- The codec accepts a period of exactly the block for 32, 64, 128, 256 and
  1024 frames, with a buffer of 16 periods, and links capture to playback.
- Its capture arrives as S32_LE with the low byte zero in every sample
  looked at (24 bits, on top). As found, the capture signal reaches full
  scale and clips; the mixer was not looked at, so why is not known.
- PipeWire had the device closed during the tests. When it holds it, the
  backend reports `BM_ERR_BUSY`; the hardware tests then skip.
- `sudo` asks for a password here, so `snd-aloop` could not be loaded: no
  second card, real or virtual.
- Timing at normal priority: docs/notes/a-alsa.md.

