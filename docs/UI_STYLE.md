# BreadMix UI style

The BreadMix page (phase e) must look like the Bread Modular **32bit Master**
tool. This document records that page's design tokens and control shapes so
the look can be reproduced without opening it, and then says how BreadMix
uses them.

Reference (read-only, do not modify):
`/home/azero/data/projects/big-modular/modules/32bit/firmware/master/web/index.html`
(one file, 2588 lines: CSS in lines 34–487, markup 489–547, script after).
Everything in sections 1–6 is taken from that file; class names are the
reference's own and should be reused. Section 7 is BreadMix's adaptation.

The page is one vanilla HTML / CSS / JS file with no build step and no
external resource: no web fonts, no icon font, no images. Icons are inline
SVG paths.

## 1. Tokens

### 1.1 Colours (`:root`, `color-scheme: dark`)

| Variable | Value | Used for |
|---|---|---|
| `--surface-0` | `#121211` | page background; wells: slots, cards, inputs, charts |
| `--surface-1` | `#1a1a19` | strips, side panel, panels |
| `--surface-2` | `#232321` | buttons, hover and selected rows |
| `--surface-3` | `#2c2c29` | knob body, toast |
| `--line` | `#34342f` | every border and divider (1 px) |
| `--grid` | `#262624` | chart grid lines |
| `--text-primary` | `#f0efec` | values, names, fader thumb line |
| `--text-secondary` | `#c3c2b7` | button text, read-outs |
| `--text-muted` | `#8f8e85` | captions, units, tick labels, hints |
| `--track` | `#2e2e2b` | the unlit part of meters, fader slot, knob arc |
| `--accent` | `#e3a443` | amber: everything that is *set* or *acts* |
| `--accent-dim` | `#8a6a35` | focus ring, selected-card border |
| `--accent-ink` | `#1a1408` | text on an accent background |
| `--level` | `#b9b8ae` | meter fill in the normal range |
| `--warning` | `#fab219` | meter above −6 dB, unsaved badge |
| `--critical` | `#d03b3b` | meter above −1 dB, clip tag, active "off" button |

Literal colours outside the variables: fader thumb border `#66655e`, thumb
gradient `#55554f → #393935`, knob body stroke `#3b3b37`, zero grid line
`#3a3a36`; shadows `#0008`, `#000a`, scrim `#0009`.

**The colour rule** (a comment in the reference says it): *one accent for
everything that is set or acts; meters stay neutral.* Amber marks state the
user chose (a switch that is on, a selected thing, a knob's value arc, a
primary action). Level meters are grey and only turn yellow and red by
level. Red otherwise means "off / stopped / clipped". There is no green.

### 1.2 Type

- One family everywhere:
  `system-ui, -apple-system, "Segoe UI", Roboto, sans-serif`.
  Base `13px / 1.35`. Buttons, inputs and selects inherit font and colour.
- Monospace only for the log: `11px/1.4 ui-monospace, Menlo, Consolas,
  monospace`.
- Every number that changes uses `font-variant-numeric: tabular-nums`.
- SVG text inherits the family; axis labels are 9 px.

| Role | Size | Weight | Tracking | Case | Colour |
|---|---|---|---|---|---|
| brand | 15 px | 700 | 0.08em | as typed ("32bit MASTER") | primary |
| brand subtitle | 12 px | 400 | 0 | — | muted |
| strip name `.sname` | 12 px | 700 | 0.12em | upper | primary |
| strip subtitle `.ssub` | 11 px | 400 | — | — | muted |
| caption `.cap`, group title `h4`, card title `h5` | 10 px | 600 (`.cap` normal) | 0.09–0.1em | upper | muted |
| button `.btn` | 13 px | 400 (600 primary / active) | — | — | inherit |
| toggle `.tg` | 11 px | 600 | 0.04em | — | secondary |
| small button `.mb` | 10 px | 700 | 0.04em | — | muted |
| slot name | 12 px | 600 | — | — | primary |
| slot summary, info, hints | 11 px | 400 | — | — | muted |
| value boxes, read-outs | 11–13 px | 400 | — | — | primary / secondary |
| fader tick label | 9 px | 400 | — | — | muted |

Button labels are centred on their capital letters:
`line-height: 1; text-box: trim-both cap alphabetic;` on `.btn, .bbtn, .tg,
.seg button, .mb, .mini, .tab`. That is why buttons have fixed **heights**
and horizontal padding only.

### 1.3 Spacing, radius, borders

- `* { box-sizing: border-box }`. The page fills the viewport and does not
  scroll (`body { overflow: hidden }`); areas scroll inside themselves.
- Gaps in use: 2, 3, 4, 6, 8, 10, 12, 14 px. Strip to strip 10 px; page
  padding 12–14 px; inside a strip section `6px 10px 7px`; inside a card
  `8px 10px`, gap 6 px.
- Radius: strips and panels 8 px; slots, cards, charts 6 px; `.btn` 5 px;
  toggles, segments, value boxes 4 px; small buttons, thumbs, tags 3 px;
  meters 2–3 px; lamps and power dots are circles.
- Borders: always `1px solid var(--line)`. Hover on a clickable thing:
  border becomes `--text-muted`. Selected: border `--accent` (and background
  `--surface-2`).
- Shadows are rare: fader thumb `0 2px 4px #0008`, a dragged slot
  `0 6px 16px #000a`. No gradients except the fader thumb.
- Disabled: `opacity: 0.4`; switched-off sections `0.45`; off controls
  `0.35`. Nothing is hidden for being off: it is dimmed.
- Transitions are short and few: 0.12 s (a slot making room), 0.18 s (the
  drawer), 0.2 s (toast).

## 2. Page layout (reference)

```
#app: grid, columns  minmax(0, 1fr)  var(--side-w) = 252px,  height 100vh
┌───────────────────────────────────────────────┬────────────┐
│ #mixer   flex row, gap 10, padding 12 14 10,  │ #side      │
│          justify-content: safe center,        │ surface-1, │
│          overflow auto                        │ border-left│
│  [strip] → [strip] → [strip] → [strip]        │ padding    │
│                                               │ 14 14 10,  │
├───────────────────────────────────────────────┤ column,    │
│ #detail  height var(--panel-h) = 400px,       │ gap 12     │
│          margin 0 14 12, surface-1, radius 8  │            │
└───────────────────────────────────────────────┴────────────┘
```

Side panel, top to bottom: brand with subtitle; a group of full-width
buttons; status badges; tabs; a note; `.sgroup` blocks (a 10 px upper-case
`h4` over its content, gap 6 px); a two-column grid `.two` of buttons; the
log filling the rest.

Small screens (`body.mobile`): the strips fill the screen under a 36 px bar
(`#bar`: surface-1, bottom border), the side panel becomes a drawer from the
right (`min(320px, 88vw)`, `translateX(100%)` → 0 in 0.18 s, shadow
`-8px 0 24px #0008`, scrim `#0009`), a detail opens full screen.

## 3. The channel strip

`.strip`: `flex: 0 0 206px`, column, `--surface-1`, `1px solid --line`,
radius 8, `overflow: hidden`, `min-height: 330px`. Sections are stacked and
separated by a 1 px `--line` border on top; the fader section takes the
remaining height.

```
┌──────────────────────────┐
│ KICK  IN L        OFF  S │  .stop: header button + .mbtns
├──────────────────────────┤
│ TRIM          SEND → PAR │  .sec.input: two columns (.io), each: caption, knob + value box,
│ (◔) [ 0.0]    (◔) [-12 ] │               under the trim a 4 px level bar
│ ▂▂▂▂▂▂▂                  │
├──────────────────────────┤
│ ● Gate   thr −40 dB    ⋮ │  .sec.devs: effect slots (min-height 174 px so faders line up)
│ ● EQ     ...           ⋮ │
├──────────────────────────┤
│ LEVEL           −3.2 dB  │  .sec.fad: caption with the held peak at the right
│   12 ─                   │
│    0 ━   ┌──┐  ▮         │  .fadrow: [GR bars] fader (66 px) level meter (10 px), gap 10
│  −12 ─   └──┘  ▮         │
│  −48 ─         ▮         │
│ GR 0 dB        [ −3.0 ]  │  .fadfoot: text left, value box right
└──────────────────────────┘
```

- **Header** `.shead`: a full-width button, padding `8px 10px 6px`, name and
  subtitle on one baseline (gap 8). Hover: `--surface-2`. Selected `.sel`:
  `--surface-2` and `box-shadow: inset 0 -2px 0 var(--accent)` (an amber
  underline).
- **Strip buttons** `.mb` (in `.mbtns`, gap 3, right of the header): height
  19 px, padding `0 5px`, radius 3, `--surface-2`, border `--line`, text
  muted 10 px / 700. On: **OFF** (mute) → background and border
  `--critical`, text `#fff`; **S** (solo) → background and border
  `--accent`, text `--accent-ink`.
- A muted strip (`.strip.silent`): fader section and name at opacity 0.4.
- **Caption** `.cap`: 10 px upper-case muted, `display: flex;
  justify-content: space-between`, margin-bottom 4. A clip tag inside it:
  `<b>▲ CLIP</b>`, white on `--critical`, radius 3, padding `0 4px`, shown
  for 2 s. The held peak (`.peak`): normal case, tabular, `--text-secondary`.
- Flow arrows between strips (`.flow`): a muted `→`, 20 px, centred
  vertically.

## 4. Controls

### 4.1 Fader

`.fader`: `position: relative; width: 66px; cursor: ns-resize;
touch-action: none; border-radius: 6px`. Its height is whatever the strip
gives it (`.fadrow { flex: 1; min-height: 50px }`).

- **Slot**: `::before` at `left: 43px`, `top: 6px`, `bottom: 6px`, 4 px
  wide, `--track`, radius 2.
- **Thumb** `.fthumb`: `left: 28px`, 34 × 24 px, radius 3, border
  `1px solid #66655e`, `background: linear-gradient(#55554f, #393935)`,
  shadow `0 2px 4px #0008`. A 2 px horizontal line across its middle
  (`::after`, 3 px inset each side) in `--text-primary`; `--accent` when the
  fader has keyboard focus.
- **Position**: `bottom: calc(n * (100% - 24px))`, `n` = 0..1 normalised
  value. So the thumb travels the fader's height minus its own.
- **Scale** `.ftick`: a 1 px line 6 px wide at `left: 18px` in
  `--text-muted`, with its label (9 px, tabular, muted) to the left
  (`right: 9px; top: -6px`). The 0 dB tick (`.zero`) is 8 px wide at
  `left: 16px` in `--text-primary`. Tick position:
  `bottom: calc(n * (100% - 24px) + 12px)`.
  Marks, most important first: **0, −48, +12, −12, −24, +6, −6** dB; a mark
  that would land within 14 px of one already shown is hidden (a
  `ResizeObserver` decides), so short faders show fewer. Minus signs are
  typeset as `−` (U+2212).
- **Taper**: position = ((value − min) ÷ (max − min))², i.e. `FADER_TAPER =
  2`: the top of the travel is stretched. BreadMix uses exactly this
  (`fader_taper` in the `hello` message, `bm_fader_pos_to_db`).
- **Gestures** (shared with knobs, `dragValue`): press and drag vertically,
  the full range in **150 px** of travel (knobs: 160 px on panels, 180 px on
  strips) regardless of the control's size; **Shift = fine** (×0.2);
  **double-click = default value**; arrow keys step by 1 % of the travel
  (Shift: 5 %); on touch the finger must move 10 px before the value does.
  The element has `role="slider"`, `tabindex="0"`, `aria-label`,
  `aria-valuetext`. The pointer is captured for the drag.
- **Focus**: `box-shadow: 0 0 0 2px var(--accent-dim)`, no outline.

### 4.2 Level meter

`.vlevel`: 10 px wide, full height of the fader row, `--track`, radius 3,
`overflow: hidden`.

- `.fill` grows from the bottom; height `pct(dB)` with
  `pct = clamp(100 × (dB + 60) ÷ 60, 0, 100)`: a linear dB scale from −60 at
  the bottom to 0 at the top.
- Fill colour by level: `--level` up to −6 dB, `--warning` above −6,
  `--critical` above −1.
- `.hold`: a 2 px line in `--text-primary` at opacity 0.8 at the held peak;
  the peak is held 1.5 s, then follows the level. The same held value is
  the number in the caption ("−3.2 dB", "−∞" at or below −100).
- Gain-reduction bars `.vgr` (6 px wide, 3 px apart, fill in `--accent`
  growing **down** from the top, 0..24 dB) sit left of the fader. BreadMix
  has no dynamics in v1 but keeps the shape for later.
- Horizontal mini bar `.hbar`: 4 px high (3–6 in places), `--track`,
  radius 2, `.fill` from the left; grey for level, amber for "amount".

Meters redraw from a timer / incoming data, not from CSS transitions.

### 4.3 Knob

An SVG, `viewBox="0 0 48 48"`, drawn 34 × 34 px on strips (`svg.knob`) and
40 × 40 px in panels (`.kn svg`), centre (24, 24):

- `.ktrack`: an arc of radius 19 from −135° to +135° (0° is up; a 270°
  sweep open at the bottom), `stroke: --track`, width 3.5, round caps, no
  fill.
- `.kval`: the same arc from the origin to the value in `--accent`. The
  origin is the minimum, or the position of 0 for a bipolar control (the
  arc then grows left or right from the top: use this for **pan**).
- `.kbody`: a circle of radius 13, fill `--surface-3`, stroke `#3b3b37`.
- `.kptr`: a line from radius 4 to radius 12 at the value's angle,
  `--text-primary`, width 2, round caps.

On a strip the knob stands alone with a value box beside it (`.knobrow`,
gap 10). In panels it is a column `.kn`, 64 px wide: label (10 px muted;
click = default), knob, value (11 px tabular secondary; click = type a
number, the field then has an amber border).

### 4.4 Value box

`.vbox input`: 58 px wide (46 px in the two-column strip area),
`--surface-0`, `1px solid --line`, radius 4, padding `2px 4px`, right
aligned, tabular; the unit follows in muted 12 px. Typing a number and Enter
(or leaving the field) sets the value; a level at its minimum reads `off`
and `off` can be typed.

### 4.5 Buttons and switches

| Class | Size | Idle | On / primary |
|---|---|---|---|
| `.btn` | height 30, padding `0 10px`, radius 5 | `--surface-2`, border `--line` | `.primary`: `--accent` bg + border, `--accent-ink` text, 600. `.active`: `--critical` bg + border, white, 600. |
| `.tg` (toggle) | height 22, padding `0 10px`, radius 4 | `--surface-2`, border `--line`, text secondary 11 px / 600 | `.on`: `--accent` bg + border, `--accent-ink` |
| `.seg` (one of several) | buttons height 20, padding `0 8px`, 1 px `--line` between; outer radius 4 | `--surface-2`, text secondary 11 px | `.sel`: `--accent` bg, `--accent-ink`, 600 |
| `.mb` (strip button) | height 19, padding `0 5px`, radius 3 | `--surface-2`, border `--line`, muted 10 px / 700 | see section 3 |
| `.mini` | height 20, padding `0 6px`, radius 4 | `--surface-2`, border `--line`, secondary 11 px | — |
| `.bbtn` (bar) | height 28, padding `0 9px`, radius 4 | `--surface-2`, border `--line`, 11 px / 700 / 0.04em | `.warn`: border and text `--warning`. `.active`: `--critical`, white. |
| `.tab` | height 30, no background, bottom border 2 px transparent | muted 12 px / 600 | `.sel`: text primary, bottom border `--accent` |
| `.pwr` (power dot) | 14 × 14 circle, border 2 px muted, transparent | | `.on`: `--accent` fill and border, glow `0 0 5px` accent at 60 % |

Hover on `.btn`, `.mb`, `.mini`: border `--text-muted`. Icon buttons
(`.ico`): inline SVG, `stroke: currentColor; stroke-width: 2; fill: none;
round caps and joins`, colour `--text-secondary`.

### 4.6 Status pieces

- **Badge** `.badge`: an 8 px dot and 12 px text (secondary), gap 7. Idle
  dot `--text-muted`. `.on`: dot `--accent` with glow `0 0 6px`. `.warn`:
  text and dot `--warning`.
- **Lamp** `.lamp`: 9 px circle, `--track`; `.on`: `--accent` with glow.
- **Status table** `.status`: two columns (`auto 1fr`, gap `4px 10px`),
  labels muted 12 px, values (`<b>`) primary 600 tabular, right aligned.
- **Note** `#note`: 12 px secondary, line-height 1.45, a 2 px left border
  `--line` and 8 px left padding; as an error the border is `--critical` and
  the text primary.
- **Toast**: `--surface-3`, border `--line` (`--critical` for errors),
  radius 8, padding `9px 12px`, 12 px, shadow `0 6px 20px #000a`, bottom
  centre.
- **Mapping tag** (a control that is attached to a hardware control):
  `::after` on the label: 8 px / 700, `--accent-ink` on `--accent`, radius
  3, padding `0 3px`. BreadMix uses it for MIDI-mapped controls.

### 4.7 Slot

`.slot` (an effect in a strip): grid `16px 1fr 10px`, `--surface-0`, border
`--line`, radius 6, padding `4px 6px 4px 8px`: a power dot, name (12 px /
600) over a one-line summary (11 px muted, ellipsis), a grip of dots
(`radial-gradient`, 5 px pitch, opacity 0.35 → 0.8 on hover). Hover: border
muted. Selected: border `--accent`, background `--surface-2`. Off: body at
0.45. BreadMix shows its empty insert slots with this shape, dimmed.

### 4.8 Cards and charts

`.card`: `--surface-0`, border `--line`, radius 6, padding `8px 10px`, a
10 px upper-case muted title. `.chart`: the same box with an absolutely
positioned SVG, title top-left (10 px upper-case muted) and read-out
top-right (11 px tabular secondary); grid lines `--grid`, the zero line
`#3a3a36`, axis text 9 px muted.

## 5. Behaviour worth copying

- A control changes the sound while it is dragged; changes are sent at most
  every 30 ms (`setInterval(flushSets, 30)`), plus the final value.
- A value shown in several places has one source and several views; a view
  being dragged is not overwritten by incoming updates (`view.busy`).
- Titles (tooltips) say what the control does and how to reset it
  ("drag up / down, double-click = 0.0 dB").
- Nothing jumps: fixed heights for buttons, tabular numbers, strips of
  equal section heights so faders line up across strips.
- The window title and the brand are the product name in the same style:
  "32bit MASTER" there, **"BREADMIX"** here (15 px / 700 / 0.08em), with a
  muted 12 px subtitle.

## 6. Copy-ready CSS core

The variables and the base rules, as in the reference:

```css
:root {
  color-scheme: dark;
  --surface-0: #121211; --surface-1: #1a1a19; --surface-2: #232321; --surface-3: #2c2c29;
  --line: #34342f; --grid: #262624;
  --text-primary: #f0efec; --text-secondary: #c3c2b7; --text-muted: #8f8e85;
  --track: #2e2e2b;
  --accent: #e3a443; --accent-dim: #8a6a35; --accent-ink: #1a1408;
  --level: #b9b8ae; --warning: #fab219; --critical: #d03b3b;
}
* { box-sizing: border-box; }
html, body { height: 100%; }
body {
  margin: 0; background: var(--surface-0); color: var(--text-primary); overflow: hidden;
  font: 13px/1.35 system-ui, -apple-system, "Segoe UI", Roboto, sans-serif;
}
button, input, select { font: inherit; color: inherit; }
.btn, .bbtn, .tg, .seg button, .mb, .mini, .tab { line-height: 1; text-box: trim-both cap alphabetic; }
```

For anything not described here, open the reference and copy the rule.

## 7. BreadMix's use of the style

These are instructions for phase e; they adapt the reference to a mixer with
many strips. Where they differ from the reference, this section wins.

**Layout.** Same two columns: mixer left, side panel (252 px) right. The
mixer area is one row of strips that scrolls horizontally: tracks first, in
`state.tracks` order, then (after a `.flow` arrow) the buses, then the
master. Buses and master stay visible at the right edge while the tracks
scroll (`position: sticky; right: 0` on their container). The mixer takes the
full height until an insert slot is clicked: then the insert editor, the
reference's `#detail` panel, sits under it (section 9). Above the
strips a transport bar in the style of `#bar` (36 px, `--surface-1`).

**Strip width.** 16 tracks must fit a laptop screen without scrolling:
tracks are **92 px** wide and use the reference's *narrow* metrics
(`body.narrow` there): fader 48 px wide with the slot at `left: 35px`,
thumb `left: 24px; width: 24px`, ticks `left: 16px; width: 5px` (zero:
`left: 14px; width: 7px`), tick labels 8 px, meter 8 px wide, strip name
11 px / 0.06em, section padding `5px 5px 6px`, strip buttons height 26 px
filling the width. Buses and the master use the full 206 px strip of
section 3 with stereo meters.

**A track strip, top to bottom.**

1. Header: name (click to rename), and under it the input as subtitle
   ("USB 1", "USB 3+4"; click to choose device and channel).
   Input trim (dB) is in the track name menu.
2. Strip buttons: **M** (mute → `--critical` when on, like the reference's
   OFF), **S** (solo → `--accent`), **R** (record arm → `--critical` when
   armed; it pulses only while recording).
3. Sends: caption "SENDS", then a two-column grid of 30 px knobs
   (`svg.knob`), one per bus, each with the bus's letter under it (A, B,
   C… in bus order, as in Ableton). A send at −60 dB reads `off` and its
   knob is dimmed (`opacity: 0.35`).
4. Pan: a bipolar knob (arc from the top), caption "PAN", no value box
   (the value, "L 30", "C", "R 12", is in the knob's tooltip and aria text).
   On a track, **MST** sits on the same row, right of the knob.
5. Inserts: the caption "INSERTS" over the strip's occupied slots and Add control (section 9).
   Collapsible; collapsed by default when the window is shorter than 860 px
   (the reference's breakpoint).
6. Fader section: caption "LEVEL" with the held output peak; the fader; to
   its right two meters side by side for a stereo track, one for mono,
   showing the **output** level; to its left, in the place of the
   reference's gain-reduction bars, a thin (5 px, `.vgr` width) **input**
   meter in `--level`: the level that goes to disk. A clip on the input
   shows the `▲ CLIP` tag in the caption.
7. Foot: the fader value box.

**Groups (layout A).** A group is a bus with the role "group" (the page's
reading of it: `web/js/group_model.js`). Its strip is the bus strip, with
the bus's width and sections (no sends, no arm, no input), and stands in the
row of tracks where its first track is; all its tracks follow it. The marks
are neutral, the accent stays for what is set: a 3 px bracket in
`--text-muted` at 60 % over the group's strip and its tracks, 7 px above
them; the group's strip and its tracks on `--surface-2` at 45 %; the group's
header on `--surface-2`; the tracks a step in (8 px before the first and
after the last). The fader section keeps the tracks' height, so every scale
still lines up. Beside the group's name a `.gdisc` button (20 px, 3 px
radius, `−` or `+` and the number of tracks) hides and shows its tracks; it
is `aria-expanded` and names the strips it hides in `aria-controls`. A
track in a group shows **GRP** where others show **MST**. In the
arrangement the group's header (`--surface-2` at 80 %, the bracket as an
inset line on top) has the lanes' arrow for its own automation and the same
`.gdisc` (16 px high); its tracks' headers are set in by 12 px with a 2 px
rail of the bracket's colour at the left. The group's lane is empty: it
has no clips. The two folds stay apart: the arrow opens and closes the
lanes of that header only, `.gdisc` shows and hides the tracks only, and a
hidden track keeps its own lanes open or closed for when it comes back.

**Meters** use the scale of 4.2 (−60..0 dB, linear in dB) and its colours,
fed by the binary meter frames (PROTOCOL.md section 6): −32768 draws an
empty meter; a value above 0 lights the clip tag for 2 s. Hold 1.5 s.

**MIDI learn.** Right-click (long-press on touch) a fader or send knob →
a small menu: "Learn MIDI", and if mapped "Remove mapping (CC 7 ch 1)".
While learn is armed for a control it has an amber focus ring
(`0 0 0 2px var(--accent)`) and the side panel shows a `.badge.warn`
"Move a controller…" with a Cancel `.mini` button. A mapped control carries
the mapping tag of 4.6 on its caption ("CC7").

**Transport bar.** Left to right: record (`.bbtn`; `.active`, red, while
recording), play, stop (icon buttons, inline SVG), the position as
`h:mm:ss.t` in tabular 15 px, a `.tg` "Automation" (on = replay). While recording the bar's
bottom border is `--critical`.

**Side panel.** Brand "BREADMIX" with the session name as subtitle. Then
groups (`.sgroup`): *Session* (New, Open, Save as `.btn`s in a `.two` grid);
*Engine* (a `.badge` "Running 48 kHz / 256", device selectors, a `.badge.warn`
when the audio thread is not realtime); *Status* (the `.status` table: CPU
load, xruns, disk time left, dropped blocks, drift per extra device;
numbers that should be 0 turn `--warning` when they are not); *MIDI*
(ports, number of mappings); then the log.

**What to keep exactly:** the palette, the single system font and its sizes,
1 px `--line` borders, the radii, the fader thumb, the knob, the meter
colours and scale, the button states, amber for "set / acts", grey meters,
red for off / record / clip, dimming instead of hiding, and the gestures of
4.1.

### 7.1 As built (phase e)

Where the page in `web/` departs from or adds to the text above:

- **Buses and master are 100 px wide** (narrow metrics, stereo meters) below
  a window width of 2300 px; with 206 px each they would leave room for four
  tracks on a laptop. If they would take more than 48 % of the mixer, only
  the master stays pinned and the buses scroll with the tracks.
- **Faders of all strips line up**: buses and master take the height of the
  tracks' fader section and leave the space above it empty.
- **Touch**: faders and knobs use `touch-action: pan-x`, so a sideways swipe
  that starts on one scrolls the mixer.
- **Wheel** on a fader or knob: 2 % of the travel per notch, Shift = fine.
- **Sends** are lettered knobs with no value box (the value is in the
  knob's tooltip and aria text). The letter (`.sletter`) is the pre / post
  switch: amber = pre-fader. There is no "+ send" on a track: **+ Bus**
  adds a bus, and its send appears on every track. A bus strip's subtitle
  is its letter ("send C"). **MST** right of the pan knob is `to_master` (outlined in amber
  when on, because it is on for almost every track).
- **MIDI learn** also has a mode (Start MIDI learn on the MIDI tab of the side panel,
  not in the bar): a click on a control arms it. Pan, mute and solo can be
  learned too.
- **AUTOMATION** in the bar is a `.tg` with three looks: off (plain), on
  (`--accent`), on with lanes muted (outlined in `--warning`). Each
  automation lane's header has a small M, filled `--warning` when the lane
  is muted; a lane that is not heard is drawn in `--text-muted`.
- **Recording** tints the whole bar, frames the mixer in `--critical`, shows
  "RECORDING TAKE n" and changes the window title and icon.
- **LIVE / TAKE** is a `.seg` in the bar, before MIXER / ARRANGE. In TAKE an
  amber line under the bar names the take, changed controls have an amber
  mark, and what a take does not have is disabled. LIVE is the mixer only
  (ARRANGE is disabled) with no take selected in the list; LIVE is disabled,
  with a tooltip that says why, while playing and recording.
- **Side panel**: the four tabs (Session, Audio, MIDI, Status) are its top
  row, at the bar's height; no brand and no close button (the menu button
  toggles it; below 1101 px it is the drawer of section 2, closed also by Esc
  and the scrim). The Session tab is the session's name (click: its folder)
  with New, Open, Save and Close as 26 px icon buttons, then the takes, which
  take the rest of the height. At the bottom, on every tab, a footer with the
  status tiles (ENGINE, CPU, XRUNS, DROPPED, DISK LEFT: `--surface-0` wells,
  `--warning` when they should be looked at; click = their tab) and the
  connection, engine and realtime badges. The bar has no status numbers; a
  closed panel puts a `--warning` dot on the menu button for no connection,
  a stopped engine or less than 10 min of disk.
- **Meters** are elements moved by transforms, not canvases: cheaper in a
  browser without a GPU.

## 8. The arrangement view (phase i)

The second view: one take on a timeline, the selected one or the one being
recorded. It uses the tokens and controls above;
only what is new is described here. Not a copy of another program's look:
dark surfaces, grey sound, amber for what was set.

**Switching.** A `.seg` MIXER / ARRANGE at the end of the transport bar's
controls (MIX / ARR below 1400 px), and the key **Tab** (**V** too). Tab
switches in a take and while recording; in LIVE, the mixer only, it does
nothing. In a field, a dialog or a menu Tab still moves from control to
control, and Shift + Tab does that everywhere: the page stays usable from the
keyboard. Transport bar, side panel, recording frame, learn
mode and the right-click menu of a control are the same in both views.

**Page.** Top to bottom: a 30 px tool row (`--surface-1`, `.mini` buttons:
the take `select` and DELETE TAKE…; DELETE, UNDO, REDO; FIT, zoom − +, FOLLOW,
AUTO LANES, lane height − +; then the time in view or selected, 11 px muted
tabular). The take `select` is here and not in the transport bar; what the
mixer shows of a take is its mix (LIVE / TAKE, 7.1); a 26 px ruler (`--surface-1`, lines of `--text-muted`
at labels, `--line` between, 10 px labels `h:mm:ss` with the decimals the
zoom needs); the lanes; an 18 px map of the whole take (`--track`, the take
as a grey block, a live one `--critical`, the window in view as an amber
frame), which is also the horizontal scroll bar.

**Headers.** A fixed column of 204 px, `--surface-1`, one block per strip in
the mixer's order: tracks, buses, master (buses and master on a slightly
lighter ground). Name as `.sname` at 11 px; under it **M S R**, the mixer's own controls at 20 px height; at the right edge the
meters of the strip (3 px input, 4 px output), full height. A `▸` / `▾` folds
the automation lanes. The header's lower edge is a grip for the lane height
(28–260 px; default 66, buses and master 32); below 50 px the header is one
row. Its buttons are 24 px wide (a width, not only a flex basis, so the row of
buttons is as wide as they are) and end clear of the meters: 26 px are kept
for a track's two, 18 px for a bus's one. Groups, buses and the master have
**FX** after M and S: it opens the insert editor under the lanes (the same
`#fxEditor`, which stays open across the two views), its text in `--accent`
when the strip has an effect, `--surface-3` with an `--accent` edge while
the editor shows the strip (`aria-expanded`).

**Clips.** `--surface-2` with a 13 px title bar (`--surface-3`: "Take 3 ·
20:14", 10 px) and 1 px edges in `--text-muted`. Waveform in `--level`: sound
is grey like the meters. A muted strip, or one silenced by somebody's solo,
is drawn paler, not hidden. Stereo: left above right. The clip being recorded
has a `--critical` title bar and edges. Where the waveform is not known yet a
sparse dot pattern and a line of text ("Building the waveform… 37 %", "No
waveform: …") stand in its place.

Where something was deleted there is no clip: the lane's ground shows, and the
pieces beside it are clips of their own, with title and edges.

**Selection.** A box per track over the clip: amber at 26 %, a 1 px amber edge.
The headers of the selected tracks are `--surface-3` with a 2 px amber bar at
the left. The header of a track is a button for all of that track.

**Automation lanes.** 42 px under the strip, ground darker than
`--surface-0`. The envelope is amber (1.5 px) over a 13 % amber fill: it was
set by somebody. Where it moves faster than the pixels can show, the range it
sweeps is a paler amber band between bright edges. Height = the control's
own travel: the fader taper for levels and sends, −1..1 for pan, off / on for
mute and solo; a faint line marks 0 dB or the centre. Left of it the name of
the parameter (10 px upper-case, with the mapping tag of 4.6 when a MIDI
controller is bound to it) and its present value. An unfolded strip shows its
level and everything that was moved in this take; the rest can be shown or
hidden in the menu of a right click on the header.

**Playhead.** A 1 px line in `--text-primary` with a small triangle, across
all lanes; `--critical` while recording. An element moved by a transform: it
costs no redrawing. The position that a press on the ruler is about to choose
is an amber line.

**Gestures.** Wheel: up and down. Shift + wheel or sideways: along the
timeline. Ctrl / ⌘ + wheel, pinch, or the wheel on the ruler: zoom, at the
pointer. Alt + wheel: lane height. Drag the lanes: select a range; beyond the
edge the picture comes along. Click: the clip. Shift + click: up to there. Ctrl /
⌘ + click: one track more or less. A click on a clip also switches to TAKE. Middle button or one finger: move the
picture. Tap: the clip. Two fingers: zoom. Press on the ruler: move the transport. Keys: `+` `−` `0`
(everything) `F` (follow) `A` (automation) arrows, Home, End; Delete, Ctrl / ⌘
+ `Z`, Shift + that, Ctrl / ⌘ + `A`, Esc. Scrolling away
while the transport runs switches FOLLOW off.

**Cost.** One canvas, painted pixel by pixel from tiles of min/max values and
only for lanes in sight; redrawn when something changed, not all the time.

## 9. The insert slots and their editor

Tracks, buses, groups and the master show their occupied insert positions
(`state.*.inserts`), and the effects there are those the daemon lists in
`hello.fx`. The page draws them from the descriptors, so an effect it does
not know still gets its controls.

**Slots.** In the strip, under "INSERTS", in the shape of the reference's
`.slot`: a `.pwr` dot (amber: the effect works; empty: bypassed, its name at
0.45) and the effect's name, 22 px high. Holes have no rows; one dashed
`+` opens the next insert position. Drag an occupied row or use Alt+Up/Down to reorder. Long chains scroll above that button.
Folded (short windows), effects are shown as 10 px marks: amber where an
effect works, outlined in `--accent-dim` where it is bypassed. The slot
shown in the editor has the reference's selected look (`--accent` border,
`--surface-2`), and its strip the amber underline of `.shead.sel`.

**The editor** is the reference's `#detail`: under the mixer, `--surface-1`,
radius 8, margin `0 12px 10px`, `clamp(240px, 38vh, 400px)` high; its upper
edge is a grip for the height (kept in the browser; double-click: back to
the default). The mixer above it scrolls when the strips need more room. The
header (`.dhead`) starts with **Bypass**: a pressed toggle means the insert is
bypassed, not enabled. Numbered effect-name buttons switch the editor without changing the chain;
the active button is amber. Page arrows appear only when the names do not fit. Add and Replace
open labeled effect choices. Esc
closes the editor; Tab goes round its visible controls. Below 760 px of width
or 560 px of height it covers the mixer under the transport bar, with a way
back. Neither layout scrolls. Master views show the controls beside their graphs, or below them on a phone. No settings
pager. See the [render comparison](notes/master-views/README.md).

**An empty slot** shows the effects as cards of 200 px (a small amber glyph,
the name, a line about it); arrow keys move between them, a click or Enter
puts the effect in. Replace… shows the same list for a full slot.

**Views**, as the reference draws them (its `.card`, `.kn` panel knob of
40 px: name (click = default), arc, value (click = type one), `.tg`
switches, `.seg` choices, `.chart` graphs with title and read-out):

- *filter*: the response, 10 Hz to 20 kHz, with an L and an H point to drag
  (left / right = frequency, up / down or the wheel = resonance, double-click
  = that cut on / off); a card per cut.
- *glue* and *compressor*: transfer curve with measured input/output point and
  a timing preview; glue has a GR needle, compressor a 10 s filled level/GR history.
  Side-chain controls sit with the settings on buses and master.
- *limiter*: 10 s of pre/post-insert levels and reduction, a ceiling line, and a
  separate release preview (Auto: 30 ms fast and 1 s slow time constants).
- *multiband*: three bands over frequency (split points drag sideways; bands
  drag vertically for gain). Desktop has three band rows; portrait phones have
  three band tabs. The selected band exposes the **shared** Kick/Self source.
- anything else: its settings as knobs, switches and choices in pages.

Transfer and timing previews use the settings. Live plots use only measured
selected-insert telemetry ([protocol section 5.9](PROTOCOL.md#59-inserts)); wet
GR is not the difference between the input and output levels. Old daemons
without the feature flag show the previews but no live GR or working point.

The learn bar and the toasts move up above the editor. In TAKE the inserts
stay editable: they belong to the mixer, live and in every take alike.
