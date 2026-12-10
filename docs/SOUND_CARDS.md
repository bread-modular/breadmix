# Sound cards on Linux

For CoreAudio and Aggregate Devices, see [Running BreadMix on macOS](MACOS.md).

Where a number was measured, it comes from
[notes/hardware.md](notes/hardware.md): one laptop (an Intel HDA codec with 2 inputs
and 2 outputs, and HDMI outputs), without realtime priority. Your figures will
differ.

## 1. Which cards are there

```sh
build/breadmixd --backend alsa --list-devices
```

prints one line per device: its id, its inputs and outputs, its name, and
`[default]` or `[busy]`. In the page: the **Audio** tab of the side panel. The list is
read again when you open the tab; **Rescan** reads it now. A card that you plug in
later is found this way.

An id looks like `alsa:PCH:0`: the card's id string and the device number. It uses the
card's name, not its number, so it normally survives a reboot.

## 2. Choosing cards

In the page, each card on the **Audio** tab is one of:

- **Off**: not used.
- **Clock master**: exactly one card. It plays the master output, the master's further
  outputs and the direct outs of buses and groups
  ([User guide](USER_GUIDE.md#2-the-mixer)), and its inputs can be used too.
- **Input**: a further card. Only its inputs are used: BreadMix does not play on it,
  so a bus cannot have its direct out there.

A menu under each card chooses how many of its inputs to open. Below the cards are the
sample rate, the bit depth of the files, the block size and the two master
outputs. Click **Apply (restarts)**. The engine restarts, so this works only while
the transport is stopped. If the new settings do not work, the old ones are used again.

On the command line:

```sh
build/breadmixd --backend alsa --device alsa:PCH:0                  # one card
build/breadmixd --backend alsa --device alsa:A:0 --extra alsa:B:0   # A is the master, B adds inputs
```

`--extra` can be given several times. The limits are 8 cards and 128 inputs in all.
Opening a session replaces these choices with the session's.

`make run` takes the default: the first free card that has inputs and outputs.

Not every card can do every rate. The page marks rates that a card does not list.
Some cards can do fewer rates when they play and record at the same time: the
development machine's codec captures at four rates but plays only at 48000 Hz, so as
clock master it runs at 48000 Hz only.

## 3. What the clock master is

Every sound card has its own clock. Two cards set to 48000 Hz run slightly apart.
BreadMix needs one clock for all tracks, so one card is the **clock master**. Its
clock drives the engine, the recorded files and the automation. The master output is
played there.

Choose the card whose outputs you listen to. If you have one good multi-channel
interface, that is the one: its further outputs are where buses can be sent directly
(monitor mixes, outboard effects).

A card without inputs can be the clock master. A card without outputs cannot be
chosen as clock master in the page.

## 4. More than one input card

Each further card is resampled continuously so that it matches the clock master. This
is automatic. The **Status** tab shows for each further card:

- **drift in ppm**: how far its clock is from the master's. Up to 1000 ppm can be
  corrected. Between the two clocks of the development machine it was about 2 ppm.
- **resyncs**: how often its buffer had to be re-centred. Each one is a short gap in
  that card's tracks. It should stay at 0.

After a start the drift reading needs time to settle: in the test it was within
10 ppm after 24 seconds.

**A further card's inputs are later than the clock master's.** At 48 kHz and
block 256 they are 408 frames (8.5 ms) later with realtime priority, and 856 frames
(17.8 ms) later without. BreadMix does not correct this. The tracks in the files are
shifted by the same amount, and the shift stays constant. These figures follow from
the latencies BreadMix reports; they were not measured with one sound in two cards. If
you record one source with microphones on two cards, record a clap first, and move
the tracks in your editor.

Not tested on real hardware: two or more input cards beside the master, USB cards,
cards with more than 2 inputs. See [ROADMAP.md](ROADMAP.md#4-not-verified-yet-and-open-questions).

## 5. When PipeWire or PulseAudio holds the card

A sound card can be used by one program at a time when it is opened directly, as
BreadMix does. The desktop's sound server (PipeWire or PulseAudio) opens it too.

- PipeWire closes a card a few seconds after the last sound ends. So often BreadMix can
  simply open it.
- While BreadMix has the card, the desktop cannot play through it.
- While the desktop plays or records on the card, BreadMix gets `busy`. The list shows
  `[busy]`, and the page says "in use by another program".

BreadMix cannot take a card away from PipeWire. You can:

1. **Stop what plays or records there.** Close the browser tab or the program, and
   wait a few seconds. Then click **Start** in the side panel (or Apply).
2. **For an interface that BreadMix should always have:** set the card's profile to
   "Off" in the desktop's mixer (`pavucontrol`). Or on the command line:

   ```sh
   wpctl status                # find the card's number under Audio > Devices
   wpctl set-profile 46 0      # 46 is the example number; 0 is the profile "off"
   ```

   PipeWire remembers this, also after a login. The desktop will not use the card
   again until you give it another profile.
3. **For one session only:**

   ```sh
   pw-cli enum-params 46 Profile                       # note the index of the profile in use
   pw-cli s 46 Profile '{ index: 0, save: false }'     # PipeWire lets the card go
   pw-cli s 46 Profile '{ index: 1, save: false }'     # give it back; 1 is the index you noted
   ```

The `pw-cli` lines were used on the development machine with PipeWire 1.6.11.
With plain PulseAudio nothing was tried; use `pavucontrol` there.

## 6. Permission to open the card

The files under `/dev/snd` can be opened by:

- members of the group `audio`, and
- the user who is logged in at the machine itself, on most desktops.

Somebody who logs in with ssh, or a service, often has no permission. The card is then
listed with "(no permission)". To check:

```sh
ls -l /dev/snd
id -nG          # your groups
```

To join the group (needs administrator rights), and then log out and in again:

```sh
sudo usermod -aG audio "$USER"
```

## 7. Realtime priority

The audio thread has to run every few milliseconds. With realtime priority it runs
before other programs. Without it, it waits its turn, and BreadMix keeps more audio in
its buffers to be safe. This costs latency.

At 48 kHz and block 256, as reported by BreadMix:

| | with realtime priority | without |
|---|---|---|
| Output | 512 frames, 10.7 ms | 1024 frames, 21.3 ms |
| Inputs of the clock master | 256 frames, 5.3 ms | 256 frames, 5.3 ms |
| Inputs of a further card | 664 frames, 13.8 ms | 1112 frames, 23.2 ms |

What the card's own converters add is not included. The measured values are for the
column "without"; the other column is calculated, because realtime priority was not
available on the development machine.

**Do you have it?** The Status tab shows "Realtime: yes" or "no", and the side panel
shows "No realtime priority" when it is missing.

**How to get it.** As administrator, make the file
`/etc/security/limits.d/audio.conf` with:

```
@audio - rtprio 95
@audio - memlock unlimited
```

Your user must be in the group `audio` (section 6). Log out and in again. Then
`ulimit -r` should print 95. `memlock unlimited` lets BreadMix keep its memory from
being swapped out; it does this only when the limit allows it.

For a daemon started by systemd, put `LimitRTPRIO=95` and
`LimitMEMLOCK=infinity` in its unit.

`rtkit` does not help: BreadMix does not talk to it.

None of this was tried on the development machine. It follows from how the program
asks for priority (`SCHED_FIFO`) and from the limits of the system.

**Without realtime priority** BreadMix still works. On the development machine there was
no xrun in an hour of recording with other programs running (after the larger
buffers were introduced). That is one machine and no guarantee.

## 8. Block size and latency

A smaller block (Audio tab, "Block") gives less latency and needs more from the
computer. The default is 256 frames: 5.3 ms at 48 kHz. Choose a bigger block if xruns
appear. The minimum latency also depends on realtime priority (section 7).

The Audio tab shows the block in milliseconds. BreadMix does not show the output
latency.

## 9. A card that goes away

If a card is unplugged or stops working while the engine runs, the engine goes on. A
message names the card, and the Status tab shows **GONE**.

- A further card: its tracks are silent until it is back.
- The clock master: you hear nothing, its inputs are silent, and the engine goes on at
  the same pace on the computer's clock.

**A take that is being recorded goes on**, with silence where the card was missing, until
you stop it. When the card comes back, it is used again and a message says so.

This was tested on simulated cards only.
