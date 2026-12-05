# Master channel strips on BreadMix Mac

| Mac Chrome, CSS viewport | Pinned Master demo | BreadMix, native daemon |
| --- | --- | --- |
| Desktop · 1440 × 900 | [original](master-1440.png) | [port](breadmix-1440.png) |
| Phone · 390 × 844, touch emulation | [original](master-390.png) | [port](breadmix-390.png) |

Reference: [Master web at 2f2fe7c](https://github.com/bread-modular/big-modular/tree/2f2fe7c4d937274721a5d78047e54ac94ba934e5/modules/32bit/firmware/master/web).
Downloaded the two unmodified files side by side, served locally, opened `/?demo=1`.
SHA-256: `index.html` **e788d2a66646879e08105ab298c6c923ad15170328131b8e38112d6c46a8872e**;
`demo.js` **9506bc714f559e82274651412704a5e9af4494d13d0baed92b35536e9f57b99c**.
Neither reference file is loaded by BreadMix.

## What the comparison shows

- The original `buildStrip` sequence is header/OFF/S, input trim and send (or feed description), device chain, then level/peak, fader/meter and typed dB. BreadMix uses that same sequence, arc geometry, 24 px thumb, taper, collision-hidden ticks, 180 px knob and 150 px fader travel, Shift fine adjustment and double-tap reset. The native send range/default and pre/post switches remain BreadMix's, not the firmware's fixed parallel feed.
- Desktop strips measure **206 px** in both renders. Original Kick fader travel area: 66 × 119 px; port: 66 × 435 px. BreadMix only opens the lower editor on request and keeps its transport, session sidebar and pinned return/master bank. No placeholder panel is used to force matching heights.
- Phone strips measure **93 vs 92 px** (original vs port); all four fit in this session and the fader rails align across tracks, bus and master. Original Kick fader area: 48 × 417 px; port: 48 × 308 px. The space pays for input selection, arm, pan, MST/GRP, insert chooser and track/group/bus creation. Larger sessions scroll; Master stays reachable. This is a phone viewport on Mac, not an iPhone hardware test.
- The reference demo invents its meters. BreadMix uses raw input and post-fader output frames from the native mixer; stereo strips retain two channels. The horizontal input bar measures what is recorded, **before trim**. No synthetic reduction bar or hardware CV/MODE/LED mapping. Header clicks retain BreadMix's track/group menu rather than opening a firmware channel panel.
- The insert power switch, name and desktop parameter summary are separate from the round `+`. Drag an occupied pill vertically or use Alt+Up/Down to rotate the native chain. Empty positions remain holes; settings and bypass travel with the effect. BreadMix requires stopped transport for this undoable structural edit.

## Verification on Mac

Both pairs are browser screenshots, not mockups. For the port, `build/tests/test_arrange_rig --serve` ran the real server, engine and recorder on its dummy audio device in a disposable session. Chrome used real mouse/key/touch input. A filter at slot 1 and a bypassed limiter at slot 3 exchanged positions with Alt+Down, then exchanged back by dragging without opening the FX editor. A trim drag reached +6 dB, and typed gain −4.5 dB and a pre-fader send survived page reload. After the initial touch slop, a phone trim drag reached +12 dB and also survived reload. Created a group, folded both members, undid it, recorded a take, stopped and opened Arrangement. No hardware audio quality or latency claim.

`tests/test_mixer.c` checks the signal, not just the returned parameter: with a non-commutative insert, output is `(source × trim + insert offset) × fader`, while the raw input peak is unchanged.

The standalone `build/breadmixd --backend dummy --mode realtime --signal sine` also wrote −7.5 dB trim to `session.json` and returned it unchanged after `session.close` / `session.open`. The native mixer suite reported `23 tests, 988 checks: ok`. The prescribed `make check UI=1` stopped at browser preflight because Firefox is unavailable; the Chrome evidence is a targeted check, not a pass of that gate.
