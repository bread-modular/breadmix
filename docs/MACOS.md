# Running BreadMix on macOS

## Build and start

Install Apple's Command Line Tools for Clang and `make` (`xcode-select --install`
if needed). [source](https://developer.apple.com/documentation/xcode/installing-the-command-line-tools)

For MP3 export, install LAME (`brew install lame`). It is loaded when
`breadmixd` starts, from Homebrew's `/opt/homebrew/lib` or `/usr/local/lib`
(or MacPorts' `/opt/local/lib`); `--mp3-lib PATH` names another. Without it
the build and WAV export are unaffected.

**Use headphones at low volume, or turn the speakers down and mute the master
before assigning a microphone to a track.** A live mic routed to nearby speakers
can feed back. To stop feedback, mute the mic track or master immediately. A
track mute affects monitoring, not the recorded input.

From the BreadMix checkout, in a foreground terminal on your Mac desktop:

```sh
make run BIND=127.0.0.1
```

On macOS, `make run` selects CoreAudio. Open <http://localhost:8686/> if the
browser doesn't open. Ctrl-C stops the daemon; closing the browser doesn't.
Keep the loopback bind if you don't want other computers to connect: BreadMix
has no password.

To build, list devices without starting audio, or run the daemon directly:

```sh
make build/breadmixd
build/breadmixd --backend coreaudio --list-devices
build/breadmixd --backend coreaudio --bind 127.0.0.1
```

Running `build/breadmixd` directly without `--backend` uses the dummy backend
(test tones, no sound output).

## Microphone permission and privacy

The daemon, not the browser, requests macOS microphone access when you start
an audio route with inputs. Listing devices does not request access. For a
first-time prompt, launch from a local foreground terminal on the Mac desktop,
not via SSH, `sudo`, or a background job. The daemon waits up to 30 seconds
for consent. If it times out, respond to the prompt and retry the route.

If capture was denied, check **System Settings → Privacy & Security →
Microphone** for BreadMix or the terminal app that launched it. Allow access
only if you want to use the input, then restart the daemon or retry the route.
You can revoke access in the same settings. Browser microphone permission does
not grant the daemon access. [source](https://support.apple.com/guide/mac-help/control-access-to-the-microphone-on-mac-mchla1b1e1fe/mac)

## Choose input and output

- **Separate system defaults.** When the system-default mic and output are
  distinct and neither is already an aggregate, BreadMix offers **Default
  input + output**. It opens a private CoreAudio aggregate for the pair, using
  the output as the clock source and the default mic for capture. There's no
  need to create a device in Audio MIDI Setup just for this pair.
- **One duplex interface.** To use its own inputs and outputs together, select
  that device as **Clock master** in the **Audio** tab, or pass its ID with
  `--device`. This overrides the automatic default pair.

BreadMix's sample rate must match the current nominal rate of the selected
device and of both devices in a default pair. Check each device's **Format**
in **Audio MIDI Setup**, then set BreadMix's **Sample rate** in the **Audio**
tab or pass `--rate` (for example, `--rate 44100` for 44.1 kHz; the launch
default is 48 kHz). BreadMix does not change shared hardware rates. If the
devices are at different rates, choose another route or set matching rates
in Audio MIDI Setup when it is safe to change them for other apps.

### Combine several devices manually

1. In **Audio MIDI Setup**, open **Audio Devices** and click **+ → Create
   Aggregate Device** (not Multi-Output Device).
2. Select the input and output devices you need and check that their rates
   match. Choose a **Clock Source** and enable **Drift Correction** for the
   other devices that are not hardware-clocked to it. Note the resulting
   input and output channel numbers. [source](https://support.apple.com/en-us/102171)
3. Copy the aggregate's ID from `build/breadmixd --backend coreaudio --list-devices`.
   Select it as the sole **Clock master**, or launch with
   `build/breadmixd --backend coreaudio --device "DEVICE_ID"`, replacing
   `DEVICE_ID` with that ID. Do not use `--extra` or add the same devices as
   separate **Input** cards; macOS combines the devices and handles drift.

For any route, check **Master out L / R** in the **Audio** tab, select the mic
channel on a track, and check its meter before unmuting at low volume.

## MIDI inputs

Connect the controller to the Mac running `breadmixd`. The **MIDI** tab lists
native CoreMIDI sources; no MIDI flag or browser MIDI permission is needed.
BreadMix receives MIDI 1 input. Use [MIDI learn](USER_GUIDE.md#5-midi-learn) to
bind a control. If the controller doesn't appear, check **Audio MIDI Setup →
Window → Show MIDI Studio**. [source](https://support.apple.com/guide/audio-midi-setup/test-your-midi-connection-ams668e66f1d/mac)

See [macOS validation](ROADMAP.md#macos-validation) for what has been tested
without physical devices and what still needs hands-on checks.
