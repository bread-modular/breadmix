/*
 * bm_fx.h - the built-in effects for the insert slots.
 *
 * Module fx (src/fx/, tests/test_fx*.c).  Portable C11, no OS calls.  The
 * devices are bm_processor implementations (bm_insert.h); this header is
 * their registry and the description of their parameters, from which a host
 * (session file, protocol, page) can build itself.
 *
 *   type         label                 latency (frames)
 *   "contour"    Contour EQ            0 (five editable parametric bands)
 *   "filter"     Filter                0
 *   "limiter"    Limiter               round(5 ms x rate), whatever the look-ahead
 *   "multiband"  Multiband dynamics    0
 *   "compressor" Compressor            0
 *   "glue"       Glue compressor       round(0.1 ms x rate)
 *   "delayverb"  DelayVerb             0 (creative delay, not compensated)
 *   "resonator"  Resonator             0 (creative delay, not compensated)
 *
 * The first five follow the Big Modular 32bit master's devices (ms_dsp.c), made
 * into stereo inserts:
 *
 *   filter     a low cut and a high cut, each with its own switch, frequency,
 *              resonance and slope (12, 24 or 48 dB/oct: 1, 2 or 4
 *              state-variable sections, Butterworth at Q 0.71; the Q scales
 *              the sharpest section).
 *   limiter    look-ahead peak limiter: drive, ceiling, release, program
 *              dependent auto release.  The audio is always delayed by the
 *              longest look-ahead, so the reported latency never changes;
 *              the look-ahead only moves where the gain computer reads.  The
 *              output never exceeds the ceiling.
 *   multiband  three bands (Linkwitz-Riley 24 dB/oct splits, adjustable; the
 *              bands add up flat), each compressed by its own level (self
 *              keyed): threshold, ratio, attack, release, gain, on; peak or
 *              RMS detector, soft knee, amount, output, band solo.
 *   compressor a standard compressor, fully wet by default: threshold,
 *              ratio, knee, attack, release, make-up; its mix (dry / wet,
 *              aligned) blends the input back in for parallel compression
 *              (the hardware's parallel bus, whose two sends became it).
 *   glue       the circuit model of a VCA bus compressor (feedback detector,
 *              RC timing network with auto release "A", gain cell colour),
 *              with range, dry / wet, a side-chain high pass and soft clip.
 *
 * On a stereo strip the detectors of the dynamics devices are linked (one
 * gain for both channels); the filters run per channel.
 * The last two replicate the 32bit FX rack's mono paths on each channel:
 * DelayVerb blends a wet-only comb with a hall fed by the input; Resonator
 * is a short wet-only comb. Neither provides a dry tap or needs alignment.
 *
 * External side-chain: "multiband", "compressor" and "glue" can listen
 * to a key instead of to their input (process_keyed in bm_insert.h,
 * bm_fx_sidechain below): the kick can duck a track, bus or the master.
 *
 * Using a device (bm_insert.h has the threads of each call):
 *
 *   bm_processor *p = bm_fx_create("limiter");     control: defaults set
 *   p->vt->prepare(p, &(bm_proc_setup){48000, 256, 2});
 *   p->vt->set_param(p, i, v);                     any number, any time
 *   p->vt->reset(p);                               ramps land on the values
 *   ... process() on the RT thread ...
 *   p->vt->destroy(p);                             control
 *
 * Parameters are numbered by their place in bm_fx_desc.params.  set_param
 * clamps a value into [min, max] and rounds a "bool" or "enum" to a whole
 * number; NaN and indexes past n_params are ignored.  A change takes effect
 * on the next 32-frame control tick for mastering devices (20 ms ramps of
 * gains, frequencies, thresholds; switches and slopes cross-fade). Their
 * prepare() and reset() start ramps at their targets. The rack uses its own
 * per-sample glides and restarts at the full delay capacity after reset. A
 * processor's output depends only on its input, its parameter changes and
 * the frames they were made at, never on how the frames are cut into blocks
 * (bit for bit), which is what the offline render needs.  process() takes
 * 1 or 2 channels and any number of frames; nothing on the RT thread
 * allocates, locks or calls the system.
 */
#ifndef BREADMIX_BM_FX_H
#define BREADMIX_BM_FX_H

#include "bm_insert.h"

#ifdef __cplusplus
extern "C" {
#endif

/* No device has more parameters than this. */
#define BM_FX_MAX_PARAMS 32

/*
 * One parameter.  Strings are never NULL ("" when there is none).
 *   kind     "lin"  continuous, linear;  "log" continuous, shown and moved
 *            on a logarithmic scale (min > 0);  "bool" 0 or 1;
 *            "enum" 0 .. max, the names in options
 *   options  for "enum": the names of the values, comma-separated, in order
 *            ("12 dB/oct,24 dB/oct,48 dB/oct"); "" otherwise
 *   unit     "dB", "Hz", "ms", "s", "%", ":1", "Q", or ""
 *   step     a useful increment for a control; 0 = continuous
 */
typedef struct bm_fx_param_desc {
    const char *id, *label, *unit, *kind, *options;
    float min, max, def, step;
} bm_fx_param_desc;

/* One device: its stable type name (stored in sessions) and parameters. */
typedef struct bm_fx_desc {
    const char *type, *label;
    unsigned n_params;
    const bm_fx_param_desc *params;
} bm_fx_desc;

/* One statically linked FX module, owned by its implementation. The factory
 * borrows the immutable module (which must outlive its processors) and returns
 * an unprepared instance using vt. The host derives capabilities from vt. */
typedef struct bm_fx_module bm_fx_module;
struct bm_fx_module {
    bm_fx_desc desc;
    const bm_processor_vtbl *vt;
    bm_processor *(*create)(const bm_fx_module *module);
};

/* Control. Like bm_fx_create, but also works with an unregistered module. */
bm_processor *bm_fx_instantiate(const bm_fx_module *module);

/* Number of built-in devices. */
unsigned bm_fx_count(void);

/* Device i (0 .. bm_fx_count() - 1) in chooser order; NULL past the end. */
const bm_fx_desc *bm_fx_at(unsigned i);

/* The device of this type name; NULL for an unknown name or NULL. */
const bm_fx_desc *bm_fx_find(const char *type);

/*
 * True when the device's detector can listen to an external side-chain:
 * its processors have process_keyed (bm_insert.h).  "multiband", "compressor" and
 * "glue". Multiband splits the trimmed key at the program crossovers. Keyed, the detector reads the key instead of the input (a
 * stereo key linked as a stereo input is, a mono key alone); the audio,
 * and everything else of the device (the glue's side-chain high pass
 * included, which then filters the key), stay as they are.  False for
 * NULL and for a descriptor not of the registry.
 */
bool bm_fx_sidechain(const bm_fx_desc *desc);

/*
 * Control.  A new processor of this type with every parameter at its
 * default, not prepared yet (its process() leaves the audio as it is until
 * prepare succeeds).  NULL for an unknown type or no memory.  prepare()
 * returns BM_ERR_INVALID for a rate outside 8000 .. 768000 Hz or channels
 * outside 1 .. 2, BM_ERR_NOMEM when it cannot allocate; it may be called
 * again (control thread, processor not on the RT thread) for another rate.
 * destroy() takes a processor in any state, prepared or not.
 */
bm_processor *bm_fx_create(const char *type);

#ifdef __cplusplus
}
#endif

#endif /* BREADMIX_BM_FX_H */
