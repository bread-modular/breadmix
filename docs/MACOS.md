# Running BreadMix on macOS

## Menu bar app

Install Apple's Command Line Tools (`xcode-select --install` if needed).
[source](https://developer.apple.com/documentation/xcode/installing-the-command-line-tools)

```sh
make build
open build/BreadMix.app
```

The app opens in the menu bar without a Dock icon and starts the BreadMix
engine with CoreAudio right away. Click the loaf icon and choose **Open UI** to
open `http://127.0.0.1:8686/` in the default browser. **Stop** shuts down the
engine without quitting the menu bar app (**Start** starts it again); **Quit
BreadMix** does both. Closing the browser does not stop the engine.

The desktop app only listens on this Mac. If port 8686 is already in use
(for example, by `make run`), stop that server before starting from the menu.
**Show Engine Log** reveals the most recent run's log. The app writes its
log and folder preference under `~/Library/Application Support/BreadMix/`,
not into the bundle. Sessions still default to `~/BreadMix` and can be moved
from the web UI.

### Distribute the app

The entire `BreadMix.app` can be moved; it contains `breadmixd`, its LAME
encoder, both icons, and the web files. The build targets macOS 13 or later and
uses the build Mac's architecture. `make test-macos-app` verifies a relocated
copy and exercises Start, Stop, and restart with the dummy audio backend.

The default signature is ad-hoc for local testing. For distribution, build
with a Developer ID Application identity, then notarize and staple the app.
[source](https://developer.apple.com/documentation/security/notarizing-macos-software-before-distribution)
With notarization credentials already stored in a keychain profile:

```sh
make build MACOS_SIGN_IDENTITY='Developer ID Application: Your Name (TEAMID)'
ditto -c -k --keepParent build/BreadMix.app build/BreadMix-notary.zip
xcrun notarytool submit build/BreadMix-notary.zip --keychain-profile 'YOUR_PROFILE' --wait
# Once the submission is Accepted:
xcrun stapler staple build/BreadMix.app
ditto -c -k --keepParent build/BreadMix.app build/BreadMix-macOS-$(uname -m).zip
```

Before shipping, open the signed build from Finder on a fresh test account.
Start with an input route and check that **Allow** enables capture. On a
separate fresh account, check that **Don’t Allow** still leaves **Open UI**
usable.

The LAME source, license and rebuild script are in
`Contents/Resources/third_party/lame/`. To test a compatible replacement,
replace `Contents/Frameworks/libbreadmix-lame.0.dylib` in a local copy and
re-sign the nested library, helper and bundle ad-hoc (the Developer ID
signature and notarization do not carry over to a modified bundle).

## Command-line build and run

MP3 export uses the bundled LAME library. `make` builds it offline and
`make dist` packages its dylib and source. Keep the `lib/` directory beside
`breadmixd` when moving the extracted distribution.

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

BreadMix, not the browser, requests macOS microphone access when you start
an audio route with inputs. Listing devices does not request access. For the
menu bar app, start BreadMix from its menu on the Mac desktop. For command-line
use, start it in a local foreground terminal, not via SSH, `sudo`, or a
background job. BreadMix waits up to 30 seconds for consent. If it times out,
respond to the prompt and retry the route. If you deny consent, **Open UI**
still works, but routes that need microphone access won't start.

A device can appear in the **Audio** tab before BreadMix has microphone
permission. If capture was denied, check **System Settings → Privacy &
Security → Microphone** for BreadMix or the terminal app that launched it.
Allow access only if you want to use the input, then restart the daemon or
retry the route. You can revoke access in the same settings. Browser microphone
permission does not grant the daemon access. [source](https://support.apple.com/guide/mac-help/control-access-to-the-microphone-on-mac-mchla1b1e1fe/mac)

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

### Outputs of buses and the master

The **OUTPUTS** lines of a bus, a group and the master
([User guide](USER_GUIDE.md#2-the-mixer)) offer the outputs of the clock
master, the one device BreadMix plays on:

- **Default input + output**: the outputs of the default output device alone,
  two on the built-in speakers or headphones.
- **One interface as clock master**: all its outputs (up to 64).
- **An Aggregate Device as clock master**: the outputs of all its devices,
  numbered in the aggregate's order. This is how a bus plays on a second
  device.

A session remembers an output by the ID of its device. Opened with another
clock master, the line is shown as not available and is silent until that
device is the clock master again.

This part has not been built or run on a Mac yet: see
[macOS validation](ROADMAP.md#macos-validation) for the checks that are open.

## MIDI inputs

Connect the controller to the Mac running `breadmixd`. The **MIDI** tab lists
native CoreMIDI sources; no MIDI flag or browser MIDI permission is needed.
BreadMix receives MIDI 1 input. Use [MIDI learn](USER_GUIDE.md#5-midi-learn) to
bind a control. If the controller doesn't appear, check **Audio MIDI Setup →
Window → Show MIDI Studio**. [source](https://support.apple.com/guide/audio-midi-setup/test-your-midi-connection-ams668e66f1d/mac)

See [macOS validation](ROADMAP.md#macos-validation) for what has been tested
without physical devices and what still needs hands-on checks.
