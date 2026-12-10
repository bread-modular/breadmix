# BreadMix user guide

How to build and start BreadMix, and a five-minute first session, are in the
[README](../README.md). Sound cards are in [SOUND_CARDS.md](SOUND_CARDS.md),
problems in [TROUBLESHOOTING.md](TROUBLESHOOTING.md).

Contents:
[The page](#1-the-page) ·
[The mixer](#2-the-mixer) ·
[Live input or take](#3-live-input-or-take) ·
[The arrangement view](#4-the-arrangement-view) ·
[MIDI learn](#5-midi-learn) ·
[Sessions](#6-sessions) ·
[Recording](#7-recording) ·
[Playback](#8-playback) ·
[Files on disk](#9-files-on-disk) ·
[Disk space and slow disks](#10-disk-space-and-slow-disks) ·
[Crash recovery](#11-crash-recovery)

## 1. The page

For Mac audio setup, microphone permission and safe monitoring, see
[Running BreadMix on macOS](MACOS.md). It explains the private pair for
separate system defaults and how to choose a duplex or manual aggregate.

Open <http://localhost:8686/> while `breadmixd` runs. Started with
`make run` (or `--bind 0.0.0.0`), other computers on the network can open it
too, at the addresses the terminal prints. There is no password: anyone on the
network can control BreadMix. `make run BIND=127.0.0.1` keeps the page to the
computer that runs the daemon. Several pages can be open at the same time (at
most 8); a change in one shows in the others.

**Closing the page does not stop anything.** The daemon goes on recording,
playing and mixing. To end BreadMix, press Ctrl-C in its terminal.

The bar at the top has, from left to right: REC, to the start, play, stop, the
position (click it to type one), AUTOMATION ([section 8](#8-playback)), the view
switch MIXER / ARRANGE and the menu button. A SOLO button appears while something
is soloed; click it to clear every solo. The thin line under the bar is the position in the take:
click or drag it to move.

CPU is the share of each block's time that the engine needs. The dropouts of the
clock master are counted in XRUNS.

The menu button opens and closes the side panel (on a narrow window also Esc or a
click beside it). On a wide window it is open from the start. While it is closed, a
yellow dot on the menu button says that something needs a look: no connection, the
engine stopped, or less than ten minutes of disk left.

The bottom of the side panel always shows the connection, the engine (with its
Start / Stop button) and the status numbers ENGINE, CPU, XRUNS, DROPPED and DISK
LEFT; click one for its tab. Above them are four tabs:

| Tab | For |
|---|---|
| Session | the session's name (click it for its folder), icons to make, open, save and close sessions; the list of takes |
| Audio | sound cards, sample rate, bit depth, block size, master outputs |
| MIDI | learn, MIDI inputs, the list of mappings |
| Status | load, xruns, disk, drift of each card, the log |

Keys:

| Key | Does |
|---|---|
| Tab (or V) | mixer view / arrangement view, in a take and while recording. In LIVE it does nothing. Shift + Tab moves from control to control. |
| Delete, Ctrl + Z, Ctrl + Shift + Z, Ctrl + A, Esc | in the arrangement view: delete the selection, undo, redo, select everything, select nothing |
| L, Ctrl + L | in the arrangement view: loop on / off, loop the selection |
| T | live mix / mix of the take |
| Space | play and stop a take. It never stops a recording. It works only when no button or field has the focus: after you clicked a button, Space presses that button again. Click an empty place first. |
| Esc | cancel MIDI learn |

## 2. The mixer

Each track is a vertical strip. Buses and the master are at the right.

```
track ──> inserts ──> fader ──> pan ──┬──> master
            │                         └──> sends (post-fader) ──> buses ──> master
            └──> sends (pre-fader) ──────────────────────────────> buses
```

The exact signal path, the pan law and the solo rules are in
[ARCHITECTURE.md, section 5](ARCHITECTURE.md#5-the-mixer-graph).

**Moving controls.** Drag a fader or knob up and down. Hold Shift for fine
steps. The mouse wheel and the arrow keys work too. Double-click sets the
default. You can also click the number and type a value.

**Tracks.**

- **+ Track** adds a track. There can be 64.
- The text under the name is the input. Click it to choose the card, mono or
  stereo, and the channel. A stereo track takes two adjacent inputs.
- Click the name to rename, move or remove the track. You can also drag the
  name sideways with the mouse.
- Strips and inputs cannot be changed while recording.

| Control | Meaning |
|---|---|
| M | mute: the track and all its sends are silent |
| S | solo |
| R | record arm: the next take records this track. On for new tracks. |
| MST | the track goes to the master directly, besides its sends. On by default. Switch it off to hear the track only through buses. In a group it reads **GRP**: the track goes to its group instead of the master; with a mix bus as its output, **BUS**. |
| Pan | the knob; MST sits beside it. On a stereo track this is a balance. |
| Level | the fader, from −60 dB to +12 dB. The bottom means off. |

**Sends and buses.** Each track has one send knob per send bus, lettered as in
Ableton: send A feeds the first bus, send B the second, and so on (a bus strip
shows its letter, "Send A", on the button under its name). There are 2 buses to
begin with, so each track has sends A and B. **+ Bus** adds a bus, and its send
appears on every track by itself. There can be 8 buses. Removing a bus removes its
send from every track, and the letters after it move up. A bus switched to **Mix**
(below) has no send knob.

A send starts switched off. It is after the fader (post). Click its letter to make
it pre-fader (the letter turns amber): then the track's fader does not change what
the bus gets. Mute silences both kinds.

**Groups.** A group gathers tracks on one strip of its own, with a bus's fader,
balance, M, S and inserts. Its tracks go to the group instead of the master (their
sends stay as they are), and the group goes to the master. A track is in one group
at most, and a group is never in another group.

```
track ──> fader ──> pan ──> group ──> master        (a track in a group)
```

- **+ Group** (after + Track), or **New group with this track…** in a track's menu
  (click its name), opens a dialog: a name and a box for each track. In the
  arrangement view, right-click a selection: **Group these tracks…**.
- The group's strip stands where its first track is, and all its tracks follow it,
  under one bracket and a step in. Moving a track (its menu, or dragging its name)
  keeps it in its group, or moves it past a whole group.
- The button with the number on the group's strip hides and shows its tracks. That is
  this page only: nothing is heard differently, and the browser remembers it.
- A track's menu has **Into group …** and **Out of group …**; the group's menu (click
  its name) has **Tracks…** (tick the tracks it has), **Make mono** / **Make stereo**, **Rename…** and **Ungroup…**.
  Ungrouping sends its tracks back to the master as they are; the group's fader,
  inserts and MIDI mappings go with it. Nothing recorded is deleted.
- Groups and buses together can be 8. Groups cannot be changed while recording.

**Send buses and mix buses.** A bus is one of two things. The two buttons under
its name say which, and switch it:

- **Send** (what a new bus is): every track has a send knob to it, as above. Use it
  for an effect, a headphone mix or anything fed by a little of many tracks.
- **Mix**: no track has a send knob to it. Instead each track can play *into* it:
  when there is a mix bus, a line under a track's input says where the track goes,
  **→ Master** to begin with. Click it and choose the bus (it is in the track's
  menu too, **Output…**). The track then goes to that bus in place of the master,
  and its **MST** switch reads **BUS**; its sends to the send buses stay. Use it for
  a submix: all drums on one fader, with one compressor.

```
track ──> fader ──> pan ──> mix bus ──> master      (a track whose output is a mix bus)
```

- Switching a bus to **Mix** removes its send knob from every track (their levels
  and MIDI mappings go with it). Switching it back to **Send** sends its tracks to
  the master again, and the knob comes back switched off. Undo takes either back.
- A track goes to one place: the master, a mix bus or its group. Choosing a mix bus
  for a track that is in a group takes it out of the group. A mix bus is like a
  group that stands with the buses instead of among the tracks, and is chosen
  track by track.
- A bus cannot be switched while recording.

**Outputs.** Buses, groups and the master have an **OUTPUTS** section under their
inserts: one line for each place the strip plays, and a dashed **+** for another,
as with inserts. A bus or group has one to begin with, **Master**; the master has
the two outputs of the sound card it plays on (`1+2 Scarlett 18i20`).

- Click a line to change it, **+** to add one: choose the **Card**, then **Left**
  and **Right**. Left and right can be any two outputs of the card, not only a
  neighbouring pair (both on the same output if you want). **Remove** takes the
  line away. There can be 4.
- For a bus, the card can be **Master**: the bus plays into the master, once. Any
  other line is a **direct out**: the bus plays straight to those outputs of the
  sound card. The master's level, mute and effects do not reach a direct out; the
  bus's own level, mute, solo and (stereo) balance do.
- A bus with **Master** and a direct out plays in both: in the main mix and, say,
  on the outputs of a headphone amplifier. A bus *without* a **Master** line is not
  in the master at all, and not in an export of the master. With no line it says
  *no output* and plays nowhere.
- The master's first line is the output of the engine: changing it restarts the
  audio engine, and choosing another card there makes that card the clock master
  ([Sound cards](SOUND_CARDS.md#2-choosing-cards)). Its further lines play the same
  master on more outputs of that card (a second pair of speakers, a recorder) and
  change without a restart.
- Lines that stay keep playing without a gap while you add or remove others; a line
  that comes or goes fades in or out.
- The outputs offered are those of the **clock master** card, the one card BreadMix
  plays on. Several buses, and the master, can share an output: they are added.
- Outputs are saved with the session. If a card or channel is not there (another
  clock master, a smaller card), the line turns amber and is silent; it is not
  moved to the master behind your back.
- Outputs cannot be changed while recording.

**Mono or stereo.** A bus or group is stereo to begin with. **Make mono** in its
menu (click its name) gives it one channel; **Make stereo** takes it back. A mono
bus takes all of what is sent to it, wherever the track is panned (the two sides
of a stereo track are averaged), its knob is a **Pan** that places it in the
master, not a balance, and each of its outputs is one channel (the OUTPUTS section
says *mono*). Its effects work on one channel. Use it for a mono effect, a mono
monitor mix or anything that leaves on one output.

**Meters.** A stereo track, bus or group and the master show two bars beside the
fader, left and right; a mono one shows one. A track has its input level left of
the fader as well.

**Master.** The sum of all tracks and buses. It goes to two outputs of the clock
master card: choose them in the first line of its OUTPUTS section, or on the Audio
tab ("Master out L" and "Master out R"); further lines play it on more outputs
(above). It is not recorded.

**Solo.**

- Solo a track: you hear that track, directly and through the buses it sends
  to. Nothing else.
- Solo a bus: you hear that bus with everything that feeds it. The dry tracks
  are not heard.
- Several solos add up.
- Solo overrides mute: a muted track or bus that you solo is heard. Clear the
  solo and it is muted again, if its mute is still on.

Solo and mute change what you hear, not what is recorded.

**Inserts (effects).** Every strip, the buses and the master too, has 4 slots for
effects. The sound goes through them from the first to the last, before mute,
fader and pan. On a track they come after the point where it is recorded: takes
are recorded dry, and the effects are heard on the live input and on the take
when it plays.

| Effect | What it does |
|---|---|
| Contour EQ | a graph-editable five-band parametric filter with input and output spectra |
| Filter | a low cut and a high cut, each with its own switch, frequency, resonance and slope (12, 24 or 48 dB/oct) |
| Limiter | look-ahead peak limiter: drive, ceiling, release, automatic release. Nothing passes the ceiling. |
| Multiband dynamics | three bands with adjustable splits, each compressed on its own |
| Compressor | a compressor that can be mixed with the dry signal (parallel compression). It starts fully wet: only the compressed sound, like an ordinary compressor. It is not the Glue compressor. |
| Glue compressor | a bus compressor that holds a mix together: range, dry / wet, side-chain high pass, soft clip |

- The INSERTS section of a strip always shows each effect's name and power dot.
  Use the dashed **+** to add an effect. Long chains scroll above that button.
- Click an insert row (or press Enter on it) to open its editor under the mixer.
  To switch effects, select another row in the channel's INSERTS section. On
  a phone or in a short window, use the back arrow to return to the mixer first.
  The effect's name appears next to **Bypass**, without the channel name.
  Drag the editor's top edge to resize it; Esc or **×** closes it.
  In the arrangement, the **FX** button on a group, bus or master opens its
  first effect under the lanes (or the chooser if empty); press it again to close.
- An empty slot: the editor lists the effects; click one to put it in. It starts
  with its default settings.
- A full slot: **Bypass** switches the effect out and in (the power dot
  on the strip does the same); bypassed, the sound passes it unchanged and its
  settings stay. **Replace…** puts another effect there (the settings of this
  one are lost). **Remove** empties the slot; it asks first.
- The knobs of the editor work like the strip's (drag, Shift for fine steps, the
  wheel, the arrow keys, Home and End, double-click or a click on the knob's
  name for the default, click the value to type one). On / off settings are
  buttons, a choice of up to four is a row of buttons. The graphs follow the
  settings: the filter's curve with points to drag, the compressors' and the
  limiter's curves, the multiband's bands with their split points to drag, and
  the strip's level over the last 10 seconds. There is no gain-reduction meter.
- Everything can be changed at any time, also while recording or playing, and
  is heard at once; a knob moves the sound smoothly, without clicks. Inserts
  belong to the mixer: they are the same in LIVE and in a take, a take's
  automation does not record them, and every open page shows a change at once.
- **Side-chain (ducking by another track).** Compressor, Glue compressor and Multiband
  have a **Sidechain** section on any track, bus, group or the master. Pick
  a source track (for example, Kick) to turn sidechaining on. Multiband uses
  one source for all three bands. Switch it **Off** to compress from the
  effect's own input without forgetting the source.
  The source is not routed into the effect's output, and muting it or
  moving its fader does not change the ducking. A track insert listens
  before the source's effects; a bus, group or master insert listens after
  them. If you remove the source, an enabled sidechain hears silence until
  you choose another track or undo the removal.
- The effects are saved with the session. Sessions from before there were
  effects open with empty slots. A session that names an effect this BreadMix
  does not have opens with that slot empty (the log says which).

**Meters.** A track has an input meter (what is recorded) and an output meter
(after the fader). CLIP lights when a level is above full scale. An input that
reaches full scale is distorted in the recording: turn it down on the sound card
or preamp.

#### Contour EQ

![Contour EQ filtering the dummy backend's noise: three numbered bands and the live input and output spectra](notes/contour-eq.png)

Choose **Inserts → + → Contour EQ**. It starts flat. Click the graph to place a
band, or use **+ Band**. The middle starts a bell; at the bass and treble ends,
clicking starts a shelf, or a high/low pass if you click well below the zero
line. Change the type in the inspector at any time, including band pass or notch.

Drag a numbered point left/right for frequency and up/down for gain (bells and
shelves). Use the matching numbered button to select overlapping bands. The
inspector lets you turn or type frequency, gain and Q. Bell curves can be
Classic, Broad or Tight at the same Q. **Enabled** bypasses just that band;
double-click its point with a mouse, or tap it on a touchscreen, to toggle it.
To select without toggling on touch, use its numbered tab. Press **Delete** or
**Backspace** on the graph to remove the selected band. **Undo** (Ctrl/⌘ Z) and
**Redo** (Ctrl/⌘ Shift Z) operate on edits in the open EQ editor, one gesture at
a time. Undoing a drag restores frequency and gain together.

The yellow line is the combined response. Select a numbered point or tab to
overlay just that band in its own color. Click its tab again for the combined
curve alone. Bell and shelf gains run from −30 to
+30 dB; the left scale expands for larger or stacked changes and tightens again
for small edits. The spectrum keeps its own dBFS scale. Overlapping analysis
windows preserve fine peaks without making the trace jump. In **Pre + Post**,
the dashed **Pre** trace is the input spectrum and the brighter, solid **Post** trace is the output (right
scale, dBFS). Use the bottom-left menu to see either trace or both. This only
changes the display, not what you hear.
**Solo** runs only the selected filter on the full input. **Focus** runs that
same filter but only lets you hear a narrow range around its frequency. You can
hear changes to the filter settings as you make them. The graph keeps the Full EQ
curve for context, highlights the range you're hearing, and grays out the rest.
Press the active button again for **Full EQ**. These modes change the insert
output and are saved with it: return
to Full EQ before exporting if you want the complete curve.

## 3. Live input or take

**LIVE / TAKE** in the top bar (key **T**) decides what you hear, for all tracks together.

- **LIVE**: no take is selected. Every track is its live input. There is only the mixer.
- **TAKE**: a take is selected. Every track is what was recorded. With the transport
  stopped the tracks are silent, and so is a track that the take did not record.

TAKE goes back to the take you were in, or to the newest. Choosing a take in the list on the
Session tab goes to TAKE too, and going to LIVE deselects it. You cannot go to LIVE while a
take plays or is recorded: stop first.

While you record you hear the live inputs. The new take is selected from the start, so you can
watch it in the arrangement view. A session opens in LIVE. Every open page is in the same mode.

## 4. The arrangement view

Switch with **MIXER / ARRANGE** in the top bar or the key **Tab** (or **V**), in a take
and while recording. The browser remembers the view. In LIVE there is only the mixer:
ARRANGE is disabled and Tab does nothing.

The arrangement view shows **one take**: the selected one, or the one that is being
recorded. Choose it in the list at the left end of the toolbar, or in the list of takes on
the Session tab, which also switches to this view. Each track has a lane with its
waveform. The mixer view has no choice of take: it shows the session's strips, with the mix of
the selected take.
Play plays the selected take in both views.

Each lane's header has the same M, S and R as the mixer, and meters. The headers of
groups, buses and the master have **FX**: their inserts in the editor under the lanes
([section 2](#2-the-mixer), insert effects), without going to the mixer.

A group is shown as in the mixer: its header, then its tracks, set in, each with its
own waveform. The group's own lane has no clips; its arrow shows the group's
automation lanes (its level, balance, M and S), and the button with the number hides
and shows its tracks here and in the mixer.

| To | Do |
|---|---|
| go to a position | click the ruler at the top. Not while recording. |
| scroll along the time | Shift + wheel, ← and →, drag with the middle mouse button or one finger, or drag the bar at the bottom |
| scroll the lanes | wheel, or ↑ and ↓ |
| zoom | Ctrl + wheel, or + and − |
| see everything | FIT, or the key 0 |
| follow the playhead | FOLLOW, or the key F |
| show every automation lane | AUTO LANES, or the key A |
| leave one parameter's automation out of the play | the M at the left of its automation lane ([section 8](#8-playback)) |
| show one strip's automation lanes | the arrow in its header |
| choose which automation lanes are shown | right-click the header |
| change the lane height | drag the lower edge of a header, or Alt + wheel |
| go to the start or end | Home, End |
| loop a part of the take | see [Looping](#looping) |

A take appears while it is being recorded.

### Looping

As in Ableton Live's arrangement: a **loop brace** in the strip at the top of the ruler,
and a switch, **LOOP** in the toolbar or the key **L**. With the loop on, a play that
starts before the brace's end goes back to its start every time it gets there, until you
stop it. A play that starts after the brace's end plays on to the end of the take.

| To | Do |
|---|---|
| draw a loop | drag in the strip at the top of the ruler. The loop is switched on. |
| loop the selection | Ctrl + L, or "Loop this" in the menu of the right mouse button |
| move it | drag the brace |
| make it longer or shorter | drag one of its ends |
| switch it on or off | click the brace, LOOP, or L. LOOP without a brace makes one of the selection, of what is in sight, or of the whole take. |

- The brace snaps to the ends of the take, the playhead and the selection. It is bright
  when the loop is on and grey when it is off; with the loop on the lanes are lighter under it.
- The jump is seamless in time: the end of the loop fades out over 5 ms and its start fades
  in over 5 ms, so that it does not click.
- The automation comes round with the audio: at every round each fader, pan, send, mute and
  solo the loop moves goes back to where it was at the loop's start.
- A change to the loop while it plays is heard at once, as after a seek (10 ms out, 10 ms
  in). Stop leaves the position where the play was in the loop.
- The loop is the same for every take of the session; it is forgotten when another session is
  opened, and it is not saved. Not while recording; a recording never loops.

### Deleting in a take

Select something, then press **Delete** or click **DELETE**. What is deleted leaves a gap:
nothing behind it moves.

| To select | Do |
|---|---|
| a clip | click it |
| a track, from start to end | click its header |
| a range, on one track or several | drag over the lanes. It snaps to the ends of clips, the ends of the take and the playhead. |
| more of it | Shift + click: up to there. Ctrl + click: one track more or less. |
| everything | Ctrl + A |
| nothing | Esc, or click an empty place |

- **UNDO** (Ctrl + Z) brings the last deletion back, **REDO** (Ctrl + Shift + Z) deletes it
  again. Each take has its own list. It is kept in the take, so undo also works after a restart.
- The right mouse button on the lanes has the same commands. The menu of a header has
  **Delete from take**.
- What was deleted plays as silence, with fades of 5 ms beside it. You can delete while the
  take plays: it goes on from the same place. Not while recording.
- Only the audio is deleted. The take's automation stays, and the faders go on moving in the
  gap.
- **The WAV files are not changed.** Another program still finds everything in them, and the
  disk space is not freed. To free it, delete the take.

### Deleting a take

**DELETE TAKE…** in the toolbar, or the cross beside a take on the Session tab. After a
question the take's directory is deleted from the disk, with everything in it. **This cannot
be undone.** Stop first. A take that is unfinished cannot be deleted.

## 5. MIDI learn

On Linux, the ALSA backend opens raw MIDI inputs, including ones you plug in
later. The Mac native setup uses CoreMIDI **inputs**, not browser MIDI; see
[Mac MIDI setup](MACOS.md#midi-inputs). The MIDI tab lists the inputs.

**To bind a control:**

1. Open the MIDI tab of the side panel and click **Start MIDI learn**. (On a small
   window the panel closes, so that the controls can be clicked.)
2. Click a fader, a send, a pan, M or S.
3. Move a knob or fader on the controller.
4. Click **Done**.

Or right-click the control and choose **Learn MIDI**. The first movement is only
used to find the controller. From the next one on, the control follows it.

**To remove a binding:** right-click the control and choose **Remove mapping**, or
use **Remove** on the MIDI tab.

What to know:

- A controller is bound to one control only, and a control to one controller. If
  you learn again, the new binding replaces the old one.
- The control jumps to the controller's position. There is no pick-up mode.
- Faders and sends follow the same curve as on the page.
- M and S are on from value 64. If a button sends 127 when pressed and 0 when
  released, set it to toggle on the controller.
- Only control change (CC) messages 0 to 119 work. Notes, pitch bend, 14-bit
  controllers and NRPN do not.
- R and MST cannot be learned in the page.
- With **AUTOMATION** off in LIVE, the controllers do not move the mixer
  ([section 8](#8-playback)). Learning still works.
- There can be 256 bindings.

**Where bindings are stored:** in the session, in `session.json`
([SESSION_FORMAT.md, section 3](SESSION_FORMAT.md#3-sessionjson)). Without an open
session they are lost when the daemon ends. A new session starts with the mixer
and the bindings as they are at that moment. A binding names the controller by its
name, so it works again after the controller was unplugged.

More detail: [PROTOCOL.md, section 5.5](PROTOCOL.md#55-midi).

## 6. Sessions

A session is a directory. It holds the mixer settings, the MIDI bindings, the
choice of sound cards, and the takes.

- **Sessions folder** (Change…) is where new sessions are made and where Open
  looks, `~/BreadMix` at first. Change… shows the folders of the computer the
  daemon runs on (not those of the browser's machine): click a folder to go
  into it, **Up** and **Home** to move, or type a path and press Enter; **Use
  this folder** takes the one shown. Folders that hold a session are marked.
  The daemon remembers the choice in `~/.config/breadmix/sessions-root`
  (`$XDG_CONFIG_HOME/breadmix/` when that is set) and
  starts with it again, unless it is started with `--sessions DIR`, which wins.
- **New…** makes one. The name becomes a directory in the sessions folder;
  **Change…** in the dialog picks another folder for this one session. The
  sample rate and bit depth are chosen here. The new session starts with the
  mixer as it is.
- **Open…** opens one and loads its mixer settings. They replace what is on the page,
  and the engine restarts with the session's sound cards. The list shows the
  sessions in the sessions folder; **Another folder…** finds one elsewhere (a
  click on a marked folder opens it).
- **Clone…** makes a named copy in the sessions folder and leaves the current
  session open. Check **Include recorded takes** to copy the takes, or leave it
  off to copy only the mixer and settings.
- **Close** saves and closes. The session's tracks go from the page and the mixer is
  as on a fresh start: no tracks, two buses, the master at 0 dB, no MIDI bindings.
  The sound cards and the sample rate stay as they are.

BreadMix saves mixer changes, MIDI mappings and applied audio settings automatically,
usually within half a second after you stop editing. Pending changes are also saved
at take start/stop, when you close or switch sessions, and on normal shutdown.
Opening the current session again saves any pending changes without discarding them.

Use **Undo** and **Redo** in the Session panel while the transport is stopped. In
the mixer, use **Ctrl/Cmd + Z** to undo, and **Ctrl/Cmd + Shift + Z** or
**Ctrl/Cmd + Y** to redo. BreadMix keeps the last 128 changes in the active session;
one fader drag is one step. A new edit clears redo. Closing, reopening or switching
the session or restarting the daemon clears history, not the saved changes.
The arrangement has its own undo/redo for cuts. Session undo does not change
recorded audio or bring back a deleted take.

The daemon does not open the last session when it starts. Use **Open…**.

> **Never open the same session in two running daemons.** Opening a session
> repairs takes that look unfinished, and a take that another daemon is
> recording looks unfinished
> ([known problem](ROADMAP.md#6-known-problems)).

## 7. Recording

Click **REC**. It needs an open session, a running engine and at least one armed
track (R). Click stop to end the take. Space does not stop a recording.

**What is recorded:**

- Each armed track, as it comes from the input: before the inserts, the fader, pan,
  mute and solo. One file per track.
- The automation: every move of faders, pans, sends, mutes and solos on the tracks,
  buses and master, whether you used the page or a MIDI controller. The audio and
  the moves are stamped with the same sample counter, so they cannot drift apart.

**What is not recorded:** the master and the buses.

- An armed track without an open input is recorded as silence. A message says so.
- Files are 24 bit unless the session was made with 16 bit. 24-bit samples from
  the card are stored unchanged.
- If a sound card goes away during a take, the take goes on. Its tracks have
  silence there ([SOUND_CARDS.md](SOUND_CARDS.md)).
- There is no overdubbing. REC is refused while a take plays.

Each recording makes a new take, which is selected at once. Nothing is ever overwritten.

## 8. Playback

Choose a take in the arrangement view or in the list of takes on the Session tab. After a
recording the new take is the selected one. Then click the play button.

With the transport stopped, double-click a finished take’s name in the **Session**
side panel to rename it. Press **Enter** or click away to save, or press **Escape**
to cancel. Click elsewhere in the take’s row to open it in the arrangement.
The new name is saved with the take; its numbered folder and recordings stay unchanged.

What the controls show (LIVE / TAKE, [section 3](#3-live-input-or-take)):

- **LIVE**: your own faders, mutes and solos. MIDI controllers move these, and the next take
  records them. A take that plays does not move them.
- **TAKE**: the mix of the chosen take: the faders, pans, sends, mutes and solos as they
  were recorded, at the current position. They move while the take plays. While you record,
  the controls are the live ones.

In TAKE you can change the take:

- Mute or solo a track, or move a fader, pan or send. The change holds for the whole
  take, in place of what was recorded, and has an amber mark. LIVE stays as it is.
- You hear the change at once if the take is playing, otherwise when it plays.
- Changes are kept with the take (`mix.json`). The recording itself is not changed.
- **BACK TO RECORDED** takes all changes of the take back. For a single one, right-click
  the control and choose "Back to the recorded value".
- R, MST and pre / post (a send's letter) are not part of a take. Change them in LIVE.

What you hear:

- The take plays through the mixer, with its buses and master.
- **AUTOMATION** on (lit): you hear the take with its own mix, the one TAKE shows. After the
  stop you hear your live mix again.
- If you move a MIDI controller while such a take plays, LIVE has it at once. You hear it
  when you are back in LIVE. This is also true for the master.
- **AUTOMATION** off: the take plays through the live mix, and you hear every move there
  at once. The recorded moves and the changes made in TAKE are not heard. The switch counts
  from the next play or seek. The controls on the page are then the live ones, also in TAKE:
  set them as you like, with the mouse or a controller.
- **Muting a lane:** with AUTOMATION on, the M at the left of an automation lane in the
  arrangement view leaves that one parameter out: the take plays without its recorded moves
  (and without its change in TAKE), and its control is the live one, as with AUTOMATION
  off. You hear it at once, also while the take plays. Click M again to hear the lane
  again. While a lane is muted, AUTOMATION is amber; a click on it unmutes every lane, and
  the next click turns it off. Muted lanes are the same for every take and are forgotten
  when the session is closed.

What AUTOMATION does elsewhere:

- **In LIVE:** off, your MIDI controllers do not move the mixer, so a knob that is touched
  by accident changes nothing. Learning a controller still works. On, they move it.
- **While recording** it does nothing, and is hidden: every move is recorded.
- Nothing you do during playback is recorded.
- Play stops at the end of the take, unless the loop is on ([section 4](#looping)). It does
  not go on with the next take.
- A take with another sample rate than the engine's is refused.
- A track file that is missing or damaged plays as silence, and a message says so.

## 9. Files on disk

```
~/BreadMix/Friday rehearsal/
  session.json            mixer (with its effects), MIDI bindings, sound card settings
  session.json.bak        the version before
  takes/
    0001/
      take.json           which track is in which file, and the format
      mix.json            changes you made to the take's mix, if any
      track-0003.wav      one file per recorded track
      track-0004.wav
      automation.bmal     the automation log
      automation.mid      the automation as a MIDI file
      edits.json          what you deleted in the take, if anything
    0002/
  cache/                  waveform pictures. Can be deleted at any time.
  exports/                audio you exported (below)
    take-0001-20261204-060312-master/
      take-0001-master.wav
      export.json         what was exported: take, range, format, levels
```

- The number in `track-0003.wav` is the track's internal number, not its place in
  the mixer. `take.json` has the names.
- The files are WAV. Above 4 GiB a file becomes RF64, in the same place. At 24 bit
  and 48 kHz that is after 8 h 17 min for a mono track and 4 h 8 min for a stereo
  track. Other programs must support RF64 to open such a file.
- All files of a take have the same length and start at the same sample. In another
  program, put them all at the same position.
- `automation.bmal` is the complete record of the moves, and what BreadMix plays
  back. `automation.mid` is a copy for other programs. It has 7-bit values, so it
  is coarser. To line it up with the audio, import it at the start of the take in
  a project at 120 BPM. Its CC numbers are fixed (7 = fader, 10 = pan, 12 = mute, 13 = solo,
  20 and up = sends) and do not depend on your MIDI bindings.

To go back to a take as it was recorded, delete its `edits.json` while the session is
closed.

### Exporting audio

A take can be exported as audio files that any other program opens:

- **the master**: the mix, as Play plays it (its moves, your changes to the take's
  mix, deletions, muted lanes, the mixer), or
- **stems**: one file per track of the take: what the track itself sends to the
  master, after its fader and pan, without its sends (the buses). A track that is
  muted, or silenced by another track's solo, is silent in its stem, as you hear it.
  The master can come along. Or
- **one track**, the same as its stem.

Over the whole take or over a range of it, to the sample, as **WAV** (24 or 16 bit,
the take's sample rate) or **MP3** (128 to 320 kbit/s). The export uses the mix as it
is when you start it; you can go on working, also recording, meanwhile (while
recording, exports write slowly to leave the disk to the recorder). Several exports
wait their turn.

The files are made on the computer that runs BreadMix, in the session's `exports/`
folder, and the page downloads them from there: also a page opened on another
computer. They stay in `exports/` until you delete the export. An export that cannot
finish (the disk is full: an export always leaves 1 GiB free; a file of the take
cannot be read) leaves no files behind and says why.

- Levels above full scale are clipped in the file; the export says how many samples
  were, so that you can lower the master and export again.
- **MP3** uses the LAME encoder included with BreadMix.
  MP3 players that read LAME's header (most do) play exactly the exported range;
  others add a few milliseconds of silence at the start.

Every detail: [SESSION_FORMAT.md](SESSION_FORMAT.md).

## 10. Disk space and slow disks

Size per mono track. A stereo track takes twice as much.

| Format | Per hour |
|---|---|
| 44.1 kHz / 24 bit | 476 MB |
| 48 kHz / 16 bit | 346 MB |
| **48 kHz / 24 bit** | **518 MB** |
| 96 kHz / 24 bit | 1037 MB |

So 16 mono tracks at 48 kHz / 24 bit need 8.3 GB per hour, and 66 GB for 8 hours.
Waveform pictures add 0.6 %. The automation log takes 24 bytes per change.

**DISK LEFT** at the bottom of the side panel shows how long you can still record with the tracks that are
armed. The page warns below ten minutes.

**When the disk is nearly full,** the take ends by itself, while there is still room to
close the files properly: when less than 64 MiB plus ten seconds of the take is
left. A message says "Take N was stopped early". The files are valid. A new take is
refused until there is room.

**When the disk is slow,** the audio waits in memory. The memory holds at least 4
seconds of audio, and more with fewer tracks: over 30 seconds with 16 mono tracks at
48 kHz. If that is not enough, the missing part is silence in every file, so the
tracks stay aligned. **DROPPED** counts these frames, and a message says so at the
end of the take.

**While playing from a slow disk,** the missing parts are silent and the take stays in
time.

## 11. Crash recovery

While a take is recorded, its files are brought up to date every 2 seconds. If
the daemon is killed, the computer crashes or the power fails, the take stays on
the disk in a state that can be repaired.

**To repair it:** start the daemon and open the session (Session tab, **Open…**).
That is all. There is no separate command. The message "Repaired 1 unfinished
take(s) in this session" appears, and the take is marked "repaired after a crash: its
end is missing".

The repair cuts all tracks to the same length, so they stay aligned, and cuts the
automation at the same place. It cannot bring back what had not reached the disk.

**How much is lost:**

- Daemon killed (`kill -9`): in the tests on the development machine 52 ms on average
  on an idle disk, at most 1861 ms with other programs writing heavily to it
  ([integration.md](notes/integration.md)).
- Power cut: not tested. By design up to the last 2 seconds, plus the time the disk
  needs to write.

An unfinished take cannot be played before it is repaired. Its directory holds a file
named `RECORDING`. After the repair there is a file named `RECOVERED` instead, with
the length that was kept. Do not delete `RECORDING` by hand: without it the take is
taken for complete and is never repaired.

Recovery does not write `automation.mid`.

To see recovery for yourself without risk, use the test signals and a directory of
your own:

1. `build/breadmixd --backend dummy --sessions /tmp/bm-try`
2. Make a session in the page, click REC, wait ten seconds.
3. In another terminal: `pkill -9 -f bm-try` (it ends only the daemon that was
   started with that directory)
4. Start the daemon again with the same command, and open the session.
