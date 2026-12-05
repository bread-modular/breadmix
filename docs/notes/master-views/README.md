# Master detail views: reference and live BreadMix

Same Firefox viewport, full page (not scaled crops). Left in each pair is the
[firmware page](https://github.com/bread-modular/big-modular/blob/2f2fe7c4d937274721a5d78047e54ac94ba934e5/modules/32bit/firmware/master/web/index.html)
running the pinned `demo.js`. Right is a real `breadmixd` using its realtime dummy
sine inputs and the §5.9 descriptors, state and selected-slot meter frames. No
firmware demo data is used to draw BreadMix. Signal, parameter defaults and
capture times differ; these are layout/gesture comparisons, not audio null tests.

| View | Desktop (1366 × 768) | Phone (390 × 844) |
|---|---|---|
| Filter | [Original](desktop-filter-reference.png) · [BreadMix](desktop-filter-breadmix.png) | [Original](phone-filter-reference.png) · [BreadMix](phone-filter-breadmix.png) |
| Limiter | [Original](desktop-limiter-reference.png) · [BreadMix](desktop-limiter-breadmix.png) | [Original](phone-limiter-reference.png) · [BreadMix](phone-limiter-breadmix.png) |
| Compressor | [Original](desktop-compressor-reference.png) · [BreadMix](desktop-compressor-breadmix.png) | [Original](phone-compressor-reference.png) · [BreadMix](phone-compressor-breadmix.png) |
| Glue | [Original](desktop-glue-reference.png) · [BreadMix](desktop-glue-breadmix.png) | [Original](phone-glue-reference.png) · [BreadMix](phone-glue-breadmix.png) |
| Multiband | [Original](desktop-multiband-reference.png) · [BreadMix](desktop-multiband-breadmix.png) | [Original](phone-multiband-reference.png) · [BreadMix](phone-multiband-breadmix.png) |

## Intentional differences

- BreadMix keeps its transport, insert position selector, leftmost Bypass and resizable drawer. No CV/MODE assignments or hardware save controls. The paired filter cards, limiter and release cards, compressor curve/history/timing, glue needle and multiband fills come from the firmware views. Short layouts reduce knob spacing, wrap controls and omit explanatory copy instead of paging.
- The compressor’s Mix and Knee replace the hardware parallel-bus sends/return. A transfer dot shows the actual input/output maxima, not an input inferred from GR. History uses engine frame time, not the simulated demo polling interval. Missing meters clear to a dash; they do not imply zero attenuation.
- The selected band carries **Kick / Self**, but the route is **slot-wide** per [§5.9](../../PROTOCOL.md#59-inserts). Kick uses the chosen track post-inserts/pre-fader, not the hardware kick tap. Tracks are self-only. Gain, detector, knee, solo, split points, amount and band controls are actual parameters; solo is saved. Each band has its own measured GR (`gr_lo`, `gr_mid`, `gr_hi`).
- DelayVerb and Resonator remain rack inserts, not Master views. No channel-strip layout or native DSP changes in this port.

## Reproduce

From the repository root, with the daemon built and Node and Firefox available:

```sh
pin=2f2fe7c4d937274721a5d78047e54ac94ba934e5
src=$(mktemp -d)
for file in index.html demo.js; do
  curl -fsSL "https://raw.githubusercontent.com/bread-modular/big-modular/$pin/modules/32bit/firmware/master/web/$file" -o "$src/$file"
done
node docs/notes/master-views/compare.mjs "$src" /tmp/master-view-comparison
```

The comparison creates its own disposable session directory. On both sizes it
selects a real key track, selects Mid, switches Self and Kick, verifies the
returned track ID and waits for native per-band meter data before capturing.
The routed browser tests cover parameter editing, filter/crossover drags,
bypass and fit at 320×568, 568×320, 844×390, 1366×640 and 1366×768.
