/*
 * main.c - breadmixd, the BreadMix daemon.
 *
 * GLUE (phase 1; phase h owns it afterwards).
 *
 * Starts an audio backend, the controller and the web server, then runs
 * until asked to stop or, with --duration, until that much audio has gone
 * through.  With the dummy backend this is the soak-test driver:
 *
 *     breadmixd --backend dummy --mode fast --duration 28800 --tracks 16
 *
 * runs eight hours of 16-track session as fast as the machine allows and
 * exits 0 only if every frame went through and nothing was dropped.
 */
#include "breadmix/bm_app.h"
#include "breadmix/bm_audio_dummy.h"
#include "breadmix/bm_platform.h"
#include "breadmix/bm_server.h"
#include "breadmix/bm_util.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct options {
    const char *backend;
    const char *mode;
    const char *signal;
    const char *web_root;
    const char *sessions_root;
    const char *device;        /* clock master; NULL = the backend's default */
    const char *extra[BM_MAX_DEVICES - 1];   /* further input cards */
    unsigned    n_extra;
    bool        list_devices;
    double      duration;      /* seconds of audio; 0 = until stopped */
    unsigned    tracks;
    unsigned    inputs;        /* dummy backend; 0 = as many as tracks, 8 without */
    unsigned    cards;         /* dummy backend: how many cards it pretends to have */
    unsigned    rate;
    unsigned    block;
    unsigned    port;
    const char *bind_ip;       /* the address to listen on */
    const char *midi_file;     /* dummy backend: bytes appended to it are MIDI input */
    bool        server;
    bool        print_ready;
    bool        exercise;
    bool        verbose;
    bool        quiet;
} options;

static void usage(FILE *f)
{
    fprintf(f,
        "breadmixd " BM_VERSION_STRING " - multi-track recorder and live mixer\n"
        "\n"
        "usage: breadmixd [options]\n"
        "\n"
        "  --backend NAME     dummy | %s                      (default: dummy)\n"
        "  --mode MODE        dummy backend: realtime | fast     (default: realtime)\n"
        "  --list-devices     print the backend's audio devices and exit\n"
        "  --device ID        clock master, drives the outputs   (default: the backend's)\n"
        "  --extra ID         a further input card, on its own clock; may be repeated\n"
        "  --duration SECS    stop after this much audio; 0 = run until Ctrl-C  (default: 0)\n"
        "  --tracks N         tracks to start with, 0..%d        (default: 0)\n"
        "  --inputs N         dummy backend: input channels      (default: one per track, 8 without tracks)\n"
        "  --cards N          dummy backend: cards dummy:0 .. dummy:N-1, each with those inputs\n"
        "  --signal NAME      dummy backend: sine | counter | noise | impulse | silence\n"
        "  --rate HZ          sample rate                        (default: %u)\n"
        "  --block FRAMES     frames per block                   (default: %u)\n"
        "  --port N           HTTP / WebSocket port              (default: %u)\n"
        "  --bind IP          address to listen on; 0.0.0.0 = every one, so that other\n"
        "                     machines can open the page, WITHOUT a password  (default: 127.0.0.1)\n"
        "  --no-server        do not start the web server\n"
        "  --print-ready      write ready PORT to stdout once the web server is listening\n"
        "  --web DIR          directory with the web UI          (default: web)\n"
        "  --sessions DIR     where sessions are kept            (default: the folder chosen\n"
        "                     in the page, else ~/BreadMix)\n"
        "  --exercise         keep moving faders while running (soak tests)\n"
        "  --midi-file FILE   dummy backend: bytes appended to FILE arrive as MIDI input\n"
        "                     on port dummy-midi:0 (tests drive learn and controllers so)\n"
        "  --verbose          a status line every second\n"
        "  --quiet            errors only\n"
        "  --help, --version\n",
        bm_audio_backend_native_name(), BM_MAX_TRACKS, BM_DEFAULT_SAMPLE_RATE,
        BM_DEFAULT_BLOCK_FRAMES, BM_DEFAULT_PORT);
}

static bool parse_unsigned(const char *s, unsigned max, unsigned *out)
{
    char *end = NULL;
    errno = 0;
    unsigned long v = strtoul(s, &end, 10);
    if (errno || end == s || *end != '\0' || v > max) return false;
    *out = (unsigned)v;
    return true;
}

static bool parse_seconds(const char *s, double *out)
{
    char *end = NULL;
    errno = 0;
    double v = strtod(s, &end);
    if (errno || end == s || *end != '\0' || !(v >= 0.0) || v > 1e7) return false;
    *out = v;
    return true;
}

/* Returns 0 to go on, 1 to exit with success (help), 2 for a usage error. */
static int parse_args(int argc, char **argv, options *o)
{
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        const char *val = i + 1 < argc ? argv[i + 1] : NULL;
        bool ok = true, took = false;

        if (!strcmp(a, "--help") || !strcmp(a, "-h")) { usage(stdout); return 1; }
        else if (!strcmp(a, "--version")) { puts("breadmixd " BM_VERSION_STRING); return 1; }
        else if (!strcmp(a, "--no-server")) o->server = false;
        else if (!strcmp(a, "--print-ready")) o->print_ready = true;
        else if (!strcmp(a, "--exercise")) o->exercise = true;
        else if (!strcmp(a, "--verbose")) o->verbose = true;
        else if (!strcmp(a, "--quiet")) o->quiet = true;
        else if (!strcmp(a, "--list-devices")) o->list_devices = true;
        else if (!val) ok = false;
        else if (!strcmp(a, "--backend")) { o->backend = val; took = true; }
        else if (!strcmp(a, "--mode")) { o->mode = val; took = true; }
        else if (!strcmp(a, "--signal")) { o->signal = val; took = true; }
        else if (!strcmp(a, "--web")) { o->web_root = val; took = true; }
        else if (!strcmp(a, "--sessions")) { o->sessions_root = val; took = true; }
        else if (!strcmp(a, "--device")) { o->device = val; took = true; }
        else if (!strcmp(a, "--extra")) {
            ok = o->n_extra < BM_MAX_DEVICES - 1;
            if (ok) o->extra[o->n_extra++] = val;
            took = true;
        }
        else if (!strcmp(a, "--duration")) { ok = parse_seconds(val, &o->duration); took = true; }
        else if (!strcmp(a, "--tracks")) { ok = parse_unsigned(val, BM_MAX_TRACKS, &o->tracks); took = true; }
        else if (!strcmp(a, "--midi-file")) { o->midi_file = val; took = true; }
        else if (!strcmp(a, "--inputs")) { ok = parse_unsigned(val, BM_MAX_INPUTS, &o->inputs); took = true; }
        else if (!strcmp(a, "--cards")) { ok = parse_unsigned(val, BM_MAX_DEVICES, &o->cards) && o->cards > 0; took = true; }
        else if (!strcmp(a, "--rate")) { ok = parse_unsigned(val, 768000, &o->rate); took = true; }
        else if (!strcmp(a, "--block")) { ok = parse_unsigned(val, BM_MAX_BLOCK, &o->block); took = true; }
        else if (!strcmp(a, "--bind")) { o->bind_ip = val; took = true; }
        else if (!strcmp(a, "--port")) { ok = parse_unsigned(val, 65535, &o->port); took = true; }
        else ok = false;

        if (!ok) {
            fprintf(stderr, "breadmixd: bad or incomplete option: %s\n\n", a);
            usage(stderr);
            return 2;
        }
        if (took) i++;
    }
    return 0;
}

static bool parse_signal(const char *name, bm_dummy_signal *out)
{
    static const struct { const char *name; bm_dummy_signal sig; } table[] = {
        { "sine", BM_DUMMY_SIG_SINE },       { "counter", BM_DUMMY_SIG_COUNTER },
        { "noise", BM_DUMMY_SIG_NOISE },     { "impulse", BM_DUMMY_SIG_IMPULSE },
        { "silence", BM_DUMMY_SIG_SILENCE },
    };
    for (size_t i = 0; i < BM_ARRAY_LEN(table); i++)
        if (!strcmp(name, table[i].name)) {
            *out = table[i].sig;
            return true;
        }
    return false;
}

static const char *transport_name(uint32_t state)
{
    return state == BM_TRANSPORT_RECORDING ? "recording"
         : state == BM_TRANSPORT_PLAYING   ? "playing" : "stopped";
}

/* Fast mode: the stream goes only as fast as the disk takes a recording
 * (bm_audio_dummy.h, `throttle`).  Called on the backend's thread between
 * blocks; looks at the recorder every so often.  Without a lock: bm_app
 * holds its own while it stops the stream and waits for this thread. */
typedef struct pace {
    bm_app  *app;
    uint32_t calls;
    bool     full;
} pace;

static bool pace_throttle(void *user)
{
    pace *p = user;
    if (!p->app) return true;
    if (!p->full && p->calls++ % 16u) return true;
    p->full = bm_app_stream_record_fill(p->app) > 0.5f;
    return !p->full;
}

/* Where the page is. */
static void log_addresses(const char *bind_ip, unsigned port)
{
    const bool every = !strcmp(bind_ip, "0.0.0.0");
    const bool local = !strcmp(bind_ip, "127.0.0.1");
    bm_log(BM_LOG_INFO, "web UI: http://%s:%u/", every || local ? "localhost" : bind_ip, port);
    if (local) return;
    if (every) {
        char ip[8][16];
        int n = bm_net_addresses(ip, (int)BM_ARRAY_LEN(ip));
        for (int i = 0; i < n; i++)
            bm_log(BM_LOG_INFO, "from other machines: http://%s:%u/", ip[i], port);
    }
    bm_log(BM_LOG_WARN, "the page is open to the network without a password: anyone there can "
           "control BreadMix");
}

int main(int argc, char **argv)
{
    options o;
    memset(&o, 0, sizeof o);
    o.backend = "dummy";
    o.mode = "realtime";
    o.signal = "sine";
    o.web_root = "web";
    o.rate = BM_DEFAULT_SAMPLE_RATE;
    o.block = BM_DEFAULT_BLOCK_FRAMES;
    o.port = BM_DEFAULT_PORT;
    o.bind_ip = "127.0.0.1";
    o.server = true;

    int pa = parse_args(argc, argv, &o);
    if (pa != 0) return pa == 1 ? 0 : 2;

    const bool dummy = strcmp(o.backend, "dummy") == 0;
    const bool fast = strcmp(o.mode, "fast") == 0;
    bm_dummy_signal signal = BM_DUMMY_SIG_SINE;
    if ((!fast && strcmp(o.mode, "realtime") != 0) || !parse_signal(o.signal, &signal) ||
        o.rate == 0 || o.block == 0) {
        fprintf(stderr, "breadmixd: bad --mode, --signal, --rate or --block\n");
        return 2;
    }
    if (fast && !dummy) {
        fprintf(stderr, "breadmixd: --mode fast needs --backend dummy\n");
        return 2;
    }
    if (fast && o.duration <= 0.0) {
        fprintf(stderr, "breadmixd: --mode fast needs --duration\n");
        return 2;
    }

    bm_log_set_level(o.quiet ? BM_LOG_ERROR : o.verbose ? BM_LOG_DEBUG : BM_LOG_INFO);
    bm_platform_init();
    bm_platform_install_stop_handler();
    /* Where the system allows it, nothing of this process is ever paged
     * out or mapped late.  Where it does not, every buffer of the audio
     * thread has been touched before the stream starts all the same. */
    if (!fast && bm_mem_lock_all() == BM_OK) bm_log(BM_LOG_DEBUG, "memory locked");

    /* ---- the audio backend ---- */
    const uint64_t want_frames = (uint64_t)(o.duration * (double)o.rate + 0.5);
    const uint64_t total_frames = (want_frames + o.block - 1) / o.block * o.block;

    bm_audio_backend *audio;
    static pace pacer;
    if (dummy) {
        bm_dummy_options d;
        memset(&d, 0, sizeof d);
        d.pace = fast ? BM_DUMMY_PACE_FAST : BM_DUMMY_PACE_REALTIME;
        d.signal = signal;
        d.n_devices = o.cards ? o.cards : 1;
        for (unsigned i = 0; i < d.n_devices; i++)
            d.in_channels[i] = (uint16_t)(o.inputs ? o.inputs : (o.tracks ? o.tracks : 8));
        d.total_frames = total_frames;
        d.throttle = pace_throttle;
        d.throttle_user = &pacer;
        audio = bm_audio_dummy_create(&d);
    } else {
        audio = bm_audio_backend_create(o.backend);
    }
    if (!audio) {
        bm_log(BM_LOG_ERROR, "audio backend \"%s\" is not available in this build", o.backend);
        return 1;
    }
    /* The registry pairs each audio backend name with its MIDI backend. */
    bm_midi_backend *midi = bm_midi_backend_create(o.backend);
    if (o.midi_file && (!dummy || bm_midi_dummy_follow(midi, o.midi_file) != BM_OK)) {
        bm_log(BM_LOG_ERROR, "--midi-file needs --backend dummy and a file that can be read");
        return 1;
    }

    /* ---- the controller ---- */
    /* The sessions folder chosen in the page; --sessions wins over it. */
    char root_file[BM_PATH_LEN] = "", config[BM_PATH_LEN] = "", home[BM_PATH_LEN];
    const char *xdg = getenv("XDG_CONFIG_HOME");
    if (xdg && xdg[0] == '/') bm_strlcpy(config, xdg, sizeof config);
    else if (bm_fs_home(home, sizeof home) != BM_OK ||
             !bm_path_join(config, sizeof config, home, ".config"))
        config[0] = '\0';
    if (config[0] && !bm_path_join(root_file, sizeof root_file, config, "breadmix/sessions-root"))
        root_file[0] = '\0';
    bm_app_config app_cfg = { audio, midi, o.sessions_root, root_file[0] ? root_file : NULL };
    bm_app *app = bm_app_create(&app_cfg);
    if (!app) {
        bm_log(BM_LOG_ERROR, "out of memory");
        return 1;
    }
    pacer.app = app;
    int exit_code = 0;
    bm_server *server = NULL;
    uint32_t track_ids[BM_MAX_TRACKS];
    unsigned n_tracks = 0;

    bm_model *model = malloc(sizeof *model);
    enum { MAX_LISTED = 64 };   /* a laptop alone has nine HDMI outputs */
    static bm_audio_device_info dev[MAX_LISTED];
    /* Interactive server launch without explicit audio options selects no
     * audio cards until a project is opened or the user picks cards. */
    const bool select_cards = o.device != NULL || o.n_extra > 0 || o.tracks > 0 ||
                              total_frames > 0 || !o.server;
    int n_dev = 0;
    if (o.list_devices || select_cards) {
        n_dev = bm_app_list_audio_devices(app, dev, MAX_LISTED);
        if (n_dev > MAX_LISTED) n_dev = MAX_LISTED;
    }
    if (o.list_devices) {
        for (int i = 0; i < n_dev; i++)
            printf("%-24s %2u in %2u out  %s%s%s\n", dev[i].id, (unsigned)dev[i].in_channels,
                   (unsigned)dev[i].out_channels, dev[i].name,
                   (dev[i].flags & BM_AUDIO_DEV_DEFAULT) ? "  [default]" : "",
                   (dev[i].flags & BM_AUDIO_DEV_BUSY) ? "  [busy]" : "");
        goto done;
    }
    if (!model) {
        bm_log(BM_LOG_ERROR, "out of memory");
        exit_code = 1;
        goto done;
    }
    if (select_cards && n_dev < 1) {
        bm_log(BM_LOG_ERROR, "no audio device found by the \"%s\" backend", o.backend);
        exit_code = 1;
        goto done;
    }
    bm_app_get_model(app, model);
    bm_settings settings = model->settings;
    settings.sample_rate = o.rate;
    settings.block_frames = o.block;

    /* The devices of this run when explicitly requested: the master (as asked
     * for, else the one the backend suggests, else the first), then extras. */
    const bm_audio_device_info *used[BM_MAX_DEVICES];
    unsigned n_used = 0, total_in = 0;
    if (select_cards) {
        for (int i = 0; i < n_dev && n_used == 0; i++)
            if (o.device ? !strcmp(dev[i].id, o.device)
                         : (dev[i].flags & BM_AUDIO_DEV_DEFAULT) != 0)
                used[n_used++] = &dev[i];
        if (n_used == 0 && !o.device) used[n_used++] = &dev[0];
        settings.n_devices = 0;
        memset(settings.devices, 0, sizeof settings.devices);
        settings.clock_master[0] = '\0';
        const char *master_id = o.device ? o.device : (n_used > 0 ? used[0]->id : NULL);
        if (master_id) {
            bm_strlcpy(settings.devices[0].id, master_id, sizeof settings.devices[0].id);
            if (n_used > 0) bm_strlcpy(settings.devices[0].name, used[0]->name, sizeof settings.devices[0].name);
            bm_strlcpy(settings.clock_master, master_id, sizeof settings.clock_master);
            settings.n_devices = 1;
        }
        for (unsigned k = 0; k < o.n_extra && settings.n_devices < BM_MAX_DEVICES; k++) {
            bm_device_model *dm = &settings.devices[settings.n_devices++];
            memset(dm, 0, sizeof *dm);
            bm_strlcpy(dm->id, o.extra[k], sizeof dm->id);
            for (int i = 0; i < n_dev; i++)
                if (!strcmp(dev[i].id, o.extra[k])) {
                    bm_strlcpy(dm->name, dev[i].name, sizeof dm->name);
                    if (n_used < BM_MAX_DEVICES) used[n_used++] = &dev[i];
                    break;
                }
        }
        for (unsigned k = 0; k < n_used; k++) total_in += used[k]->in_channels;
    }
    int rc = bm_app_set_settings(app, &settings);

    /* None unless --tracks asks for them; then mono, one per input, master's
     * first, wrapping around. */
    for (unsigned i = 0; rc == BM_OK && i < o.tracks; i++) {
        bm_input_ref in;
        memset(&in, 0, sizeof in);
        unsigned ch = total_in ? i % total_in : 0;
        for (unsigned k = 0; k < n_used && total_in; k++) {
            if (ch < used[k]->in_channels) {
                bm_strlcpy(in.device, used[k]->id, sizeof in.device);
                in.channel = (uint16_t)ch;
                break;
            }
            ch -= used[k]->in_channels;
        }
        rc = bm_app_track_add(app, NULL, 1, &in, &track_ids[n_tracks]);
        if (rc == BM_OK) n_tracks++;
    }
    if (rc == BM_OK) rc = bm_app_engine_start(app);
    bm_audio_stream_info info;
    bm_app_get_stream_info(app, &info);
    if (rc == BM_OK) {
        if (info.n_devices == 0)
            bm_log(BM_LOG_INFO, "%s backend, %s: %u Hz, block %u, no audio cards selected",
                   o.backend, dummy ? o.mode : "realtime", (unsigned)info.sample_rate,
                   (unsigned)info.block_frames);
        else
            bm_log(BM_LOG_INFO, "%s backend, %s: %u Hz, block %u, %u in, %u out, %u tracks",
                   o.backend, dummy ? o.mode : "realtime", (unsigned)info.sample_rate,
                   (unsigned)info.block_frames, (unsigned)info.n_in, (unsigned)info.n_out,
                   n_tracks);
    } else if (o.server && total_frames == 0) {
        /* The sound card is held by another program, or is not the one
         * that was meant: the page is where that is seen and put right
         * (side panel, Audio: choose the card, Start). */
        bm_log(BM_LOG_WARN, "the audio engine is not running: %s; choose the sound card in "
               "the page's side panel (Audio) and start it there", bm_strerror(rc));
        info.sample_rate = o.rate;
    } else {
        bm_log(BM_LOG_ERROR, "cannot start the audio engine: %s", bm_strerror(rc));
        exit_code = 1;
        goto done;
    }

    /* ---- the web server ---- */
    if (o.server) {
        bm_server_config sc;
        memset(&sc, 0, sizeof sc);
        sc.app = app;
        sc.port = (uint16_t)o.port;
        sc.bind_ip = o.bind_ip;
        sc.web_root = o.web_root;
        server = bm_server_create(&sc);
        rc = server ? bm_server_start(server) : BM_ERR_NOMEM;
        if (rc == BM_OK) {
            unsigned port = bm_server_port(server);
            log_addresses(o.bind_ip, port);
            if (o.print_ready) {
                printf("ready %u\n", port);
                fflush(stdout);
            }
        } else {
            bm_log(BM_LOG_ERROR, "cannot start the web server on %s port %u: %s", o.bind_ip,
                   o.port, bm_strerror(rc));
            exit_code = 1;
            goto done;
        }
    }

    /* ---- run ---- */
    const uint64_t t_start = bm_time_ns();
    uint64_t t_report = t_start;
    uint64_t tick = 0;
    bm_app_event events[32];
    bm_meter_snapshot snap;
    bm_status st;

    for (;;) {
        if (bm_platform_stop_requested()) break;
        if (total_frames && dummy && bm_audio_dummy_finished(audio)) break;
        if (total_frames && !dummy) {
            bm_app_get_status(app, &st);
            if (st.engine.frames >= total_frames) break;
        }

        /* Events and meters have ONE consumer: the server's thread, or,
         * without a server, this loop, which keeps the queues flowing. */
        if (!server) {
            while (bm_app_poll(app, events, (int)BM_ARRAY_LEN(events)) > 0) {
            }
            while (bm_app_read_meters(app, &snap)) {
            }
        }

        if (o.exercise && n_tracks) {
            /* A fader, a send and a mute on a different track every tick. */
            uint32_t id = track_ids[tick % n_tracks];
            float db = -(float)(tick % 480) / 10.0f;
            bm_app_set_param(app, BM_STRIP_TRACK, id, BM_PARAM_GAIN, 0, db, BM_ORIGIN_UI, 0);
            bm_app_set_param(app, BM_STRIP_TRACK, id, BM_PARAM_SEND, model->buses[0].id,
                             db - 6.0f, BM_ORIGIN_MIDI, 0);
            bm_app_set_param(app, BM_STRIP_TRACK, id, BM_PARAM_MUTE, 0,
                             (float)((tick / n_tracks) & 1u), BM_ORIGIN_UI, 0);
        }
        tick++;

        uint64_t now = bm_time_ns();
        if (o.verbose && now - t_report >= 1000000000ull) {
            t_report = now;
            bm_app_get_status(app, &st);
            bm_log(BM_LOG_DEBUG, "%.1f s of audio, %s, xruns %llu, load %.1f %% (peak %.1f %%)",
                   (double)st.engine.frames / (double)info.sample_rate,
                   transport_name(st.engine.transport_state),
                   (unsigned long long)st.audio.xruns, 100.0 * (double)st.engine.load,
                   100.0 * (double)st.engine.load_peak);
            for (uint32_t k = 1; k < st.audio.n_devices; k++)
                bm_log(BM_LOG_DEBUG, "  %s: %s, drift %+.1f ppm, buffer %u frames, resyncs %llu",
                       info.device_ids[k], st.audio.dev[k].present ? "present" : "ABSENT",
                       st.audio.dev[k].drift_ppm, (unsigned)st.audio.dev[k].buffer_frames,
                       (unsigned long long)st.audio.dev[k].resyncs);
        }
        bm_sleep_ns(fast ? 1000 * 1000 : 10 * 1000 * 1000);
    }

    /* ---- report ---- */
    bm_app_get_status(app, &st);
    const double wall = (double)(bm_time_ns() - t_start) / 1e9;
    const double audio_s = (double)st.engine.frames / (double)info.sample_rate;
    bm_log(BM_LOG_INFO,
           "ran %.1f s of audio in %.2f s (%.0fx real time): %llu frames, %llu blocks, "
           "xruns %llu, commands dropped %llu, events dropped %llu, audio thread %s",
           audio_s, wall, wall > 0.0 ? audio_s / wall : 0.0,
           (unsigned long long)st.engine.frames, (unsigned long long)st.engine.blocks,
           (unsigned long long)st.audio.xruns, (unsigned long long)st.engine.ctl_dropped,
           (unsigned long long)st.engine.evt_dropped,
           st.realtime ? "realtime" : "normal priority");

    if (total_frames && !bm_platform_stop_requested()) {
        if (st.engine.frames < total_frames) {
            bm_log(BM_LOG_ERROR, "expected %llu frames, the engine processed %llu",
                   (unsigned long long)total_frames, (unsigned long long)st.engine.frames);
            exit_code = 1;
        }
        if (dummy && st.engine.frames != st.audio.frames) {
            bm_log(BM_LOG_ERROR, "backend delivered %llu frames, the engine processed %llu",
                   (unsigned long long)st.audio.frames, (unsigned long long)st.engine.frames);
            exit_code = 1;
        }
    }
    if (st.engine.ctl_dropped || st.engine.evt_dropped) {
        bm_log(BM_LOG_ERROR, "queues overflowed during the run");
        exit_code = 1;
    }
    if (st.engine.rec_dropped_blocks) {
        /* The engine counts every block the recorder did not take: those a
         * full ring refused, and those between the moment the recorder gave
         * a take up (the disk full, a write error; the page was told) and
         * the transport's stop.  A run with a server that ended a take that
         * way has not failed; a timed run has nothing else to explain it. */
        bm_log(total_frames ? BM_LOG_ERROR : BM_LOG_WARN,
               "%llu blocks were not recorded: the disk was too slow, or a take was ended by an error",
               (unsigned long long)st.engine.rec_dropped_blocks);
        if (total_frames) exit_code = 1;
    }
    if (fast && st.audio.xruns) {
        bm_log(BM_LOG_ERROR, "xruns in fast mode");
        exit_code = 1;
    }

done:
    bm_server_destroy(server);
    bm_app_destroy(app);
    if (midi) midi->vt->destroy(midi);
    audio->vt->destroy(audio);
    free(model);
    return exit_code;
}
