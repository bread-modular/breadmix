# BreadMix protocol

How the web page (phase e) and the daemon's server (phase d) talk. Both are
built from this document alone. Protocol number: **1**.

- HTTP on `127.0.0.1` (another address with `--bind`), default port **8686** (`BM_DEFAULT_PORT`).
- One WebSocket, `/ws`: **text frames** carry JSON control messages, **binary
  frames** carry meters.
- The server is a thin layer over `bm_app.h`; the function each message maps
  to is named with it.

Conventions used throughout:

- Levels are **dB** as JSON numbers. `-60` is the bottom of every fader and
  means *off* (gain exactly 0; show "−∞"). The top is `+12`. Limits and the
  fader taper come in `hello`.
- `pan` is −1 (left) .. +1 (right).
- Positions and lengths are **frames** (integers; divide by `sample_rate`
  for seconds).
- Strips are addressed by `t` (`"track"`, `"bus"`, `"master"`) and `id` (an
  integer that is never reused within a session; the master needs no `id`).
  The insert commands (5.9) name the kind `strip` instead of `t`.
- Unknown members of a message are ignored by both sides (room to grow).
  A change that old clients cannot ignore raises the protocol number.

## 1. HTTP

Only `GET` (anything else: `405`). Request line plus headers at most 8 KiB
(`431` beyond). No request bodies. The server may answer `Connection: close`
on everything except the WebSocket upgrade.

| Path | Answer |
|---|---|
| `/` | `web/index.html`, `text/html; charset=utf-8`, `Cache-Control: no-cache` |
| `/<file>` | a file under the web root. Path characters `A-Z a-z 0-9 . _ - /` only, no `..`, no leading dot in any segment; otherwise `404`. Content type by extension: `.html .css .js .json .svg .png .ico .woff2 .txt`; anything else `application/octet-stream`. `Cache-Control: no-cache`. |
| `/ws` | WebSocket upgrade (section 2) |
| `/api/version` | `{"name":"breadmix","version":"0.1.0-phase1","proto":1}`. `version` is `BM_VERSION_STRING` verbatim and for display only; compatibility is decided by `proto`. |
| `/api/state` | the `state` message of section 4.2, as `application/json` |
| `/api/status` | the `status` message of section 4.7 |
| `/api/takes/<n>/automation.mid` | the take's MIDI export, `audio/midi`, with `Content-Disposition: attachment`; `404` if there is none |
| `/api/exports` | the exports of the open session and the formats there are (section 10) |
| `/api/exports/<id>/<file>` | a file of a finished export, `audio/wav` or `audio/mpeg`, with `Content-Disposition: attachment` (section 10) |

**Security.** The daemon controls sound cards and writes files, so a web page
from elsewhere must not be able to drive it through the user's browser:

- The listening socket is bound to `127.0.0.1` unless `--bind` says otherwise.
- Every request must have a `Host` header equal to `127.0.0.1:<port>` or
  `localhost:<port>` (the port may be omitted when it is 80); otherwise
  `403`. This defeats DNS rebinding.
- A WebSocket upgrade with an `Origin` header must have the origin
  `http://127.0.0.1:<port>` or `http://localhost:<port>`; otherwise `403`.
  A request without `Origin` (a command-line client) is accepted.
- With `--bind` and another address (`make run` uses `0.0.0.0`) the daemon is
  open to the network, **without authentication**. `Host` may then also be any
  IPv4 address, the machine's host name, or its first label with `.local`,
  each with the port. An `Origin` must then name the same host and port as
  `Host`.
- No CORS headers are sent.

## 2. WebSocket

RFC 6455, version 13. No subprotocol, no extensions (no compression): the
server ignores `Sec-WebSocket-Extensions`.

- Client frames are masked, server frames are not. The server closes with
  status 1002 on an unmasked client frame.
- A client message may be fragmented; its total size is at most 64 KiB
  (close 1009 beyond). Server messages are never fragmented.
- The server answers `ping` frames with `pong`, sends a `ping` every 10 s
  and closes a connection that has been silent for 30 s.
- At most 8 connections; a ninth upgrade gets `503`.
- Text frames are UTF-8 JSON, one object per frame. Binary frames are meter
  frames (section 6). The client sends no binary frames.

## 3. Message basics

Every JSON message is an object with a string member `op`.

**Client → server.** May carry `seq` (any integer chosen by the client).

- With `seq`, the server answers exactly once: `ack` on success, `error`
  otherwise.
- Without `seq`, success is silent; a failure is still reported with an
  `error` whose `seq` is `null`.

```json
{"op":"ack","seq":41}
{"op":"ack","seq":42,"id":17}
{"op":"error","seq":43,"code":"not_found","msg":"no track with id 99"}
```

`ack` carries extra members where a command says so (`id` of a new strip).

Error codes. Two are the server's own: `bad_request` (not JSON, `op`
missing, a member missing or of the wrong type) and `unknown_op`. The rest
are a `bm_err` turned into text by `bm_err_code` (`bm_types.h`), which is
the one place that mapping lives: `invalid`, `not_found`, `state` (not
allowed now, for example changing strips while recording), `busy` (device in
use by another program), `unsupported`, `no_space`, `access`, `exists`,
`io`, `full`, `format` (a session or take file that is malformed or of a
newer format version), `not_implemented`, and `internal` for every other
`bm_err`. A client treats a code it does not know like `internal`. `msg` is
English text for a log or a toast.

**Server → client** messages are pushed whenever something changes; several
clients stay in step because each receives every change made by the others.

**On connect** the server sends, in this order: `hello`, `state`,
`transport`, `take_mix`, `midi`, `devices`, `status`. After that meter frames start.

## 4. Server → client

### 4.1 `hello`

```json
{"op":"hello","proto":1,"version":"0.1.0-phase1","client":3,
 "limits":{"tracks":64,"buses":8,"inserts":32,"outputs":4,
           "gain_min_db":-60,"gain_max_db":12,"fader_taper":2,
           "meter_hz":30,"meter_floor_db":-120},
 "fx":[{"type":"filter","label":"Filter","params":[
          {"id":"lc_on","label":"Low cut","unit":"","kind":"bool","options":"",
           "min":0,"max":1,"def":1,"step":1},
          {"id":"lc_freq","label":"Low cut frequency","unit":"Hz","kind":"log","options":"",
           "min":10,"max":20000,"def":30,"step":0},
          {"id":"lc_q","label":"Low cut resonance","unit":"Q","kind":"log","options":"",
           "min":0.5,"max":6,"def":0.7071,"step":0},
          {"id":"lc_slope","label":"Low cut slope","unit":"","kind":"enum",
           "options":"12 dB/oct,24 dB/oct,48 dB/oct","min":0,"max":2,"def":0,"step":1}]}],
 "sessions_root":"/home/user/BreadMix"}
```

`client` identifies this connection. `fader_taper`: a fader at position `x`
(0 bottom .. 1 top) stands for
`dB = gain_min_db + (gain_max_db − gain_min_db) · x^(1/fader_taper)`; MIDI
controllers go through the same curve (`bm_fader_pos_to_db`).

`fx` lists the effects an insert slot can hold (`bm_fx_count`, `bm_fx_at`;
the example is cut short: there are more effects, such as `compressor`
(label Compressor, fully wet by default; not the Glue compressor), and the
filter has four more parameters for its high cut), in the daemon's order. `type` is the name that
`state`, the insert commands (5.9) and `session.json` use; `label` is for
people. `params` are the effect's parameters **in their order**: a parameter
is named by its index in this array. For each:

| Member | Meaning |
|---|---|
| `id` | stable short name |
| `label`, `unit` | for people; `unit` may be `""` |
| `kind` | `"lin"` continuous; `"log"` continuous, drawn and moved on a logarithmic scale (`min` > 0); `"bool"` 0 or 1; `"enum"` 0 .. `max`, one of `options`. A page treats a kind it does not know like `"lin"`. |
| `options` | for `"enum"`: the names of the values, comma-separated, in order; `""` otherwise |
| `min`, `max`, `def` | range and default |
| `step` | a useful increment for a control; 0 = continuous |

An effect has `"sidechain": true` when its detector can be keyed by a track
(an external side-chain, 5.9): `compressor`, `glue` and `multiband`. Others have
`false`; a page treats a missing one as `false`.

The list is the same for the whole life of the daemon.

### 4.2 `state`

The whole mixer. Sent on connect and after every change of structure or of
many values at once: strip added, removed, renamed, moved or re-routed, bus
or group added or removed, a track moved into or out of a group, session
opened or closed, engine started, stopped or reconfigured. The UI rebuilds
from it. (`bm_app_get_model`, on `BM_APP_EVT_STATE`.)

```json
{"op":"state","rev":17,
 "session":{"open":true,"name":"Friday rehearsal","dir":"/home/user/BreadMix/Friday rehearsal",
            "root":"/home/user/BreadMix"},
 "engine":{"running":true,"backend":"alsa",
           "sample_rate":48000,"bit_depth":24,"block_frames":256,
           "master":{"device":"alsa:Scarlett18i20:0","in_channels":0},
           "extra":[{"device":"alsa:UMC1820:0","in_channels":0}],
           "out":[0,1],
           "inputs":[{"device":"alsa:Scarlett18i20:0","name":"Scarlett 18i20 USB","channels":18,"latency":256},
                     {"device":"alsa:UMC1820:0","name":"UMC1820","channels":18,"latency":612}],
           "outputs":20,
           "outs":[{"device":"alsa:Scarlett18i20:0","name":"Scarlett 18i20 USB","channels":20}]},
 "tracks":[
   {"id":3,"name":"Kick","channels":1,
    "input":{"device":"alsa:Scarlett18i20:0","channel":0},
    "gain":-3.5,"pan":0,"mute":false,"solo":false,
    "arm":true,"to_master":true,"source":"live","group_id":9,
    "sends":[{"bus":1,"level":-60,"pre":false},{"bus":2,"level":-12,"pre":false}],
    "inserts":[{"type":"filter","bypass":false,"params":[1,60,0.7071,1,0,16000,0.7071,0]},
               null,null,null]}
 ],
 "buses":[{"id":1,"name":"Bus 1","role":"return","channels":2,
           "outputs":[{"device":"","left":0,"right":0}],
           "gain":0,"pan":0,"mute":false,"solo":false,
           "inserts":[null,null,null,null]},
          {"id":2,"name":"Cue","role":"return","channels":1,
           "outputs":[{"device":"alsa:Scarlett18i20:0","left":2,"right":2}],
           "gain":0,"pan":0,"mute":false,"solo":false,
           "inserts":[null,null,null,null]},
          {"id":7,"name":"Band","role":"mix","channels":2,
           "outputs":[{"device":"","left":0,"right":0},
                      {"device":"alsa:Scarlett18i20:0","left":4,"right":5}],
           "gain":0,"pan":0,"mute":false,"solo":false,
           "inserts":[null,null,null,null]},
          {"id":9,"name":"Drums","role":"group","channels":2,
           "outputs":[{"device":"","left":0,"right":0}],
           "gain":-2,"pan":0,"mute":false,"solo":false,
           "inserts":[{"type":"glue","bypass":false,"params":[-10,0,5,6,0,40,100,20,0],
                       "sidechain":{"on":true,"track":3}},null,null,null]}],
 "master":{"gain":0,"mute":false,
           "outputs":[{"device":"alsa:Scarlett18i20:0","left":6,"right":7}],
           "inserts":[null,null,null,{"type":"limiter","bypass":true,"params":[0,-1,100,1,1.5]}]}}
```

- `rev`: the model's revision. It changes with every `state`; meter frames
  carry it (section 6).
- `session.root`: the sessions folder (`hello.sessions_root` is the one at
  connect time); `session.root` changes it.
- `tracks` and `buses` are in display order, left to right.
- `engine.master`, `extra`, `out`, `sample_rate`, `bit_depth`,
  `block_frames` are the settings (`bm_settings`); `device` `""` means the
  backend's default device, `in_channels` `0` means all. `out` are the two
  output channels of the master device that carry master left and right.
- `engine.inputs` lists what is actually open while the engine runs (empty
  when it is stopped): the choices for a track's input. `latency` is in
  frames. `outputs` is the number of output channels of the master device.
- `engine.outs` lists the cards a direct out can play on while the
  engine runs (empty when it is stopped), each with its number of output
  `channels`: the one card the engine plays on, the clock master. (A
  further card gives inputs only.)
- `channels` of a bus or group: `2` (stereo, the default) or `1` (mono).
- `outputs` of a bus or group: where it plays, up to `limits.outputs`
  entries, in the order they were given. `device` `""` = into the master
  (`left` and `right` are then 0), at most once; otherwise a **direct
  out**: outputs `left` and `right` (from 0) of that card, any two; a mono
  bus plays on `left` alone. A bus without the master among them is not in
  the master; `[]` = it plays nowhere. A direct out on a card that is not
  in `engine.outs`, or on a channel beyond its `channels`, is kept and
  silent (5.2.2).
- `master.outputs`: the master's **further outputs**, direct outs like a
  bus's (never `device` `""`), at most `limits.outputs − 1`. Its first
  output is not in this list: it is `engine.out` on `engine.master.device`.
- `input.device` `""` = the track has no input. A stereo track takes
  `channel` and `channel + 1`.
- `source`: `"live"` or `"take"`; it follows the selected take (5.4).
- `role` of a bus: `"return"` (a send bus: sends feed it), `"mix"` (a mix
  bus: the main outputs of the tracks routed to it feed it; 5.2.3) or
  `"group"` (its members' main outputs feed it; 5.2.1). `group_id` of a
  track: the id of the group or mix bus its main output goes to, `0` for
  none (the master). Ids start at 1, so `0` is never a strip.
- Every track has one `sends` entry per bus whose `role` is `"return"`, in
  bus order; none for a group or a mix bus.
- Every track, bus (a group too) and the master has `inserts`: always
  `limits.inserts` entries, slot 0 first (the order the audio goes through
  them). `null` is an empty slot. Otherwise `type` is one of `hello.fx`,
  `bypass` says whether it is switched out (the audio passes it unchanged),
  and `params` holds one number per parameter of that effect, in the order
  of its `params` in `hello.fx`. The insert commands (5.9) change them.
  An effect with a side-chain input (`hello.fx` `sidechain`) may have
  `sidechain`: `on` (its detector listens to the track
  `track` instead of to its own input) and `track` (a track's id; `0` =
  none chosen). Absent = `{"on":false,"track":0}`. `track` may name a
  track that is no longer in `tracks` (it was removed: the key is silence).

### 4.3 `param`

One parameter changed (`BM_APP_EVT_PARAM`).

```json
{"op":"param","t":"track","id":3,"p":"gain","v":-6.5,"src":"midi"}
{"op":"param","t":"track","id":3,"p":"send","bus":2,"v":-12,"src":"ui"}
{"op":"param","t":"bus","id":1,"p":"mute","v":1,"src":"auto"}
{"op":"param","t":"master","p":"gain","v":-1,"src":"ui"}
```

A group is addressed as a bus (`"t":"bus"` with the group's id).

| `p` | Strips | `v` |
|---|---|---|
| `gain` | track, bus, master | dB |
| `trim` | track | Input gain before inserts, −24 to +24 dB (0 by default). Session setting, not a take automation lane; the recording stays raw. |
| `pan` | track, bus | −1..1 |
| `mute` | track, bus, master | 0 / 1 |
| `solo` | track, bus | 0 / 1 |
| `send` | track, with `bus` (not a group) | dB |
| `send_pre` | track, with `bus` (not a group) | 0 post-fader / 1 pre-fader |
| `to_master` | track | 0 / 1: its main output on, to the master or its group |
| `source` | track | 0 live / 1 take; only from the daemon, a client's is `invalid` |
| `arm` | track | 0 / 1 |

`v` is always a number in `param` messages (booleans appear only in
`state`). `src`: `"ui"`, `"midi"` or `"internal"`.

**These are the values of the live mixer**, and replayed automation never
changes them: the mix of the take has messages of its own (4.11). While a
take plays with `automation` on (4.4), its faders, pans, sends, mutes and
solos are heard, and the values of `state` and `param` stay the user's. A parameter that a page or a MIDI
controller moves meanwhile is stored and sent to the other clients as
always, but if the take has automation for it the change is not heard until
the play ends; then the mixer goes to the values the controls have. A
parameter the take has no automation for is heard at once, and so is one
whose lane is muted (4.4). A seek or
`take.select` with the transport stopped changes no parameter.

With `automation` off (4.4), no take selected and the transport stopped
(LIVE), MIDI controllers change no parameter: no `param` with `src`
`"midi"` comes. Learn (5.5) works as always.

The server does **not** send a `param` back to the connection that caused it
(a fader being dragged must not be fought by its own echo), with one
exception: if the stored value differs from the one requested (it was
clamped), the originator gets it too.

### 4.4 `transport`

Sent when the transport changes (`BM_APP_EVT_TRANSPORT`,
`bm_app_get_transport`). The running position is not sent this way: it is in
every meter frame.

```json
{"op":"transport","state":"playing","frame":480000,
 "take":4,"take_instance":7,"length":13824000,"recording_take":0,
 "sample_rate":48000,"automation":true,
 "muted_lanes":[{"t":"track","id":3,"p":"gain"}],
 "take_start":41472000,"timeline_end":55296000,
 "loop":true,"loop_start":96000,"loop_end":480000}
```

- `state`: `"stopped"`, `"recording"`, `"playing"`. It is what the transport
  is going to do: a `transport.play` is answered with `"playing"` at once,
  the audio follows some milliseconds later (5.4).
- `frame`: take frame; while stopped, where play would start. While
  playing: where this play started (the running position is
  `transport_frame` of the meter frames, section 6).
- `take`: the selected take's number, `0` = none (LIVE); `length` its frames.
- `take_instance`: the selected mix lifetime (nonzero uint32; `0` in Live or
  while recording). Leaving and returning to the same take gives a new
  instance. Seeking within it does not. This is not persisted.
- `recording_take`: the number of the take being recorded, else `0`.
- `automation`: whether a take is heard with its automation (4.3). Off, it
  also keeps MIDI controllers from moving the mixer in LIVE (4.3).
- `muted_lanes`: the automation lanes that are muted (`lane.mute`, 5.4),
  addressed as in 4.3: while a take plays with `automation` on, neither the
  recorded values of such a parameter nor its edit (4.11) are heard, but its
  live value, as if the take had no automation for it. The same for every
  take; empty after a session is opened or closed. Lanes of strips that no
  longer exist are not listed. (Added later; a client that does not know it
  takes every lane as heard.)
- `take_start`: where frame 0 of `take` (while recording: of
  `recording_take`) lies on the session timeline; `take_start` + the take
  frame is the position on the timeline. `timeline_end`: where the last
  take ends. The timeline is the one of 9.1: takes end to end in ascending
  number, in frames of the session's sample rate. (Added in phase g; a
  client that does not know them loses nothing.)
- `loop`, `loop_start`, `loop_end`: the loop (`transport.set`, 5.4): whether
  it is on, and its frames in the selected take (`loop_end` not included).
  `0`, `0` while there has been none in this session. A `loop_end` beyond the
  take stands for its end. (Added with loop playback.)

### 4.5 `midi`

Mappings or the learn state changed (`BM_APP_EVT_MIDI`).

```json
{"op":"midi",
 "learn":{"t":"track","id":3,"p":"send","bus":2},
 "mappings":[
   {"port":"alsa:nanoKONTROL2:0","channel":0,"cc":0,"t":"track","id":3,"p":"gain"},
   {"port":"alsa:nanoKONTROL2:0","channel":0,"cc":16,"t":"track","id":3,"p":"send","bus":2},
   {"port":"","channel":0,"cc":7,"t":"master","p":"gain"}]}
```

`learn` is `null` when learn is not armed. `channel` is 0..15, `cc` 0..127,
`port` `""` = any port. A parameter has at most one mapping and a controller
maps to at most one parameter.

### 4.6 `devices`

Sent on connect, in answer to `devices.get` (to the asking client), and to
everyone on `BM_APP_EVT_DEVICES`. In v1 that event comes when a MIDI port
appears or disappears; the audio backends have no hot-plug notification, so
a sound card plugged in later is found when a client sends `devices.get`
(the page does so when its device menu is opened). The server enumerates
afresh each time; it keeps no device cache.

```json
{"op":"devices",
 "audio":[{"id":"alsa:PCH:0","name":"HDA Intel PCH: ALC287 Analog",
           "in":2,"out":2,"rates":[44100,48000,96000,192000],
           "default":true,"busy":false}],
 "midi":[{"id":"alsa:nanoKONTROL2:0","name":"nanoKONTROL2"}]}
```

`busy`: opening the device will fail now: another program holds it, or, when
its `name` ends in `(no permission)`, this user may not open it.

A MIDI port's `name` carries a remark when it is silent: `(in use)`, `(no
permission)`, `(not working)`. The daemon keeps trying; `devices` comes again
when that changes.

### 4.7 `status`

Once a second, and at once when a counter that should stay at zero moves
(`bm_app_get_status`).

```json
{"op":"status",
 "engine":{"running":true,"backend":"alsa","realtime":true,
           "sample_rate":48000,"block_frames":256,
           "frames":1382400000,"xruns":0,
           "load":0.07,"load_peak":0.21},
 "devices":[{"id":"alsa:Scarlett18i20:0","present":true,"drift_ppm":0,"resyncs":0,"buffer":0},
            {"id":"alsa:UMC1820:0","present":true,"drift_ppm":-14.2,"resyncs":0,"buffer":310}],
 "rec":{"active":true,"frames":13824000,"bytes":1990656000,
        "dropped_blocks":0,"dropped_frames":0,
        "ring_fill":0.02,"ring_fill_peak":0.11,"error":null,
        "armed_channels":16},
 "disk":{"known":true,"free_bytes":214748364800,"seconds_left":93206.7},
 "play":{"underruns":0,"underrun_frames":0,"read_errors":0,"ring_fill":0.5},
 "queues":{"commands_dropped":0,"events_dropped":0,"automation_dropped":0}}
```

- `engine.realtime`: the audio thread has realtime priority. `false` is
  worth a warning in the UI.
- `engine.load`: time spent per block divided by the block's duration,
  smoothed; `load_peak` is the highest since the previous `status`.
- `engine.xruns`: blocks before which the master device lost samples.
- `devices`: the open devices, master first. `drift_ppm`: that card's clock
  against the master's. `resyncs`: times its drift buffer had to be
  re-centred (a glitch on that card's tracks). `buffer`: frames buffered.
- `rec.dropped_blocks` / `dropped_frames`: blocks the disk did not take in
  time; they are silence in the files. `ring_fill` 0..1.
  `error`: `null`, or an error code (`"no_space"`, `"io"`) that stopped the
  recording.
- `disk.seconds_left`: how long a take can still run before the recorder ends
  it: free space less the recorder's reserve (64 MiB plus ten seconds of the
  take), divided by what the armed tracks consume at the session's format.
  `null` when unknown (no session open, nothing armed). The UI warns below ten
  minutes.
- `play.underruns`: blocks of a playing take that the disk did not deliver
  in time; they were silence (`underrun_frames`: the same in frames), and
  the take went on in sync when the data came. `read_errors`: reads of a
  track file that failed; what could not be read is silence. All three stay
  0 on a healthy system; a `notice` says so when a play ends in which they
  did not.
  `ring_fill` 0..1: how much of the read-ahead is filled.
- `queues`: counters that stay 0 on a healthy system.

Everything counts from the last engine start.

### 4.8 `sessions`, `takes`

Answers to `session.list` and `takes.get`; `takes` is also sent to everyone
on `BM_APP_EVT_TAKES`: after a take was recorded, deleted or edited and when a session was
opened (which repairs unfinished takes), created or closed. With no session
open the list is empty. A take's `length` is 0 when its track files cannot
be read.

```json
{"op":"sessions","root":"/home/user/BreadMix",
 "sessions":[{"name":"Friday rehearsal","dir":"/home/user/BreadMix/Friday rehearsal","mtime_ms":1796262301000}]}

{"op":"takes",
 "takes":[{"take":1,"pos":0,"start_ms":1796259301000,"length":13824000,"sample_rate":48000,
           "tracks":16,"recording":false,"recovered":false}]}
```

`pos`: where the take starts on the session timeline (as `pos` in 9.1;
added in phase g).

`sessions` is newest first, `takes` in ascending number. A renamed take also
has a `name` string; other entries use their take number as the display name.

`dirs` answers `dir.list`, to the asking client only: the folders in `path`,
for the page's folder picker.

```json
{"op":"dirs","path":"/home/user","parent":"/home","home":"/home/user","root":"/home/user/BreadMix",
 "dirs":[{"name":"BreadMix","session":false},{"name":"Gig","session":true}],"more":false}
```

`path` is absolute, without `.`, `..` and doubled slashes (taken out by the
text, as a page walks); `parent` is `null` at `/`. `dirs` are by name, upper
and lower case alike; folders whose name begins with a dot, is not UTF-8 or
holds control characters are left out, and files are never listed.
`session`: the folder holds a `session.json`. At most 2000 folders; `more` is
`true` when there were more. `home` and `root` are the daemon's home and
sessions folder, for shortcuts. `recovered`: the
take was cut short by a crash and repaired (its end is missing).
`recording`: unfinished and not yet repaired, or being recorded now.

### 4.9 `notice`

Something the user should read (`BM_APP_EVT_NOTICE`).

```json
{"op":"notice","level":"warning","msg":"Take 4: the disk fell behind; 512 frames were replaced by silence"}
{"op":"notice","level":"error","msg":"Sound card alsa:UMC1820:0 (an input card) stopped responding: its inputs are silent; the take goes on"}
{"op":"notice","level":"info","msg":"Sound card alsa:UMC1820:0 is back"}
```

A sound card that goes away while the engine runs does not stop the engine
or a take (`status.devices[].present` is `false` meanwhile); these two
notices say when it went and when it is back.

`level`: `"info"`, `"warning"`, `"error"`.

### 4.10 `pong`

```json
{"op":"pong","t":1234.5}
```

Answer to the JSON `ping` (section 5.8), echoing its `t`.

### 4.11 `take_mix`, `take_param`

The mix of the selected take, beside the live one of `state` and `param`:
what it is heard with when it plays with `automation` on. For the five
parameters the automation log holds (`gain`, `pan`, `mute`, `solo`, `send`)
it has the recorded value at the transport's position, or, if the parameter
was changed afterwards (an **edit**, 5.4), the edited value, which stands for
the whole take.

```json
{"op":"take_mix","take":4,
 "values":[{"t":"track","id":3,"p":"gain","v":-6.5,"edited":false},
           {"t":"track","id":3,"p":"mute","v":1,"edited":true},
           {"t":"track","id":3,"p":"send","bus":2,"v":-12,"edited":false}]}

{"op":"take_param","t":"track","id":3,"p":"gain","v":-7.25,"edited":false}
```

- `take_mix` replaces everything a client knows of it. It is sent when
  another take is selected, when the position moves other than by playing,
  at the end of a play and when all edits are taken back
  (`BM_APP_EVT_TAKE_MIX`). `take` 0: none is selected.
- `take_param`: one value changed (`BM_APP_EVT_TAKE_PARAM`): by the
  automation of the take that plays, or by an edit. An edit is not sent back
  to the connection that made it unless it was clamped (as in 4.3); one that
  is taken back is sent to everyone.
- A parameter that is not in `values`, or whose `take_param` has `v` null,
  has no value in the take (a strip that is newer than the take, a take
  without a log): the live mixer's is heard.
- With `automation` off nothing of this is heard, and no `take_param` comes
  from the automation.

## 5. Client → server

Each command lists its members, the `bm_app` call and the messages that
follow on success (besides `ack`, when `seq` was given).

### 5.1 Parameters

```json
{"op":"param","t":"track","id":3,"p":"gain","v":-6.5}
```

Members as in 4.3; `v` may also be `true` / `false` for the switches.
→ `bm_app_set_param(..., BM_ORIGIN_UI, client)`. Broadcast: `param` to the
other clients. A page should send at most one `param` per control every
30 ms while it is dragged, and always the final value.

Errors: `not_found` (strip or bus), `invalid` (the strip has no such
parameter; a send to a group).

### 5.2 Strips

| Message | Members | Calls | Follows |
|---|---|---|---|
| `track.add` | `name`? (string), `channels` (1 or 2, default 1), `input`? (`{"device","channel"}`) | `bm_app_track_add` | `ack` with `id`; `state` |
| `track.remove` | `id` | `bm_app_track_remove` | `state`, `midi` if mappings went |
| `track.set` | `id`, any of `name`, `channels`, `input` | `bm_app_track_configure` | `state` |
| `track.move` | `id`, `index` (new position from 0) | `bm_app_track_move` | `state` |
| `bus.add` | `name`? | `bm_app_bus_add` | `ack` with `id`; `state` |
| `bus.remove` | `id` | `bm_app_bus_remove` | `state`, `midi` if mappings went |
| `bus.set` | `id`, any of `name`, `channels` (1 or 2), `outputs` (array of `{"device","left","right"}`; `null` or `"device":""` = the master), `role` (`"return"` or `"mix"`) | `bm_app_bus_change` | `state`, `midi` if mappings went |
| `master.set` | `outputs` (array of `{"device","left","right"}`: its further outputs) | `bm_app_master_set_outputs` | `state` |
| `group_create` | `name`?, `tracks`? (array of track ids) | `bm_app_group_create` | `ack` with `id`; `state` |
| `group_assign` | `group_id` (the id of a group or a mix bus, or `0` / `null` = none: the master), `tracks` (array of track ids) | `bm_app_group_assign` | `state` if a track moved |
| `group_set` | `id`, any of `name`, `channels`, `outputs` (as `bus.set`) | `bm_app_bus_change` | `state` |
| `group_remove` | `id` | `bm_app_group_remove` | `state`, `midi` if mappings went |

All fail with `state` while recording, `full` at the limits, `not_found` for
an unknown id. Names are cut to 47 bytes of UTF-8. `bus.remove` and `bus.set`
work on a group as well (not `role`: 5.2.3). The group ops are also accepted spelt with a dot
like the others (`group.create`, `group.assign`, `group.set`,
`group.remove`), with the same members.

#### 5.2.1 Groups

What a page needs to know to show and edit groups; the page decides how
they look (ARCHITECTURE.md 5.3 has the mixer's side).

- **What a group is.** An entry of `state.buses` with `"role":"group"`: id,
  name, `gain`, `pan` (balance), `mute`, `solo`, like any bus, moved with
  `param` and `"t":"bus"`, learned with `midi.learn`, recorded and shown in
  the take's mix and the arrangement's lanes as a bus. It takes no sends:
  tracks have no `sends` entry for it, and a `param` `send` or `send_pre`
  to it is `invalid`. Its meter is a bus record of the meter frame, in the
  order of `state.buses` (section 6). Groups and buses together are at most
  `hello.limits.buses` (8); `group_create` and `bus.add` answer `full`
  beyond that.
- **Members.** `state.tracks[].group_id` is the id of the track's group, or
  `0` when it is in none (ids start at 1; `0` is never a bus).
  A track is in one group at most; its main output (after its fader and
  pan, switched by `to_master`) goes to that group *instead of* the master.
  Its sends stay as they are. Membership does not depend on the order of
  `state.tracks`: members may be anywhere, and `track.move` changes no
  membership. Groups are flat: a group is never a member.
- **Create.** `{"op":"group_create","name":"Drums","tracks":[3,4],"seq":7}`
  → `{"op":"ack","seq":7,"id":9}` and a `state`. `name` absent or empty:
  "Group *n*". `tracks` absent or `[]`: an empty group. Tracks that were in
  another group leave it.
- **Change membership.** `{"op":"group_assign","group_id":9,"tracks":[5]}`
  moves track 5 into group 9 (out of any other); `"group_id":0` (or `null`)
  takes the tracks out of their groups, to the master. Tracks that are already there
  are left alone; when none moved there is no `state`.
- **Ungroup.** `{"op":"group_remove","id":9}` (or `bus.remove`): the group
  strip goes with its values, inserts and MIDI mappings; its members go to
  the master. No track, take or recording is touched. Its id is never used
  again.
- **Rename.** `{"op":"group_set","id":9,"name":"Kit"}` (or `bus.set`).
- **What is heard.** A move into, out of or between groups crosses the
  track's output over in 20 ms, without a gap and without hearing it twice.
  Muting a group mutes its output only (its members' sends to buses go
  on). Soloing a group solos its members, each with the buses it sends to;
  a muted member stays muted. Soloing a member is heard through its group.
- **Errors.** `bad_request`: `tracks` not an array of whole numbers, or
  missing in `group_assign`, or `group_id` missing there. `not_found`: a group or track that is not
  there (then nothing changes). `invalid`: `group_assign`, `group_set` or
  `group_remove` with the id of a bus that is no group, an empty name,
  more than 64 entries in `tracks`. `state`: while recording. `full`.
- **Undo.** `session.undo` and `session.redo` take group changes back like
  any change of structure.

#### 5.2.2 Bus width and outputs

`bus.set` (and `group_set`: a group is a bus) changes any of a bus's name,
its width, its outputs and its role (5.2.3); at least one of them must be
there (`bad_request` otherwise). All of a message is done or none of it,
as one step of undo. `master.set` changes the master's further outputs.
ARCHITECTURE.md 5.4 has the mixer's side.

- **Width.** `{"op":"bus.set","id":2,"channels":1}` makes the bus mono,
  `2` stereo. A mono bus has one channel: what feeds it is taken before the
  pan (a mono track whole, the two sides of a stereo track at half each),
  its `pan` is a pan (constant power, like a mono track's) and no longer a
  balance, its insert effects run on one channel, and its meter has one
  level: `out_r` of its record in the meter frame is silence (section 6).
  The values of the bus stay; its effects are made again for the new width.
- **Outputs.** `outputs` replaces the whole list of the bus:
  `{"op":"bus.set","id":2,"outputs":[null,{"device":"alsa:Scarlett18i20:0","left":2,"right":3}]}`
  plays the bus into the master (`null`, or an object with `"device":""`)
  *and* on outputs 3 and 4 of that card. `left` and `right` are any two
  output channels, from 0; the same one twice puts both sides on it. A
  mono bus plays on `left` alone (`right` is kept for when it is stereo
  again). Up to `hello.limits.outputs` (4) entries, the master at most
  once; the order is kept and means nothing. `[]`: the bus plays nowhere.
- **Not in the master.** A bus whose list has no master entry is not in
  the master: the master's inserts, fader and mute do not reach it, and it
  is not in an export of the master. Its own fader, mute, solo and (stereo)
  balance count on every output; a mono bus's pan counts in the master
  only. Several buses, and the master, may share an output: they are added.
- **What is heard on a change.** An output that is in the old list and in
  the new one (the same card and channels) plays on untouched, wherever it
  stands in the list. One that goes fades out and one that comes fades in,
  in 20 ms; a bus moved from the master to a direct out therefore crosses
  over.
- **The master's outputs.** The master plays on `engine.out` of the clock
  master (`engine.set`; that restarts the engine) and on its further
  outputs: `{"op":"master.set","outputs":[{"device":"alsa:Scarlett18i20:0","left":6,"right":7}]}`.
  Each carries the master as it is after its inserts, mute and fader. At
  most `hello.limits.outputs − 1` (3), each with a `device`; `[]` = none.
  No restart; a change of structure with undo, refused while recording.
- **Which outputs.** Those of `state.engine.outs`. Any `device` and
  channels are accepted and kept, like a track's `input`: a card the
  engine does not play on is silent until it is there, and so is the side
  whose channel the card does not have. `left` and `right` are required
  with a `device`.
- **As before the lists.** `"output":{"device","channel"}` (or `null`) is
  still read by `bus.set` and `group_set`: one output, `channel` and
  `channel + 1`, in place of all the bus has. `"channel"` in an entry of
  `outputs` means the same pair. When both `outputs` and `output` are
  there, `outputs` counts. `state` has `outputs` only.
- **Errors.** `bad_request`: none of the members, `channels`, `left`,
  `right` or `channel` not a whole number, `outputs` not an array, an
  entry neither an object nor `null`, a `device` without its channels,
  `left` without `right`, `master.set` without `outputs`. `invalid`:
  `channels` other than 1 or 2, an empty name, a channel out of range, a
  device id that is too long, the master twice in a bus's list, an entry
  without a device in `master.set`, `group_set` on a bus that is no group.
  `full`: more entries than there are places. `not_found`, `state` (while
  recording).
- **Undo.** `session.undo` and `session.redo` take all of it back.

#### 5.2.3 Send buses and mix buses

A bus that is no group has one of two roles, `state.buses[].role`:

- **`"return"`, a send bus** (what `bus.add` makes): every track has a
  send to it (`sends`, `param` `send` and `send_pre`).
- **`"mix"`, a mix bus**: no track sends to it (no `sends` entry; a `param`
  `send` to it is `invalid`). Instead a track can be *routed* to it: its
  main output (after its fader and pan, switched by `to_master`) then goes
  to the bus in place of the master, and its sends to the send buses stay.
  Everything else of a bus holds: fader, balance, mute, solo, inserts,
  width, outputs, meter.

- **Switch.** `{"op":"bus.set","id":2,"role":"mix"}` and `"role":"return"`
  (`"send"` says the same). To a mix bus: every track's send to it goes,
  with the MIDI mappings of those sends (a `midi` follows). To a send bus:
  the tracks that were routed to it go back to the master, and every track
  has a send to it again, off and post-fader. Its values, inserts and
  outputs stay either way.
- **Route a track.** `{"op":"group_assign","group_id":2,"tracks":[5]}`
  sends track 5's main output to mix bus 2; `"group_id":0` (or `null`) back
  to the master, where a track is by default. `state.tracks[].group_id`
  says where it goes. A track's main output goes to *one* place: the
  master, a mix bus, or its group (5.2.1); routing it to a mix bus takes it
  out of its group, and the other way round. A page tells the two apart by
  the `role` of the bus that `group_id` names.
- **What is heard.** As with groups: a move crosses over in 20 ms, a
  soloed mix bus solos the tracks routed to it, muting it mutes its output
  only. Mix buses are flat: a bus is never routed to a bus.
- **Errors.** `invalid`: a `role` that is neither, `role` for a group
  (`bus.set` or `group_set`: a group stays a group), `group_assign` with
  the id of a send bus. `bad_request`: `role` not a string.
- **Removal.** `bus.remove` of a mix bus sends its tracks to the master.
- **Undo.** Like any change of structure: the sends and the routing come
  back with it.

### 5.3 Engine and devices

| Message | Members | Calls | Follows |
|---|---|---|---|
| `devices.get` | — | `bm_app_list_audio_devices`, `bm_app_list_midi_ports` | `devices` (to the asking client) |
| `engine.set` | any of `sample_rate`, `bit_depth` (16 / 24), `block_frames`, `master` (`{"device","in_channels"}`), `extra` (array of the same), `out` (`[left, right]`) | `bm_app_set_settings` (members not given keep their value) | `state`; restarts a running engine |
| `engine.start` | — | `bm_app_engine_start` | `state` |
| `engine.stop` | — | `bm_app_engine_stop` | `state` |

Errors: `state` (transport not stopped), `busy`, `access`, `not_found`,
`unsupported` (rate, block size or channel count the device cannot do); for
these `msg` says in words what is wrong and what the user can do. When a restart with new
settings fails, the old settings are restored and the engine runs on.

### 5.4 Transport

| Message | Members | Calls | Follows |
|---|---|---|---|
| `transport.record` | — | `bm_app_record` | `transport` (recording) |
| `transport.play` | `from`? (frame; default: where it stopped) | `bm_app_play` | `transport` (playing) |
| `transport.stop` | — | `bm_app_stop` | `transport` (stopped), after a recording also `takes` |
| `transport.seek` | `frame` (of the selected take), or `timeline` (a frame of the session timeline; selects the take that lies there) | `bm_app_seek`, `bm_app_seek_timeline` | `transport`, `take_mix` |
| `transport.set` | any of: `automation` (boolean); `loop` (boolean), `loop_start`, `loop_end` (frames of the selected take) | `bm_app_set_automation_replay`, `bm_app_set_loop` | `transport` |
| `lane.mute` | `t`, `id`, `p`, `bus`? (as `param`; `p` one of `gain`, `pan`, `mute`, `solo`, `send`), `v` (boolean, or 0 / 1) | `bm_app_lane_mute` | `transport` |
| `lanes.unmute` | — | `bm_app_lanes_unmute` | `transport` |
| `take.select` | `take` | `bm_app_take_select` | `transport`, `take_mix` |
| `take.param` | `t`, `id`, `p`, `bus`?, `v` (as `param`), `take_instance`? | `bm_app_take_set_param` | `take_param` (to the others) |
| `take.reset` | `t`, `id`, `p`, `bus`? of one edit; nothing = all of them | `bm_app_take_reset_param`, `bm_app_take_reset` | `take_param` / `take_mix` |
| `takes.get` | — | `bm_session_list_takes` | `takes` (to the asking client) |
| `take.export_midi` | `take` | `bm_app_take_export_mid` | — |
| `take.rename` | `take`, `name` | `bm_app_take_rename` | `takes` (to all clients) |
| `take.delete` | `take` | `bm_app_take_delete` | `takes`, `transport` |
| `take.cut` | `take`, `from`, `to` (take frames, `to` not included), `tracks`? (array of track ids; default: all) | `bm_app_take_cut` | `takes`, `arrange` |
| `take.undo`, `take.redo` | `take` | `bm_app_take_undo`, `bm_app_take_redo` | `takes`, `arrange` |

Errors: `state` (engine not running; recording while playing or playing
while recording: there is no overdubbing; no session open for `record`),
`invalid` (`record` with no armed track; a loop shorter than 10 ms, or
`loop` true with no loop set), `not_found` (no such take, or no
take selected), `no_space`, `unsupported` (take of another sample rate than
the engine runs at: it is refused, not converted), `bad_request` (`seek`
with both or neither of `frame` and `timeline`; `set` with none of its
members, or one that is not a boolean).

`take.param` edits the mix of the selected take (4.11), at any time but
while recording (`state`). It never touches the live mixer, and no MIDI
controller edits a take. A playing take is heard with the change at once.
Clients should copy the transport's nonzero `take_instance` at the start of an
edit and send it with every move, including the final one. If it no longer
matches, the daemon returns `stale_target` without applying the edit. Omitting
it retains the legacy behavior of writing to whichever take is selected.
`invalid` for a parameter the log does not hold. `take.reset` takes an edit
back; the take is then as recorded there (`not_found`: it was not edited).
The edits are in the take's directory (SESSION_FORMAT 7.1), written
half a second after the last change; the log is never changed, and
`automation.mid` has what was recorded.

`take.export_midi` writes the take's `automation.mid` again (section 1 of
this document serves it, SESSION_FORMAT section 7 describes it): for a take
that recovery repaired or whose export failed. `state` for a take that is
being recorded or not repaired yet, `not_found` for one that does not exist
or has no automation. The `ack` comes when the file is complete.

`take.rename` sets the display name of a finished take while the transport is
stopped (`state` otherwise). The name must be a nonblank single line of at most
47 UTF-8 bytes. It is saved in `name.json`; neither selection, take number nor
recording files change.

`take.delete` removes the take's directory from the disk; there is no undo.
`state` unless the transport is stopped, and for a take that is not finished.
When it was the selected take, the next one is selected, or the one before it;
no fader moves. Numbers of takes do not change.

`take.cut` deletes a stretch of some tracks. It is written down in the take
(SESSION_FORMAT.md, section 12) and leaves a gap: the take keeps its length,
the track files stay as they are, and so does the automation. A `to` beyond the
end is the end. When everything there is deleted already, nothing happens and
the answer is `ack`. `take.undo` takes the take's last `take.cut` back, whoever
sent it and also after a restart; `take.redo` does it again, until the next
`take.cut`. What a take has lost is in 9.1. Errors: `state` while recording and
for a take that is not finished; `not_found` for a take that does not exist, a
track it does not have, and when there is nothing to undo or redo; `invalid` for
an empty range or list; `format` when the take's `edits.json` is damaged; `full`
at 4096 cuts. A take that is playing goes on from the same place, as after a
`transport.seek` to it.

Recording stops by itself, with a `notice`, when the disk is full or fails.
Playback stops by itself at the end of the take; the position then is the
take's start.

**What the commands do, in any order and from any number of pages.** They
say what is wanted; the daemon brings the audio thread there (states and
transitions: `include/breadmix/bm_transport.h`). The `transport` message
that follows a command shows the wanted state at once.

- `transport.play` while playing: starts again at `from` (or does nothing
  without `from`). A `from`, or a stopped position, at or beyond the end of
  the take plays from its start. While recording: `state`.
- `transport.record`: only from a full stop; while playing, or while a stop
  is still being carried out: `state`.
- `transport.stop`: always accepted. After a play the position is where it
  stopped.
- `transport.seek`, stopped: the position moves and no parameter does
  (4.3). Playing: the take
  goes on from there; all its tracks fade out over 10 ms and start again on
  the same frame, fading in over 10 ms, typically 15 ms after the command.
  A position beyond the end is the end. `timeline` beyond the last take is the end of the last take; a take that
  is being recorded or cannot be read takes no room on the timeline.
  Recording: `state`.
- `take.select` is a seek to frame 0 of that take: while playing, the play
  goes on with that take from its start. It also works while the engine is
  stopped, and for a take of another sample rate: the selected take is the one
  the arrangement view shows (9.6). `transport.play` refuses those.
- `take.select` with `take` 0 selects none: LIVE. Only with the transport
  stopped, else `state`. A session opens with no take selected; a take that
  was recorded is selected when it is finished.
- **Every track's `source` is `live` while no take is selected and while
  recording, else `take`.** The daemon switches them, each as a `param` with
  `src` `"internal"`, crossfading over 10 ms. A track on `take` is silent
  unless the take plays and has a file for it.
- A track file that is missing, damaged or shorter than the take plays as
  silence where there is nothing; a `notice` names the first such file when
  the take is selected. A read error or a disk that is too slow gives
  silence for the gap (`status.play`), never a blocked audio thread.
- What was deleted (`take.cut`) plays as silence; what is left fades out over
  5 ms before it and in over 5 ms behind it.
- **The loop** (`transport.set` with `loop`, `loop_start`, `loop_end`; a
  member left out stays as it is). With `loop` true, a play that starts
  before `loop_end` goes back to `loop_start` every time it reaches
  `loop_end` and never stops by itself; one that starts at or after
  `loop_end` plays to the end of the take. The position in the meter frames
  is the take frame, so it goes back too. At the seam the take fades out
  over 5 ms and in over 5 ms, and every parameter the loop's automation
  moves goes back to its value at `loop_start` (a `param` with `src`
  `"auto"`, as any replayed move). A change while the take plays is a seek to
  where it is when the play loops, or would loop from there; else it counts
  from the next play. A stop leaves the position where the play was. The loop
  is one for the session (the same frames whichever take is selected), is not
  saved, and is forgotten when another session is opened, made or closed. A
  recording never loops.

### 5.5 MIDI

| Message | Members | Calls | Follows |
|---|---|---|---|
| `midi.learn` | `t`, `id`, `p`, `bus`? | `bm_app_midi_learn` | `midi` with `learn` set; when a controller is moved, `midi` with the new mapping and `learn` null |
| `midi.learn.cancel` | — | `bm_app_midi_learn_cancel` | `midi` |
| `midi.unmap` | `t`, `id`, `p`, `bus`? | `bm_app_midi_unmap` | `midi` |

The UI offers learn for `gain`, `send`, `pan`, `mute` and `solo`; the
server accepts any parameter of section 4.3 except `source` and `arm`.

- **A controller that is mapped elsewhere** moves to the new parameter; the
  old one loses it. **A parameter that has a mapping** takes the new
  controller in its place.
- The controller move that is learned is not applied. From the next move on
  the parameter follows the controller, *jumping* to its position: there is
  no pick-up (soft takeover) in v1.
- **Learn stays armed** until a controller moves, it is cancelled, it is
  armed for something else, the strip or bus is removed, or another session
  is opened. A page that goes away does not cancel it.
- Controllers 120 to 127 are channel mode messages ("all notes off"), not
  controllers: they are neither learned nor applied. Other messages (notes,
  pitch bend) are ignored.
- **Values.** Gain and send follow the fader taper (section 4.1), so a
  controller at two thirds of its travel shows a fader at two thirds. Pan:
  0 is −1, 64 the centre, 127 is +1. Switches: 64 and above is on; a button
  that sends 127 when pressed and 0 when released therefore has to be set
  to toggle at the controller to work as a switch.
- A mapping names its port; one with `port` `""` (only possible by editing
  `session.json`) serves every port without a mapping of its own.
- Mappings are kept when the device is unplugged and work again when it is
  back, also under another number. A removed track, bus or send takes its
  mappings with it.

### 5.6 Sessions

| Message | Members | Calls | Follows |
|---|---|---|---|
| `session.list` | — | `bm_session_list` | `sessions` (to the asking client) |
| `session.new` | `name` (placed under the sessions root) or `dir` (absolute path), `sample_rate`?, `bit_depth`? | `bm_app_session_new` | `state`, `takes` |
| `session.open` | `dir` | `bm_app_session_open` | `state`, `midi`, `transport`, `takes`; a `notice` if takes were repaired |
| `session.save` (legacy explicit flush) | — | `bm_app_session_save` | — |
| `session.undo`, `session.redo` | — | `bm_app_session_step` | changed mixer/state, `session_history` when availability changes |
| `session.clone` | `name`, `include_takes`? (boolean, default `false`) | `bm_app_session_clone` | with takes, a completion `notice` |
| `session.close` | — | `bm_app_session_close` | `state`, `midi`, `takes` |
| `session.root` | `dir` (absolute path of an existing folder) | `bm_app_set_sessions_root` | `state` (to everyone) |
| `dir.list` | `path`? (absolute; default the sessions folder, or home while that does not exist) | — (the server reads the folder) | `dirs` (to the asking client) |

Errors: `state` (transport not stopped; `save` with no session open),
`exists` (`new`: the directory already holds something), `not_found`,
`access`, `invalid` (a `name` with a slash, a relative `dir`),
`bad_request` (neither `name` nor `dir`). `session.root` and `dir.list`:
`not_found` (no such folder), `invalid` (not a folder, a relative path),
`access` (`dir.list`: the daemon may not read it). `session.root` is
allowed at any time, also while recording: it only changes where `new` by
`name`, `session.clone` and `session.list` look. The daemon remembers it across restarts
(`~/.config/breadmix/sessions-root`) unless started with `--sessions`.

The daemon autosaves pending session model changes after a brief debounce or
at take start/stop, on close or switch, and on shutdown. Opening the current
path again flushes pending changes before reloading, so reopening does not
revert edits. Close and open return an error if the pending session save fails.

`session.undo` and `session.redo` step one daemon-wide, chronological journal
shared by all clients, including when no session is open. The transport must
be idle to step. The journal keeps up to 500 accepted edits: live mixer,
strips/routing/groups, inserts/sidechains, MIDI mappings, audio settings,
and take overrides, resets and cuts. Undo/redo can update a take other than
the selected one without selecting it. `take.undo` and `take.redo` still step
the named take's cut list for older clients; those actions are themselves
edits in the global journal. Use the global commands for chronological undo.

The journal is in memory and resets when the mixer is replaced by a session
open/new/close. It does not track recording, transport, take selection,
renames, deletion or exporting; it never copies audio. Deleting a take
removes entries for that take, without affecting unrelated history. A new
changed edit after undo discards the redo branch; no-ops and rejected commands
do not discard it. `state.session` includes `undo` and `redo` booleans even
when `open` is false. The daemon also broadcasts
`{"op":"session_history","undo":true,"redo":false}` as availability changes.

`param`, `take.param` and `insert_param` accept an optional `gesture` string
(1–128 UTF-8 bytes). With `param` and `take.param`, consecutive changes to the
same continuous parameter with the same token on the same connection form
one edit; discrete changes form separate steps. With `insert_param`, the
same token and connection group consecutive changes to the same insert slot,
including changes to different parameters and to bool/enum parameters.
This lets a Contour EQ placement or drag undo and redo all its fields at
once. For all three commands, a different changed edit breaks the group,
even if a previous token is reused. For compatibility, `param` also accepts
its original nonzero integer token (1–4294967295).

`session.clone` requires an open session and stopped transport. It writes a
snapshot of the current mixer and settings (including pending autosave changes)
to a new directory under the sessions root. It leaves the open session and its
undo history unchanged. Any existing destination
returns `exists`. With `include_takes: true`, the `ack` means the copy started;
a `notice` reports success or failure. Take files, including automation and
edits, are independent copies. A take file or directory that is a symbolic
link makes the copy fail. A session switch, a take write, and another
clone return `busy` until the copy finishes. A new `session.list` request after
completion sees the clone. Without takes, the clone is ready at `ack`.

`session.close` saves the session, then leaves the default mixer: no tracks,
the default buses, the master at 0 dB and no MIDI bindings. The audio settings
(cards, sample rate, block) stay, and a running engine is restarted with them.

### 5.7 State on demand

`{"op":"state.get"}` → `state`, `transport`, `take_mix`, `midi`, `status` to the asking
client (a page that suspects it missed something).

### 5.8 `ping`

`{"op":"ping","t":1234.5}` → `pong` with the same `t` (any JSON value). For
measuring round-trip time; the WebSocket's own ping keeps the connection
alive.

### 5.9 Inserts

Occupied slots in `state` include `instance`, a nonzero uint32 identifying the
current occupancy at that address. Parameter, bypass and sidechain changes keep
it; replacing, moving away and back, undoing a replacement or reopening a
session gives a fresh instance. It is not written to the session file.

All insert writes may specify `instance` (`0` means an empty slot); `insert_move`
may also specify `to_instance` for its destination. A mismatch returns
`stale_target` and does not mutate the rack. Send the instance observed when the
edit began, not the one present when a pending value is sent. Omitting a guard
preserves legacy writes addressed only by slot.

#### Live dynamics meters

If `hello.insert_meter` is `1`, a client can watch one insert at a time on
its WebSocket. Send `{"op":"insert.watch","strip":"master","id":0,"slot":0,"seq":17}`
and expect the normal `ack` with that `seq`. `strip`, `id` and zero-based `slot`
are the same as for `insert_set` (`"bus"` for a group; master id defaults to 0).
Bounds come from `hello.limits.inserts`. `seq` is a client-chosen positive
uint32; use a fresh value for each selection and ignore messages with old
values. Send `{"op":"insert.watch","seq":18,"strip":null}` to stop, or just
close the connection. Reconnects start unsubscribed. This is not a session edit.

Available for `compressor`, `limiter`, `glue`, `multiband`, `filter` and `contour`. Example WebSocket text
frame (only sent to its subscriber, about 30 Hz):

```json
{"op":"insert.meter","seq":17,"strip":"master","id":0,"slot":0,"active":true,"type":"limiter","frame":48000,"rate":48000,"stream":12,"input_db":-3,"output_db":-1,"detector_db":5,"gr_db":6}
```

- `frame` is the engine frame at the end of the window, not the take
  position. History can use `frame / rate` (Hz) within one `stream`; a new
  `stream` marks a fresh capture (e.g. after rebuilding the insert or engine).
- The three levels are single, channel-linked window maxima in dBFS,
  floored at −120; they may be positive. Input is pre-insert and output is
  post-insert, before any later insert or strip fader. These are sample
  levels, not true peaks. Compressor detector is the linked peak of its own
  input or the track key (after that track's inserts, before fader and mute).
  A missing configured key is silence, not self. Limiter detector is its
  driven signal in full-scale units. Glue detector is its HPF/feedback
  sensing level after its side-chain gain cell (before threshold).
- `gr_db` is positive attenuation: the maximum actual wet gain-cell
  reduction during this window, excluding makeup, drive and dry blend
  (not the difference between meter peaks). Compressor Mix at 0% reports
  zero reduction and the selected detector source level. Limiter reduction
  reads the smoothed gain applied to delayed audio, not requested reduction.
  Window maxima need not be from the same sample.
- `multiband` additionally sends `gr_lo`, `gr_mid`, `gr_hi`: positive dB,
  the individual window maxima of amount-scaled gain reduction, excluding
  band/output gain and solo. `gr_db` is the largest of the three;
  `detector_db` is the largest detected level across active bands (Peak or RMS).
  `filter` sends only `input_db` and `output_db` levels: no detector or GR.
- `contour` sends no detector or GR. After the first complete analysis window,
  `pre_db` and `post_db` are 384 integer dBFS values (floor −96), centered at
  `20 * 1000^(i/383)` Hz, i = 0…383. Each trace is measured from an 8192-frame
  Hann-windowed FFT with a 2048-frame hop. Neighboring windows are averaged in
  power; stereo channels do not cancel. Missing
  traces mean not ready, not silence.
- When unavailable (bypassed, empty, unsupported, missing strip or stopped
  engine), the frame contains only `op`, `seq`, `strip`, `id`, `slot` and
  `active:false`. Clear the display on that, a selection change, connection
  loss or a meter timeout (e.g. 250 ms without data). A watch follows its
  addressed slot after edits, with fresh samples only. On session changes,
  clear client history and select again. Frames are best effort and can be
  dropped, not replayed. Existing binary strip meters are unchanged.

#### Multiband controls (Master UI)

Use the normal `insert_param` by index from `hello.fx` parameter IDs. The
original 25 indices and defaults are unchanged. `sc_gain` is appended at
25 (−24…+24 dB, default 0); it trims **only the external detector input**.
Multiband shares one `insert_sidechain` switch and source across its three
LR4 band detectors. Use `on:true,track:<track id>` to key it or `on:false`
to use its own input; read `sidechain` in slot state. Off is the default.
An enabled missing key is silence.
Live and export use the same mixer; there is no key-latency compensation.

`detector` (Peak/RMS), `knee` (SOFT), `amount` (%), `solo` (Off/Low/Mid/High),
`split_lo`, `split_hi`, `output`, and `{lo,mid,hi}_{on,thr,ratio,attack,release,gain}`
are existing device parameters. Band off bypasses its compressor, not its
signal. Solo remains saved as in BreadMix. Use slot bypass for device on/off.
For other Master inserts use their existing descriptor ranges and IDs;
parallel compression is BreadMix's dry/wet compressor, not a new hardware
send/return bus. No synthetic hardware controls or meter estimates.

`limits.inserts` is the number of addressable positions per strip, not the
length of the `inserts` array in `state`. The array uses stable zero-based
positions (including `null` holes); trailing empty positions beyond the
original four are omitted. At most 128 occupied positions beyond the
original four are shared across the session. A new addition at capacity
returns `full`; a removal releases its position. On a track
they come after the input and before mute, fader and pan; the recorder
takes the input before them, so takes are dry
(`bm_insert.h`, ARCHITECTURE.md section 5).

```json
{"op":"insert_set","strip":"track","id":3,"slot":0,"type":"filter","seq":7}
{"op":"insert_param","strip":"track","id":3,"slot":0,"param":1,"value":120}
{"op":"insert_set","strip":"bus","id":2,"slot":0,"type":"compressor"}
{"op":"insert_bypass","strip":"master","id":0,"slot":3,"bypass":true}
{"op":"insert_sidechain","strip":"bus","id":9,"slot":0,"on":true,"track":3}
{"op":"insert_set","strip":"bus","id":2,"slot":0,"type":""}
```

| Message | Members | Calls |
|---|---|---|
| `insert_move` | `strip`, `id`, `slot`, `to`: rotate occupied positions from `slot` to `to`, skipping holes. Both endpoints must be occupied; stop transport first. One undo step in an open session. | `bm_app_insert_move` |
| `insert_set` | `strip`, `id`, `slot`, `type` (string: a `type` of `hello.fx`, or `""` to empty the slot) | `bm_app_insert_set` |
| `insert_bypass` | `strip`, `id`, `slot`, `bypass` (boolean) | `bm_app_insert_bypass` |
| `insert_param` | `strip`, `id`, `slot`, `param` (index into the effect's `params` in `hello.fx`, from 0), `value` (number) | `bm_app_insert_param` |
| `insert_sidechain` | `strip`, `id`, `slot`, `on` (boolean), `track` (a track's id, `0` = none; missing = the one the slot has) | `bm_app_insert_sidechain` |

- `strip` is `"track"`, `"bus"` or `"master"`; `id` the track's or bus's
  id. A group is a bus (5.2.1): `"strip":"bus"` with the group's id. The
  master's `id` is `0` and may be left out. `slot` is
  0 .. `limits.inserts` − 1.
- `insert_set` with another effect replaces what was in the slot by the new
  one at its defaults (`def`), not bypassed. The effect that is there
  already changes nothing. `""` empties the slot, also an empty one.
- `insert_param` limits `value` to the parameter's `min` .. `max`.
- `insert_sidechain` (an external side-chain; ARCHITECTURE.md 12.1): with
  `on` the effect's detector listens to the track `track`, before its mute,
  fader and pan. Track inserts use the source before its effects; buses,
  groups and master use it after its effects. The source is heard only
  where it was routed before. Off, it listens
  to its own input again and `track` is kept. On with `track` `0`, or with
  a track that was removed, the key is silence: the effect does not
  compress. A track that is removed keeps its id in the slot (undo brings
  the key back; ids are never reused). Replacing the effect
  (`insert_set`) clears it.
- **Follows:** after the `ack`, a `state` to every client, the sender too,
  also when nothing changed (a value already at its limit): it is how the
  sender learns the value that was stored. A command that fails changes
  nothing and sends no `state`. The `rev` stays the same: the layout of the
  meter frames does not change. A page should send at most one
  `insert_param` per control every 30 ms while it is dragged, and always
  the final value, and keep showing the dragged value until the control is
  let go.
- Allowed at any time, also while recording and playing, and heard at once;
  a new parameter value is approached smoothly (no clicks). Inserts are not
  automated: a take records none of these changes.
- They are saved with the session (`session.json`, SESSION_FORMAT.md
  section 3), and session undo / redo (5.6) brings them back with the rest
  of the mixer.

Errors: `bad_request` (a member missing or of the wrong type: `bypass` not
a boolean, `value` not a number), `invalid` (`strip` not one of the three,
`slot` out of range, an unknown `type`, `param` beyond the effect's, a
`bypass` or `param` for an empty slot; `insert_sidechain` for
an empty slot or an effect without `sidechain`), `not_found` (no track or
bus with that `id`, an `id` other than 0 for the master, a `track` that is
not in the session other than the one the slot has), `state` (a session is
being opened or closed at that moment; try again). `insert_set` can also
fail when the effect cannot be started for the running engine (`internal`
for want of memory); the slot is then as it was.

## 6. Meter frames (binary)

One binary WebSocket frame per snapshot, about 30 a second
(`bm_meter_snapshot`, through `bm_app_read_meters`). The server sends only
the newest snapshot and skips a client whose socket is not ready: meter
frames are never queued.

All integers are **little-endian**. Offsets in bytes.

| Offset | Size | Type | Field |
|---|---|---|---|
| 0 | 1 | u8 | `type` = 1 (meters) |
| 1 | 1 | u8 | `version` = 1 |
| 2 | 2 | u16 | `flags`: bits 0-1 transport state (0 stopped, 1 recording, 2 playing); other bits 0 |
| 4 | 4 | u32 | `rev`: the `rev` of the `state` this frame's layout belongs to |
| 8 | 2 | u16 | `n_tracks` |
| 10 | 2 | u16 | `n_buses` |
| 12 | 4 | u32 | reserved, 0 |
| 16 | 8 | u64 | `engine_frame`: sample clock when the snapshot was taken |
| 24 | 8 | u64 | `transport_frame`: take frame (position); 0 while stopped |
| 32 | 8 × `n_tracks` | | track records, in the order of `state.tracks` |
| … | 4 × `n_buses` | | bus records, in the order of `state.buses` (groups included) |
| … | 4 | | master record |

Total length: `36 + 8·n_tracks + 4·n_buses` bytes.

Track record (8 bytes), four `i16` levels:

| Offset | Field |
|---|---|
| 0 | `in_l`: input level, left or only channel (before inserts and fader: what is recorded) |
| 2 | `in_r`: input level, right channel |
| 4 | `out_l`: after fader and pan, left |
| 6 | `out_r`: after fader and pan, right |

Bus record and master record (4 bytes): `out_l`, `out_r` (after the strip's
fader). A mono bus (`state.buses[].channels` 1) has its one level in `out_l`
and silence in `out_r`: show one bar for it, two for a stereo bus and for
the master. The levels are the bus's own wherever it plays (the master,
direct outs, or nowhere).

A **level** is the peak since the previous frame in **hundredths of a dB**
relative to full scale: `round(100 · 20·log10(peak))`, limited to
−12000..+2400. `0` is full scale; a value above 0 means the signal exceeds
full scale (it would clip a file or the converter). **−32768** means
silence (no signal at all, or below −120 dB) and is also what the unused
right channel of a mono track or a mono bus carries.

Rules for the page:

- Ignore a frame whose `rev` differs from the last `state` received (the
  strips changed and the new `state` is on its way).
- Ignore frames with an unknown `type` or a larger `version` whose length
  does not match.
- Peak hold, decay and clip lamps are the page's business (the reference
  page holds a peak for 1.5 s and a clip lamp for 2 s).
- `transport_frame` drives the position display while recording or playing.

Example, one mono track, two buses, stopped, track peaking at −6.02 dB in
and −12.04 dB out, bus 1 at −20 dB, bus 2 silent, master at −12.04 dB
(52 bytes):

```
01 01 00 00  11 00 00 00  01 00 02 00  00 00 00 00     type, version, flags, rev 17, 1 track, 2 buses
00 5c 26 05  00 00 00 00  00 00 00 00  00 00 00 00     engine_frame 86400000, transport_frame 0
a6 fd 00 80  4c fb 4c fb                               track: in -602, (mono) -32768, out -1204 / -1204
30 f8 30 f8  00 80 00 80                               bus 1: -2000 / -2000, bus 2: silent
4c fb 4c fb                                            master: -1204 / -1204
```

## 7. What v1 leaves out

MIDI output and controller feedback, more than one master
output pair, automation of inserts, authentication (also with `--bind`). The
message names `midi.out.*` are reserved for them.

## 8. Additions by the server (phase d)

Nothing above changes its meaning here. This section says what the server
does where the text above leaves room, so that a client can rely on it.

**HTTP**

- Checks come in this order: malformed or too large (`400`, `431`; `505` for
  a version other than HTTP/1.x), `Host` (`403`), method (`405`), a body
  announced by `Content-Length` or `Transfer-Encoding` (`400`), the path.
- The query (`?...`) of a request is ignored: `/app.js?v=2` is `/app.js`.
- `/ws` without a correct upgrade gets `426`; a bad `Sec-WebSocket-Key` gets
  `400`. `Origin` is checked before both. On port 80 the origin is accepted
  without a port, as browsers send it.
- A request that is not complete after 10 s gets `408`.
- Every path under `/api/` that is not in the table is `404`; files in
  `web/api/` are never served.
- Every answer carries `X-Content-Type-Options: nosniff`,
  `X-Frame-Options: DENY` and `Cross-Origin-Resource-Policy: same-origin`, so
  another site can neither frame the page (and have the user click in it
  unknowingly) nor load its files. A `.js` file therefore must have that
  extension to run.
- No `GET` route changes anything, so `Origin` matters for `/ws` only.

**WebSocket**

- Further close codes: `1001` when the daemon exits, `1003` for a binary
  message, `1007` for text that is not UTF-8.
- What waits for a slow client: a newer `state`, `transport`, `midi`,
  `devices`, `status`, `takes`, `exports` or `param` (of the same parameter) replaces an
  older one that has not been started, and takes the place at the end.
  `ack`, `error`, `notice`, `sessions`, `dirs` and `pong` are never dropped. A client
  with more than 2 MiB waiting, or that takes nothing for 30 s, is
  disconnected.
- Meter frames that are not sent one for one (more than 30 a second) are
  merged: the newest position, the highest peaks.

**Messages**

- `bad_request`: a member is missing or of the wrong JSON type (also a
  fraction where a whole number belongs, `seq` included; `seq` is then
  `null`). `invalid`: the right type, but out of range or without meaning.
  An id no strip can have (negative, beyond 32 bits) is `not_found`.
- The `ack` comes before the messages that follow from the command.
- Several changes at one moment may be reported by one `state`. A `state`
  repeats the last `rev` in answer to `state.get`, and when the controller
  lost `param` events because too many came at once: the `state` then stands
  for them. Always take a `state` as it comes.
- `transport` is also sent after a `state` that changed it (engine started
  or stopped, session opened or closed).
- `param` with a clamped value is sent to the originator also when the
  stored value was already at that limit and nothing changed.
- `session.new` takes exactly one of `name` and `dir`; both are a
  `bad_request`. A `name` that is empty, `.`, `..`, longer than 200 bytes or
  contains control characters is `invalid`.
- An empty `name` is `invalid` in `track.set` and `bus.set`, and means the
  default name in `track.add` and `bus.add`.
- A `status` caused by a counter that moved comes within 0.1 s, and the next
  regular one a second after it.

## 9. The arrangement view (phase i)

Added to protocol 1; a client that does not know it loses nothing. The page
asks for pictures of the recorded takes over HTTP and is told over the
WebSocket when there is something new. The daemon never sends audio: a
waveform is min/max pairs, at most 4096 columns of them per request.

All three routes are `GET`, obey section 1 (`Host`, no CORS) and answer with
`Cache-Control: no-cache`. They are worked out on a thread of their own, so a
slow disk delays the answer and nothing else. A client that closes the
connection gives the request up. `400`: a parameter is missing, given twice or
out of range; `404`: no such take, or another path below `/api/arrange`;
`503`: more than 256 requests are waiting.

### 9.1 `/api/arrange`: the layout

```json
{"rev":12,"sample_rate":48000,
 "takes":[
  {"take":1,"pos":0,"length":13824000,"sample_rate":48000,"start_ms":1796259301000,
   "recording":false,"live":false,"recovered":false,
   "tracks":[{"id":3,"name":"Kick","channels":1,"peaks":"ready","frames":13824000,
              "cuts":[[480000,960000]]}],
   "undo":1,"redo":0,
   "auto":"ready",
   "lanes":[{"t":"track","id":3,"p":"gain","n":4711},
            {"t":"track","id":3,"p":"send","bus":2,"n":0},
            {"t":"master","p":"gain","n":12}]}]}
```

**The session timeline.** Its unit is a frame at the session's sample rate
(`sample_rate` of the answer). Takes lie end to end in ascending number: take
1 starts at 0 and every other take where the one before it ends. `pos` is
where a take starts; frame `f` of the take is at
`pos + f × (sample_rate of the answer ÷ sample_rate of the take)`. The pauses
between takes are not part of the timeline (the wall clock never places
audio, ARCHITECTURE.md 6; a session that is opened again the next day would
else be mostly empty); `start_ms` says when a take was recorded. Only this
answer defines positions: a client adds nothing up itself.

| Member | Meaning |
|---|---|
| `rev` | changes whenever this answer changes in a way a page should know, see 9.4 |
| `length` | frames of the take, in its own sample rate. For a live take: what is cached so far (the clip's true end is `transport_frame` of the meter frames) |
| `recording` | the take has its `RECORDING` marker: being recorded, or cut short and not repaired |
| `live` | it is being recorded now |
| `tracks[]` | the recorded tracks (from `take.json`), by track id |
| `tracks[].peaks` | `"ready"`; `"building"`: usable up to `frames`; `"failed"`: the cache could not be written, there is no waveform (the recording is not affected); `"none"`: unfinished take or unreadable file |
| `tracks[].cuts` | what was deleted from the track (`take.cut`): `[from, to)` in take frames, ascending, neither touching nor overlapping. The peaks of 9.2 are those of the file, with nothing left out: the page leaves the cuts out |
| `undo`, `redo` | how many times `take.undo` / `take.redo` can be sent |
| `auto` | the take's automation: `"ready"`, `"building"` (also while live), `"none"` (no log), `"failed"` |
| `lanes[]` | every parameter in the log, addressed as in 4.3; `n` = changes logged (key frames do not count), 0 = it never moved |

Automation is read when a page asks for the layout for the first time, so
`auto` may first be `"building"` with an empty `lanes`; `rev` then changes.

### 9.2 `/api/arrange/peaks?take=1&k=14&first=0&n=1024&tracks=3,4`

Waveforms of up to 64 tracks. A **column** is `2^k` take frames (`k` 0..30),
column `c` covers frames `c·2^k .. (c+1)·2^k − 1`; the answer has columns
`first .. first+n−1` (`n` 1..4096, tracks × `n` at most 131072). Columns are
exact min/max of their frames, not estimates. `k` 8 and more come from the
peak cache, finer ones from the track file (at most `n` × 128 frames are
read). At `k` = 0 a column is one frame, so min = max (24-bit samples: one
apart by the rounding below): that is what a screen of a few milliseconds
needs, and the finest there is.

Binary, little-endian:

| Offset | Size | Field |
|---|---|---|
| 0 | 4 | `"BMPR"` |
| 4 | 2 | u16 version = 1 |
| 6 | 2 | u16 number of tracks, in the order asked for |
| 8 | 4 | u32 take |
| 12 | 1 | u8 `k`; 3 bytes 0 |
| 16 | 8 | u64 `first` |

then for every track 24 bytes and its columns:

| Offset | Size | Field |
|---|---|---|
| 0 | 4 | u32 track id |
| 4 | 1 | u8 channels (0: the take has no such track) |
| 5 | 1 | u8 state: 0 none, 1 building, 2 ready, 3 failed (9.1) |
| 6 | 2 | 0 |
| 8 | 4 | u32 number of columns that follow: `n`, or 0 when there is nothing to show |
| 12 | 4 | 0 |
| 16 | 8 | u64 frames known, from frame 0 of the take |
| 24 | 4 × channels × columns | per column and channel: i16 min, i16 max |

Samples are scaled to 16 bits, the min rounded down and the max up (a peak is
never smaller than it is). **min > max** (32767, −32768) marks a column with
no known audio; silence is 0, 0. A column that is partly known is the min/max
of the known part, so in state 1 the last columns may still change. A column
that lies entirely before `known` is final.

### 9.3 `/api/arrange/auto?take=1&k=14&first=0&n=1024&lanes=track:3:gain,track:3:send:2,master:0:mute`

Automation of up to 64 parameters (lanes × `n` at most 65536) over the same
kind of columns. A lane is `track:<id>:<p>`, `bus:<id>:<p>` or
`master:0:<p>` with `p` = `gain`, `pan`, `mute`, `solo`, or
`track:<id>:send:<bus id>`. Never more than a bounded amount comes back: a
lane with few changes in the range comes as events, any other as min/max per
column.

| Offset | Size | Field |
|---|---|---|
| 0 | 4 | `"BMAR"` |
| 4 | 2 | u16 version = 1 |
| 6 | 2 | u16 number of lanes, in the order asked for |
| 8 | 4 | u32 take |
| 12 | 1 | u8 `k` |
| 13 | 1 | u8 state of the take's automation: 0 none, 1 building or live, 2 ready, 3 failed; 2 bytes 0 |
| 16 | 8 | u64 `first` |
| 24 | 4 | u32 `n`; 4 bytes 0 |

then per lane 16 bytes: u8 mode (0: not in the log; 1: events; 2: columns),
3 bytes 0, u32 count, f32 start (the value just before the range, NaN = none
yet), 4 bytes 0; followed by

- mode 1: `count` × (u64 take frame, f32 value, 4 bytes 0). At most 1024
  (fewer when many lanes are asked for together: 4096 ÷ lanes). The value is
  held between events.
- mode 2: `count` = `n` × (f32 min, f32 max, f32 last): the lowest and
  highest value while the column lasts, held values included, and the value
  at its end.

Values are as in 4.3: dB, −1..1, 0 / 1.

### 9.4 `arrange` (server → client)

```json
{"op":"arrange","rev":13}
```

The answer of `/api/arrange` has a new `rev`: a take began, ended, was
repaired, edited or removed, a waveform or the automation became available, or a
build made progress (about once a second). At most four a second; a page
that shows the arrangement asks for the layout again. Not sent on connect.

### 9.5 A recording in progress

The page asks again for the tiles that the take grows into (the reference
page: every 250 ms). Audio appears as soon as the recorder has handed it to
the OS, which it does four times per flush interval (every 0.5 s by default);
automation as soon as the log's records are in the file.

### 9.6 One take at a time

The page shows one take: `transport.take`, or `recording_take` while recording.
It draws that take from 0 and leaves `pos` out; the session timeline stays what
`transport.seek` with `timeline` and the members `take_start` and
`timeline_end` (4.4) mean. A click on the ruler is a `transport.seek` with the
frame. The playhead is the running take frame.

## 10. Exports

Added to protocol 1; a client that does not know it loses nothing. A page
asks for audio files made from a take over the WebSocket, follows their
progress in the `exports` message and downloads them over HTTP, also from
another machine (`--bind`): the files are on the daemon's disk, the browser
gets them through the page's own address, with the checks of section 1.

**What can be exported.** One take at a time, `[from, to)` in frames of the
take (default: all of it), exactly those frames:

| `what` | Files |
|---|---|
| `master` | one: the master, as playback plays the take (its automation, the take's edits and mix, muted lanes, the mixer) |
| `stems` | one per track the take recorded: the track's own post-fader, post-pan output, as it reaches the master directly (its sends are not in it); with `"master":true` the master as well |
| `track` | one: the stem of `track` |

The mix is the one the page hears at the moment of `export.start`
(automation replay on or off, muted lanes, the live mixer's values for what
the take does not have): it is copied then, and later changes do not
affect the export. A track that solo silences in the mix is silent in its
stem (ARCHITECTURE.md 19). Formats:

| `format` | Members | File |
|---|---|---|
| `wav` (default) | `bits`: 24 (default) or 16 | stereo PCM at the take's sample rate; 16 bit with TPDF dither; RIFF/WAVE, RF64 past 4 GiB (SESSION_FORMAT.md 5.1 layout) |
| `mp3` | `kbps`: 128, 160, 192, 256 or 320 (default) | MPEG-1 layer III, constant bit rate, joint stereo, by LAME; 32, 44.1 or 48 kHz as the take (above that: 48000, or 44100 for 88.2 / 176.4 kHz); a LAME Info tag with the encoder delay and padding, so that gapless players give back exactly the frames asked for |

Samples beyond full scale are clipped in the file; `peak` and `clipped`
say whether that happened. MP3 uses bundled LAME. `formats.mp3.available`
is always `true` (retained for protocol compatibility); `renderer` reports
whether the build can render takes.

### 10.1 Commands

| `op` | Members | Answer |
|---|---|---|
| `export.start` | `take`, `what`, `track` (for `track`), `master`? (boolean, for `stems`), `from`?, `to`?, `format`?, `bits`?, `kbps`? | `ack` with `id`: the export's number |
| `export.cancel` | `id` | `ack`; the files made so far are removed |
| `export.delete` | `id` | `ack`; the export is cancelled if it runs, its files are removed from the disk and it leaves the list |

Errors of `export.start`: `bad_request` (a member missing or of the wrong
type), `invalid` (`what`, `format`, `bits`, `kbps` unknown; a range that is
empty or goes beyond the take), `not_found` (no such take; the take has no
such track), `state` (no session open; the take is being recorded or not
repaired), `format` (its length cannot be read), `unsupported` (a daemon built without
the renderer), `full` (8 exports are waiting
already). `export.cancel`: `not_found`, `state` (it has ended). An export
that fails later says so in `exports`, not as an error.

Exports run one after another, on a thread of their own: the audio, the
recorder and the server do not wait for them. While a take is recorded an
export writes at most 16 MiB a second.

### 10.2 `exports` (server → client), `/api/exports`

```json
{"op":"exports","rev":7,"renderer":true,
 "formats":{"wav":{"available":true,"bits":[16,24]},
            "mp3":{"available":true,"kbps":[128,160,192,256,320],"encoder":"LAME 3.100"}},
 "exports":[
  {"id":3,"state":"done","progress":1,"take":1,"what":"stems","master":true,
   "from":0,"to":13824000,"format":"wav","bits":24,"take_sample_rate":48000,
   "created_ms":1796259301000,
   "files":[{"name":"take-0001-master.wav","kind":"master",
             "url":"/api/exports/3/take-0001-master.wav","bytes":82944128,
             "peak":0.97,"clipped":0},
            {"name":"take-0001-track-03-Kick.wav","kind":"track","track":3,
             "url":"/api/exports/3/take-0001-track-03-Kick.wav","bytes":82944128,
             "peak":0.5,"clipped":0}]}]}
```

The exports of the open session, oldest first; the daemon remembers the last
32 (also those of other sessions; they are listed when that session is open
again). Sent to every page when one starts, makes progress (at most four
times a second), ends, or is deleted, and when another session is opened;
not on connect: a page asks for `/api/exports` (the same object) when it
wants the list.

| Member | Meaning |
|---|---|
| `state` | `queued`, `running`, `done`, `failed`, `cancelled` |
| `progress` | 0..1 |
| `code`, `error` | `failed`: an error code of section 3 (`no_space`, `io`, `format`, ...) and the reason in English |
| `files[]` | every file the export makes, in this order: the master, then the tracks by the take's order. `url` and `bytes` once `done`; `peak` (1 = full scale) and `clipped` (samples beyond it) while it runs and when done |
| `track` | of a file: the track id |

A file name is made by the daemon from the take number and the track's id
and name (letters, digits, `.`, `_`, `-` only), never taken from a client.

### 10.3 `/api/exports/<id>/<file>`

The file, with `Content-Disposition: attachment; filename="<file>"`,
`Content-Length` and `Cache-Control: no-cache`, sent from the disk as the
connection takes it (a file of gigabytes needs no memory). `404` unless the
export is `done`, belongs to the open session, and `<file>` is one of its
`files[].name`. No ranges (a download that breaks starts again).

### 10.4 On the disk

`<session>/exports/take-0001-20261204-060312-stems/` (UTC time of the
request), with the files and an `export.json` (SESSION_FORMAT.md 13). They
stay there after the daemon ends; `export.delete` removes them.

