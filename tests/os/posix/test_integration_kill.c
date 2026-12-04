/*
 * test_integration_kill.c - breadmixd killed while it records, and a disk
 * that fills up under it.  The daemon is the binary, started as a process
 * (dummy sound card at a sound card's pace, counter signal, 16 tracks, a
 * dummy MIDI controller that moves four learned controls all the time) and
 * driven over its WebSocket like a page drives it.
 *
 *   kill -9   at a random moment of a take: in the middle, while the take
 *             is being started, while it is being closed.  The next daemon
 *             opens the session, which repairs the take.  Then every track
 *             file must be valid, all of the same length, the samples
 *             those of one and the same stretch of the input in every
 *             track (the counter signal says which frame a sample is), not
 *             more missing at the end than the flush interval of 2 s (and
 *             what one round of syncs takes); the automation log must be
 *             usable up to there; the take must play; and what was learned
 *             before the first take must still be bound (the session saves
 *             itself when a take starts).
 *             4 kills in `make test`, 40 with BM_TEST_LONG=1 (BM_KILLS=n).
 *
 *   disk      with BM_TEST_SMALLFS=<a file system of about 76 MiB> (make
 *             test-long mounts one where the kernel allows it): a take
 *             runs until the recorder ends it because the disk is nearly
 *             full; then the disk is filled to the last byte under another
 *             take.  Both times the take ends by itself, is said to have,
 *             and is complete up to where it ends.
 *
 * The binary is the one built next to this test, or $BM_DAEMON.
 */
#define _DEFAULT_SOURCE

#include "bm_test.h"
#include "bm_test_util.h"
#include "bm_test_ws.h"
#include "test_recorder_util.h"

#include <fcntl.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define RATE 48000u

static char g_daemon[1024];
static pid_t g_running;         /* the daemon that runs now: a test that gives up must not leave it */

static void kill_running(void)
{
    if (g_running > 0) {
        kill(g_running, SIGKILL);
        waitpid(g_running, NULL, 0);
        g_running = 0;
    }
}

typedef struct daemon_proc {
    pid_t    pid;
    uint16_t port;
    char     log[700];
} daemon_proc;

static bool start(daemon_proc *d, const char *dir, const char *sessions, const char *cable, const char *tracks)
{
    memset(d, 0, sizeof *d);
    bm_platform_init();
    if (!bm_path_join(d->log, sizeof d->log, dir, "daemon.log")) return false;
    kill_running();
    unlink(d->log);             /* not the port of the daemon before */
    d->pid = fork();
    if (d->pid < 0) return false;
    g_running = d->pid;
    if (d->pid == 0) {
        int fd = open(d->log, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        dup2(fd, 1);
        dup2(fd, 2);
        close(fd);
        execl(g_daemon, g_daemon, "--backend", "dummy", "--mode", "realtime", "--signal", "counter", "--port", "0",
              "--tracks", tracks, "--web", dir, "--sessions", sessions, "--midi-file", cable, (char *)NULL);
        _exit(127);
    }
    for (int i = 0; i < 1000; i++) {
        char *text = NULL;
        unsigned port = 0;
        if (bm_fs_read_all(d->log, &text, NULL, 1 << 20) == BM_OK) {
            const char *at = strstr(text, "http://localhost:");
            if (at && strchr(at, '\n')) port = (unsigned)atoi(at + 17);
        }
        free(text);
        if (port) {
            d->port = (uint16_t)port;
            return true;
        }
        if (waitpid(d->pid, NULL, WNOHANG) == d->pid) {
            d->pid = 0;
            break;
        }
        usleep(10000);
    }
    fprintf(stderr, "    %s did not start\n", g_daemon);
    return false;
}

static void kill_9(daemon_proc *d)
{
    kill(d->pid, SIGKILL);
    waitpid(d->pid, NULL, 0);
    d->pid = 0;
    g_running = 0;
}

/* SIGTERM; true when it ended with status 0. */
static bool stop(daemon_proc *d)
{
    int status = -1;
    if (d->pid <= 0) return false;
    kill(d->pid, SIGTERM);
    for (int i = 0; i < 1000 && waitpid(d->pid, &status, WNOHANG) == 0; i++) usleep(10000);
    if (!WIFEXITED(status)) {
        kill(d->pid, SIGKILL);
        waitpid(d->pid, NULL, 0);
    }
    d->pid = 0;
    g_running = 0;
    const bool ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
    char *text = NULL;
    if (!ok && bm_fs_read_all(d->log, &text, NULL, 1 << 20) == BM_OK)
        fprintf(stderr, "---- the daemon's output:\n%s----\n", text);
    free(text);
    return ok;
}

static uint32_t rnd(void)
{
    static uint32_t s = 0;
    if (!s) s = (uint32_t)bm_time_ns() | 1u;
    s ^= s << 13;
    s ^= s >> 17;
    s ^= s << 5;
    return s;
}

/* ---- the controller: bytes appended to the daemon's --midi-file -------------- */

static bool cc(const char *cable, uint8_t n, uint8_t v)
{
    const uint8_t b[3] = { 0xB0, n, v };
    int fd = open(cable, O_WRONLY | O_APPEND | O_CREAT, 0644);
    if (fd < 0) return false;
    const bool ok = write(fd, b, 3) == 3;
    close(fd);
    return ok;
}

/* ---- the transport position of the meter frames ------------------------------ */

/* Reads what has come; the take frame and transport state of the last meter
 * frame (PROTOCOL.md 6).  False when the connection is gone. */
static bool last_position(tc_ws *w, int wait_ms, uint64_t *frame, unsigned *state)
{
    const uint64_t end = tc_ms() + (uint64_t)wait_ms;
    bool any = false;
    for (;;) {
        const uint64_t now = tc_ms();
        const int op = tc_ws_recv(w, now < end ? (int)(end - now) : 0, true);
        if (op == 2 && w->data_len >= 32) {
            *state = w->data[2] & 3u;
            *frame = wavchk_le64(w->data + 24);
            any = true;
        }
        if (op < 0) return false;
        if (op == 0 || tc_ms() >= end) return any;
    }
}

/* ---- a take on the disk -------------------------------------------------------- */

typedef struct take_check {
    bool     there;             /* the directory exists */
    bool     marker, recovered; /* RECORDING, RECOVERED */
    uint32_t files, wrong;      /* track files; not valid, or not the samples of the others' stretch */
    uint64_t frames;            /* the common length */
    bool     equal;             /* every file has it */
    uint64_t log_records, log_bad, log_last_frame, log_key0;
    bool     log_there;
    char     what[256];
} take_check;

/* Every track file of a take: valid, of one length, and the counter signal
 * of ONE stretch of the input: the first sample of the first track says
 * which frame the take began at, and every sample of every track must
 * follow from that.  `ids`: the track ids, track t on input t. */
static void check_take(const char *session, unsigned number, const uint32_t *ids, uint32_t n_tracks, take_check *c)
{
    char dir[BM_PATH_LEN], path[BM_PATH_LEN];
    memset(c, 0, sizeof *c);
    take_path(dir, sizeof dir, session, number);
    bm_fs_info info;
    c->there = bm_fs_stat(dir, &info) == BM_OK;
    if (!c->there) return;
    c->marker = bm_path_join(path, sizeof path, dir, "RECORDING") && bm_fs_stat(path, NULL) == BM_OK;
    c->recovered = bm_path_join(path, sizeof path, dir, "RECOVERED") && bm_fs_stat(path, NULL) == BM_OK;
    c->equal = true;
    uint64_t frame0 = 0;
    for (uint32_t t = 0; t < n_tracks; t++) {
        wavchk w;
        track_path(path, sizeof path, dir, ids[t]);
        if (bm_fs_stat(path, NULL) != BM_OK) continue;
        c->files++;
        if (!wavchk_open(&w, path)) {
            if (!c->wrong) snprintf(c->what, sizeof c->what, "track %u: %s", (unsigned)t + 1, w.err);
            c->wrong++;
            continue;
        }
        if (c->files == 1) {
            c->frames = w.frames;
            uint8_t first[8];
            if (w.frames && wavchk_read_raw(&w, 0, first, 1))
                frame0 = ((uint64_t)(wavchk_sample(&w, first, 0) + 0x800000) - 1000003ull * t) & 0xFFFFFFu;
        }
        if (w.frames != c->frames) c->equal = false;
        const uint64_t frames = w.frames;
        wavchk_close(&w);
        const track_expect x = { 1, { t, 0 }, frame0, frames, NULL, 0 };
        char msg[200];
        if (verify_counter_track(path, &x, msg, sizeof msg) != 0) {
            if (!c->wrong) snprintf(c->what, sizeof c->what, "track %u: %s", (unsigned)t + 1, msg);
            c->wrong++;
        }
    }
    /* the log: SESSION_FORMAT.md 6 */
    size_t len = 0;
    if (!bm_path_join(path, sizeof path, dir, "automation.bmal")) return;
    uint8_t *log = slurp(path, &len);
    if (!log) return;
    c->log_there = true;
    if (len < 64 || memcmp(log, "BMAL", 4) != 0 || (len - 64) % 24 != 0) c->log_bad++;
    uint64_t last = 0;
    for (size_t o = 64; o + 24 <= len; o += 24) {
        const uint8_t *p = log + o;
        const uint64_t frame = wavchk_le64(p);
        float v;
        memcpy(&v, p + 16, 4);
        const bool key = p[14] & 1;
        if (!(p[14] & 0x80) || frame < last || (c->frames && frame >= c->frames) || p[12] > 2 || p[13] > 4 || !(v == v))
            c->log_bad++;
        if (key && frame == 0) c->log_key0++;
        if (!key) c->log_last_frame = frame;
        last = frame;
        c->log_records++;
    }
    free(log);
}

/* ---- kill -9 ----------------------------------------------------------------------- */

/* Messages until one with this `op`; notices on the way are counted when
 * they say that a take was repaired. */
static bm_json *wait_for(tc_ws *w, const char *op, int timeout_ms, unsigned *repaired)
{
    const uint64_t end = tc_ms() + (uint64_t)timeout_ms;
    while (tc_ms() < end) {
        bm_json *v = tc_next(w, (int)(end - tc_ms()));
        if (!v) return NULL;
        if (repaired && !strcmp(tc_op(v), "notice") && strstr(tc_str(v, "msg"), "Repaired")) ++*repaired;
        if (!strcmp(tc_op(v), op)) return v;
        bm_json_free(v);
    }
    return NULL;
}

/* Check the source and target, not just that the mapping count grew. */
static void check_kill_mapping(const bm_json *midi, unsigned k, uint32_t id)
{
    const bm_json *mappings = bm_json_get(midi, "mappings");
    const bm_json *m = NULL;
    for (size_t i = 0; i < bm_json_len(mappings); i++) {
        const bm_json *candidate = bm_json_at(mappings, i);
        if (tc_num(candidate, "cc") == 10 + k) {
            m = candidate;
            break;
        }
    }
    BM_CHECK_STR(tc_str(m, "port"), "dummy-midi:0");
    BM_CHECK_EQ_I(tc_num(m, "channel"), 0);
    BM_CHECK_STR(tc_str(m, "t"), k == 3 ? "master" : "track");
    BM_CHECK_STR(tc_str(m, "p"), k == 2 ? "send" : "gain");
    if (k != 3) BM_CHECK_EQ_U(tc_num(m, "id"), id);
    if (k == 2) BM_CHECK_EQ_U(tc_num(m, "bus"), 1);
}

BM_TEST(kill_9_of_the_daemon_while_it_records)
{
    enum { TRACKS = 16 };
    const char *env = getenv("BM_KILLS");
    const int kills = env && *env ? atoi(env) : (getenv("BM_TEST_LONG") && atoi(getenv("BM_TEST_LONG")) ? 40 : 4);
    char dir[BM_PATH_LEN], sessions[BM_PATH_LEN], session[BM_PATH_LEN], cable[BM_PATH_LEN], msg[2 * BM_PATH_LEN];
    BM_REQUIRE(bm_test_tmpdir(dir, sizeof dir, "integration-kill"));
    BM_REQUIRE(bm_path_join(sessions, sizeof sessions, dir, "sessions") &&
               bm_path_join(session, sizeof session, sessions, "kill") &&
               bm_path_join(cable, sizeof cable, dir, "midi-cable"));
    int fd = open(cable, O_WRONLY | O_CREAT | O_EXCL, 0644);
    BM_REQUIRE(fd >= 0);
    BM_REQUIRE(close(fd) == 0);

    uint32_t ids[TRACKS] = { 0 };
    unsigned takes_checked = 0, recovered_takes = 0, clean_takes = 0, empty_takes = 0, gone_takes = 0, repaired_said = 0;
    unsigned mid = 0, at_start = 0, at_stop = 0;
    uint64_t samples = 0, moves = 0;
    double loss_sum = 0, loss_worst = 0, log_gap_worst = 0;
    unsigned expect_take = 0;          /* the take the kill of the round before fell into, 0 = none */
    uint64_t expect_pos = 0;           /* where the transport was when last seen */
    int expect_kind = 0;               /* 0 middle, 1 while it started, 2 while it stopped */
    unsigned next_take = 1;

    for (int round = 0; round <= kills; round++) {
        daemon_proc d;
        BM_REQUIRE(start(&d, dir, sessions, cable, "16"));
        tc_ws *w = tc_client(d.port);
        BM_REQUIRE(w != NULL);
        if (round == 0) {
            snprintf(msg, sizeof msg, "{\"op\":\"session.new\",\"name\":\"kill\"");
        } else {
            snprintf(msg, sizeof msg, "{\"op\":\"session.open\",\"dir\":\"%s\"", session);
        }
        BM_CHECK_STR(tc_result(w, msg), "ack");
        unsigned said = 0;
        bm_json *v = wait_for(w, "takes", 15000, &said);
        BM_REQUIRE(v != NULL);
        repaired_said += said;
        const size_t n_listed = bm_json_len(tc_path(v, "takes"));
        /* nothing in the list is unfinished after the session was opened */
        for (size_t i = 0; i < n_listed; i++) {
            snprintf(msg, sizeof msg, "takes.%u.recording", (unsigned)i);
            BM_CHECK(!bm_json_bool(tc_path(v, msg), true));
        }
        bm_json_free(v);
        bm_json_free(tc_ask(w, "{\"op\":\"state.get\""));
        v = tc_wait(w, "state", 5000);
        BM_REQUIRE(v != NULL && bm_json_len(tc_path(v, "tracks")) == TRACKS);
        for (unsigned t = 0; t < TRACKS; t++) {
            snprintf(msg, sizeof msg, "tracks.%u.id", t);
            ids[t] = (uint32_t)tc_num(v, msg);
        }
        bm_json_free(v);

        if (round == 0) {
            /* Learn: the faders of tracks 1 and 2, a send, the master.
             * They are bound from here on; the file has them because the
             * session saves itself when the first take starts. */
            static const char *const target[] = { "\"t\":\"track\",\"id\":%u,\"p\":\"gain\"", "\"t\":\"track\",\"id\":%u,\"p\":\"gain\"",
                                                  "\"t\":\"track\",\"id\":%u,\"p\":\"send\",\"bus\":1", "\"t\":\"master\",\"p\":\"gain\"" };
            for (unsigned k = 0; k < 4; k++) {
                char t[160];
                snprintf(t, sizeof t, target[k], (unsigned)ids[k]);
                snprintf(msg, sizeof msg, "{\"op\":\"midi.learn\",%s", t);
                BM_CHECK_STR(tc_result(w, msg), "ack");
                v = tc_wait(w, "midi", 5000);
                BM_REQUIRE(v != NULL);
                BM_CHECK(bm_json_typeof(tc_path(v, "learn")) == BM_JSON_OBJECT);
                BM_CHECK_EQ_U(bm_json_len(tc_path(v, "mappings")), k);
                bm_json_free(v);

                /* Append once: the armed snapshot is not completion, and
                 * a retry left on the cable can bind the next target. */
                BM_REQUIRE(cc(cable, (uint8_t)(10 + k), 64));
                v = tc_wait(w, "midi", 5000);
                BM_REQUIRE(v != NULL);
                BM_CHECK(bm_json_typeof(tc_path(v, "learn")) == BM_JSON_NULL);
                BM_CHECK_EQ_U(bm_json_len(tc_path(v, "mappings")), k + 1);
                check_kill_mapping(v, k, ids[k]);
                bm_json_free(v);
            }
        } else {
            /* the mappings came back with the session, although no daemon ever ended properly */
            bm_json_free(tc_ask(w, "{\"op\":\"state.get\""));
            v = tc_wait(w, "midi", 5000);
            BM_REQUIRE(v != NULL);
            BM_CHECK_EQ_U(bm_json_len(tc_path(v, "mappings")), 4);
            for (unsigned k = 0; k < 4; k++) check_kill_mapping(v, k, ids[k]);
            bm_json_free(v);
        }

        /* ---- the take of the round before, as the repair left it ---- */
        if (expect_take) {
            take_check c;
            check_take(session, expect_take, ids, TRACKS, &c);
            takes_checked++;
            if (!c.there) {
                /* killed before the directory was made: only when the kill came with the start */
                BM_CHECK_EQ_I(expect_kind, 1);
                gone_takes++;
            } else {
                BM_CHECK(!c.marker);
                BM_CHECK_EQ_U(c.wrong, 0);
                if (c.wrong) fprintf(stderr, "    take %u: %s\n", expect_take, c.what);
                BM_CHECK(c.equal);
                BM_CHECK(c.files == TRACKS || (expect_kind == 1 && c.frames == 0));
                BM_CHECK_EQ_U(c.log_bad, 0);
                samples += c.frames * c.files;
                moves += c.log_records;
                if (c.recovered) recovered_takes++;
                else clean_takes++;
                if (c.frames == 0) {
                    empty_takes++;
                    BM_CHECK(expect_kind == 1 || expect_pos < 3 * RATE);      /* only a take that had just begun */
                } else if (expect_kind == 0) {
                    /* In the middle of a take: what is missing is what was
                     * recorded after the last sync. */
                    const double lost = ((double)expect_pos - (double)c.frames) / RATE;
                    loss_sum += lost > 0 ? lost : 0;
                    if (lost > loss_worst) loss_worst = lost;
                    BM_CHECK(lost < 2.0 + 1.0);                 /* the flush interval, and a round of syncs */
                    BM_CHECK(lost > -0.2);                      /* the position was seen up to 0.1 s before the kill */
                    BM_CHECK(c.log_there && c.log_key0 > 0);
                    /* the controller moved all the time: the log goes on almost to where the audio ends */
                    const double gap = ((double)c.frames - (double)c.log_last_frame) / RATE;
                    if (gap > log_gap_worst) log_gap_worst = gap;
                    BM_CHECK(gap < 2.0 + 1.0);
                }
                if (c.frames > RATE / 2) {
                    /* it is listed with its length, its .mid can be made, and it plays */
                    snprintf(msg, sizeof msg, "{\"op\":\"take.select\",\"take\":%u", expect_take);
                    BM_CHECK_STR(tc_result(w, msg), "ack");
                    snprintf(msg, sizeof msg, "{\"op\":\"take.export_midi\",\"take\":%u", expect_take);
                    BM_CHECK_STR(tc_result(w, msg), "ack");
                    snprintf(msg, sizeof msg, "/api/takes/%u/automation.mid", expect_take);
                    BM_CHECK_EQ_I(tc_status(d.port, "GET", msg, NULL), 200);
                    BM_CHECK_STR(tc_result(w, "{\"op\":\"transport.play\""), "ack");
                    uint64_t pos = 0;
                    unsigned state = 0;
                    bool ran = false;
                    for (int i = 0; i < 40 && !ran; i++)
                        ran = last_position(w, 100, &pos, &state) && state == 2 && pos > RATE / 10;
                    BM_CHECK(ran);
                    BM_CHECK_STR(tc_result(w, "{\"op\":\"transport.stop\""), "ack");
                    for (int i = 0; i < 40 && state != 0; i++) last_position(w, 50, &pos, &state);
                    BM_CHECK_EQ_U(state, 0);
                }
            }
        }
        if (round == kills) {
            tc_ws_free(w);
            BM_CHECK(stop(&d));
            break;
        }

        /* ---- a take, and the kill ---- */
        const int kind = round % 5 == 3 ? 1 : round % 5 == 4 ? 2 : 0;
        const uint32_t run_ms = kind == 1 ? 0 : 400 + rnd() % (kind == 2 ? 2500 : 6000);
        tc_ws_text(w, "{\"op\":\"transport.record\"}");
        uint64_t pos = 0;
        unsigned state = 0;
        const uint64_t t0 = tc_ms();
        uint8_t step = 0;
        if (kind == 1) usleep(rnd() % 60000);                   /* while the take's files are being made */
        while (tc_ms() - t0 < run_ms) {
            /* the controller, 100 moves a second on four controls */
            cc(cable, (uint8_t)(10 + step % 4), (uint8_t)(20 + (step * 7) % 100));
            step++;
            last_position(w, 10, &pos, &state);
        }
        if (kind == 2) {
            tc_ws_text(w, "{\"op\":\"transport.stop\"}");
            usleep(rnd() % 120000);                             /* while it is being closed */
        } else if (kind == 0) {
            last_position(w, 40, &pos, &state);
            BM_CHECK_EQ_U(state, 1);                            /* it was recording when last seen */
        }
        kill_9(&d);
        tc_ws_free(w);
        if (kind == 0) mid++;
        else if (kind == 1) at_start++;
        else at_stop++;
        expect_take = next_take;
        expect_pos = pos;
        expect_kind = kind;
        /* Take numbers only grow; a take that left no directory left no number either. */
        take_path(msg, sizeof msg, session, next_take);
        if (bm_fs_stat(msg, NULL) == BM_OK) next_take++;
    }

    printf("   %d kills of breadmixd (%u in the middle of a take, %u while it was started, %u while it was closed): "
           "%u takes looked at after the repair, %u repaired, %u had been closed in time, %u without audio, %u never made; "
           "every one valid, its 16 tracks equal and of one stretch of the input: %.1f million samples exact, %llu records "
           "of automation in order\n", kills, mid, at_start, at_stop, takes_checked, recovered_takes, clean_takes, empty_takes,
           gone_takes, (double)samples / 1e6, (unsigned long long)moves);
    printf("   lost at the end of a take that was killed in its middle: %.0f ms on average, %.0f ms at worst (flush "
           "interval 2000 ms); its automation ends at most %.0f ms before its audio; \"Repaired\" was said %u times\n",
           mid ? 1000.0 * loss_sum / mid : 0.0, 1000.0 * loss_worst, 1000.0 * log_gap_worst, repaired_said);
    BM_CHECK(takes_checked == (unsigned)kills);
    BM_CHECK(recovered_takes > 0);
    BM_CHECK(repaired_said >= recovered_takes);
    bm_test_rmtree(dir);
}

/* ---- a full disk -------------------------------------------------------------------- */

BM_TEST(small_disk)
{
    enum { TRACKS = 4 };
    const char *fs = getenv("BM_TEST_SMALLFS");
    if (!fs || !*fs) {
        printf("   (a disk that fills up under the daemon: skipped, needs BM_TEST_SMALLFS; make test-long sets it)\n");
        return;
    }
    char dir[BM_PATH_LEN], sessions[BM_PATH_LEN], session[BM_PATH_LEN], cable[BM_PATH_LEN], filler[BM_PATH_LEN], msg[2 * BM_PATH_LEN];
    BM_REQUIRE(bm_test_tmpdir(dir, sizeof dir, "integration-disk"));     /* the daemon's log and cable: not on the small disk */
    BM_REQUIRE(bm_path_join(sessions, sizeof sessions, fs, "sessions") &&
               bm_path_join(session, sizeof session, sessions, "full") &&
               bm_path_join(filler, sizeof filler, fs, "filler") && bm_path_join(cable, sizeof cable, dir, "midi-cable"));
    BM_REQUIRE(cc(cable, 0, 0));
    uint64_t free0 = 0;
    BM_REQUIRE(bm_fs_free_bytes(fs, &free0) == BM_OK);
    /* 4 tracks: 576 kB a second; the recorder keeps 64 MiB and ten seconds free */
    const uint64_t reserve = (64ull << 20) + 10ull * RATE * 3 * TRACKS;
    if (free0 < reserve + (3ull << 20) || free0 > reserve + (24ull << 20)) {
        printf("   SKIPPED: %s has %.1f MiB free; this test wants %.0f to %.0f\n", fs, (double)free0 / 1048576.0,
               (double)(reserve + (3ull << 20)) / 1048576.0, (double)(reserve + (24ull << 20)) / 1048576.0);
        bm_test_rmtree(dir);
        return;
    }

    daemon_proc d;
    BM_REQUIRE(start(&d, dir, sessions, cable, "4"));
    tc_ws *w = tc_client(d.port);
    BM_REQUIRE(w != NULL);
    BM_CHECK_STR(tc_result(w, "{\"op\":\"session.new\",\"name\":\"full\""), "ack");
    bm_json_free(tc_ask(w, "{\"op\":\"state.get\""));
    bm_json *v = tc_wait(w, "state", 5000);
    BM_REQUIRE(v != NULL && bm_json_len(tc_path(v, "tracks")) == TRACKS);
    uint32_t ids[TRACKS];
    for (unsigned t = 0; t < TRACKS; t++) {
        snprintf(msg, sizeof msg, "tracks.%u.id", t);
        ids[t] = (uint32_t)tc_num(v, msg);
    }
    bm_json_free(v);
    v = tc_wait(w, "status", 3000);
    const double left0 = v ? tc_num(v, "disk.seconds_left") : -1;
    bm_json_free(v);
    /* the time the page shows is the time the take will get: free space less the reserve */
    BM_CHECK_NEAR(left0, (double)(free0 - reserve) / (RATE * 3.0 * TRACKS), 2.0);

    /* ---- 1: the recorder ends the take while there is room to do it properly ---- */
    BM_CHECK_STR(tc_result(w, "{\"op\":\"transport.record\""), "ack");
    uint64_t t0 = tc_ms();
    bool said = false, stopped = false, listed = false;
    char text[200] = "";
    while (tc_ms() - t0 < (uint64_t)(left0 + 15) * 1000 && !(said && stopped && listed)) {
        v = tc_next(w, 500);
        if (!v) continue;
        if (!strcmp(tc_op(v), "notice") && strstr(tc_str(v, "msg"), "stopped early")) {
            said = !strcmp(tc_str(v, "level"), "error") && strstr(tc_str(v, "msg"), "the disk is full");
            bm_strlcpy(text, tc_str(v, "msg"), sizeof text);
        }
        if (!strcmp(tc_op(v), "transport") && !strcmp(tc_str(v, "state"), "stopped")) stopped = true;
        if (!strcmp(tc_op(v), "takes") && bm_json_len(tc_path(v, "takes")) == 1) listed = tc_num(v, "takes.0.length") > 0;
        bm_json_free(v);
    }
    const double ran = (double)(tc_ms() - t0) / 1000.0;
    BM_CHECK(said);
    BM_CHECK(stopped);
    BM_CHECK(listed);
    take_check c;
    check_take(session, 1, ids, TRACKS, &c);
    BM_CHECK(c.there && !c.marker && !c.recovered);
    BM_CHECK_EQ_U(c.files, TRACKS);
    BM_CHECK_EQ_U(c.wrong, 0);
    BM_CHECK(c.equal);
    BM_CHECK_EQ_U(c.log_bad, 0);
    BM_CHECK(c.frames > RATE);
    BM_CHECK_NEAR((double)c.frames / RATE, left0, 3.5);        /* it got the time that was shown, to a flush interval */
    uint64_t free1 = 0;
    BM_REQUIRE(bm_fs_free_bytes(fs, &free1) == BM_OK);
    BM_CHECK(free1 > (60ull << 20));                            /* and never came near the last byte */
    /* the next one is refused, and why */
    v = tc_ask(w, "{\"op\":\"transport.record\"");
    BM_CHECK_STR(tc_str(v, "code"), "no_space");
    bm_json_free(v);
    printf("   a take on a disk with %.1f MiB free: the page showed %.1f s, the take ended by itself after %.1f s with "
           "%.2f s of audio, \"%s\"; %.1f MiB still free; its 4 files valid and equal; Record is then refused (no_space)\n",
           (double)free0 / 1048576.0, left0, ran, (double)c.frames / RATE, text, (double)free1 / 1048576.0);

    /* ---- 2: the disk fills to the last byte under a take ---- */
    BM_CHECK_STR(tc_result(w, "{\"op\":\"session.close\""), "ack");
    take_path(msg, sizeof msg, session, 1);
    bm_test_rmtree(msg);                                        /* room again */
    bm_json_free(tc_ask(w, "{\"op\":\"state.get\""));
    snprintf(msg, sizeof msg, "{\"op\":\"session.open\",\"dir\":\"%s\"", session);
    BM_CHECK_STR(tc_result(w, msg), "ack");
    BM_CHECK_STR(tc_result(w, "{\"op\":\"transport.record\""), "ack");
    usleep(1500 * 1000);
    /* somebody else writes until nothing is left */
    int fd = open(filler, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    BM_REQUIRE(fd >= 0);
    static char zeros[65536];
    uint64_t filled = 0;
    for (;;) {
        const ssize_t k = write(fd, zeros, sizeof zeros);
        if (k <= 0) break;
        filled += (uint64_t)k;
    }
    close(fd);
    t0 = tc_ms();
    said = stopped = false;
    text[0] = '\0';
    while (tc_ms() - t0 < 15000 && !(said && stopped)) {
        v = tc_next(w, 500);
        if (!v) continue;
        if (!strcmp(tc_op(v), "notice") && strstr(tc_str(v, "msg"), "stopped early")) {
            said = !strcmp(tc_str(v, "level"), "error");
            bm_strlcpy(text, tc_str(v, "msg"), sizeof text);
        }
        if (!strcmp(tc_op(v), "transport") && !strcmp(tc_str(v, "state"), "stopped")) stopped = true;
        bm_json_free(v);
    }
    BM_CHECK(said);
    BM_CHECK(stopped);
    check_take(session, 1, ids, TRACKS, &c);                    /* its number is 1 again: the first one was deleted */
    BM_CHECK(c.there);
    BM_CHECK_EQ_U(c.wrong, 0);
    if (c.wrong) fprintf(stderr, "    %s\n", c.what);
    BM_CHECK(c.equal);
    BM_CHECK_EQ_U(c.files, TRACKS);
    BM_CHECK_EQ_U(c.log_bad, 0);
    printf("   the disk filled to the last byte under a take (%.1f MiB written by another program after 1.5 s): \"%s\"; "
           "%.2f s of audio in 4 valid, equal files%s\n", (double)filled / 1048576.0, text, (double)c.frames / RATE,
           c.marker ? "; the marker stayed (its files could not be closed): the next open repairs it" : "");
    /* with room again the daemon records as before */
    unlink(filler);
    usleep(1200 * 1000);
    BM_CHECK_STR(tc_result(w, "{\"op\":\"transport.record\""), "ack");
    usleep(800 * 1000);
    BM_CHECK_STR(tc_result(w, "{\"op\":\"transport.stop\""), "ack");
    v = wait_for(w, "takes", 8000, NULL);
    BM_CHECK(v != NULL && bm_json_len(tc_path(v, "takes")) == 2);
    bm_json_free(v);
    tc_ws_free(w);
    BM_CHECK(stop(&d));
    bm_test_rmtree(session);
    bm_test_rmtree(sessions);
    bm_test_rmtree(dir);
}

int main(int argc, char **argv)
{
    static const bm_test_case cases[] = { BM_CASE(kill_9_of_the_daemon_while_it_records), BM_CASE(small_disk) };
    const char *env = getenv("BM_DAEMON");
    if (env && *env) {
        bm_strlcpy(g_daemon, env, sizeof g_daemon);
    } else {
        /* build/tests/os/posix/test_integration_kill -> build/breadmixd */
        bm_strlcpy(g_daemon, argv[0], sizeof g_daemon - 12);
        for (int up = 0; up < 4; up++) {
            char *slash = strrchr(g_daemon, '/');
            if (!slash) break;
            *slash = '\0';
        }
        strcat(g_daemon, "/breadmixd");
    }
    atexit(kill_running);
    return bm_test_run("int-kill", cases, BM_ARRAY_LEN(cases), argc, argv);
}
