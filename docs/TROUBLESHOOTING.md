# Troubleshooting

Look first at three places:

- the messages that appear in the page,
- the **Status** tab of the side panel: counters, and a log below them,
- the terminal where `breadmixd` runs. It says more than the page, for example
  which card and which side of it could not be opened. `--verbose` prints a status
  line every second.

## The page does not open

- Is the daemon running? Its terminal shows `web UI: http://localhost:8686/`.
- Use the address exactly as printed.
- From another computer: the terminal must show `from other machines: http://...`. It does
  with `make run`; `breadmixd` by itself needs `--bind 0.0.0.0`. Use one of those addresses
  (the one on the same network), or this computer's name. Any other name gets "403". If
  nothing answers, a firewall may be closing TCP port 8686.
- `cannot start the web server on 0.0.0.0 port 8686: busy`: another program has the port, maybe
  another `breadmixd`. End it, or start with `--port 8687` (`make run PORT=8687`).
- A page with "404": the daemon did not find the page's files. Start it from the
  BreadMix directory, or give `--web DIR`.

## The engine does not start

The page opens, but ENGINE says "Stopped". The page and the terminal say why:

| Message | What to do |
|---|---|
| another program is using the sound card (Linux) | [SOUND_CARDS.md, section 5](SOUND_CARDS.md#5-when-pipewire-or-pulseaudio-holds-the-card), then click **Start** |
| no permission to open the sound card (Linux) | [SOUND_CARDS.md, section 6](SOUND_CARDS.md#6-permission-to-open-the-card) |
| a sound card of the settings is not there | plug it in, or choose another card on the Audio tab and click Apply |
| the sound card cannot do this sample rate, block size or number of channels | choose other values on the Audio tab. The terminal says what the card has. |

On a list entry that ends in "(no permission)" the page also says "in use by another
program". The name is right: it is a missing permission.

## No sound

1. Is the engine running? (ENGINE in the top bar.)
2. Does the input meter of the track move? If not: the input is wrong, or the card's
   own level is down (`alsamixer` or the knob on the interface).
3. Is the track's fader up, M off, and nothing soloed? (The SOLO button in the top bar is
   visible when something is.)
4. Is MST on, or does a send go to a bus that is up?
5. Is the master up and not muted?
6. Are "Master out L" and "Master out R" the outputs you listen to?
7. Is the top bar on TAKE? Then the inputs are not heard. Stop and go to LIVE.
8. Check the backend in the **Audio** tab. The dummy backend uses test signals
   and discards the output. For real devices, use ALSA on Linux or see the
   [CoreAudio setup](MACOS.md) on macOS. For a silent Mac mic, check
   [mic permission](MACOS.md#microphone-permission-and-privacy). Check the
   [selected device and sample rate](MACOS.md#choose-input-and-output):
   BreadMix must match the device's current rate (both rates for a default
   pair) and will not change it.

## Feedback (howling)

A microphone hears the speakers. Turn the master down, mute the microphone's track, or
use headphones. Muting does not change what is recorded.

## Xruns

An xrun means the card was not served in time. Samples were lost. XRUNS counts those of
the clock master since the engine started.

1. Get realtime priority: [SOUND_CARDS.md, section 7](SOUND_CARDS.md#7-realtime-priority).
2. Use a larger block (Audio tab).
3. Close programs that use the processor or the disk heavily.
4. Look at CPU. If it is high all the time, use fewer tracks or a larger block.

The gap of an xrun is in the recording as it was heard. The tracks stay aligned with
each other and with the automation.

"resyncs" on the Status tab are the same kind of problem on a further input card. They
concern that card's tracks only.

## "The disk fell behind", or DROPPED is not 0

The disk was too slow for a while, and silence was written in its place. Use a faster
disk, stop other programs that write to it, or record fewer tracks. See
[USER_GUIDE.md, section 10](USER_GUIDE.md#10-disk-space-and-slow-disks).

## "Take N was stopped early"

The disk was nearly full, or a write failed. The take is valid up to that point. Make
room before the next take.

## REC is refused

The message says which of these it is: no session is open, the engine is not running, a
take plays or is still stopping, no track is armed, or the disk is nearly full.

## A card disappears during a take

The take goes on with silence on that card's tracks. Plug the card in again. Stop the take
when you want. Details: [SOUND_CARDS.md, section 9](SOUND_CARDS.md#9-a-card-that-goes-away).

## Play is silent

- A track that was not armed has no file in the take.
- "unsupported": the take has another sample rate than the engine. Set the engine to that
  rate on the Audio tab.

## I move a fader and hear no change

You moved a MIDI controller while a take plays with AUTOMATION on: you hear the take's own
mix, and your live one in LIVE. To change the take itself, use the controls on the page. To
hear the take through the live mix, switch AUTOMATION off and press play again; for one
parameter only, mute its automation lane (the M in the arrangement view).

In LIVE with AUTOMATION off, MIDI controllers move nothing at all: switch it on.

In TAKE with the transport stopped the tracks are silent: changes to the take are heard
when it plays.

## No MIDI device is listed

On macOS, see [CoreMIDI inputs](MACOS.md#midi-inputs). On Linux:

1. Is the controller on and connected? The list updates by itself.
2. Does the kernel see it? `ls /dev/snd/midi*` should show a file. If there is none, the
   system has no raw MIDI device for it, and BreadMix cannot use it. BreadMix does not
   use the ALSA sequencer, so programs that exist only as sequencer ports do not appear.
3. A remark after the name says why a listed port is silent: "(in use)" another program
   has it, "(no permission)" see [SOUND_CARDS.md, section 6](SOUND_CARDS.md#6-permission-to-open-the-card),
   "(not working)" it failed. BreadMix tries again every two seconds.
4. The daemon has to run with `--backend alsa`. With the dummy backend there are only two
   test ports.

## The controller does nothing after learn

- The movement that was learned is not applied. Move it again.
- The controller must send control change messages 0 to 119.
- If a button does not stay on, set it to toggle at the controller.

## A take is marked "unfinished" or "repaired"

See [USER_GUIDE.md, section 11](USER_GUIDE.md#11-crash-recovery).
