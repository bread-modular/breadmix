/*
 * test_session_kill.c - a process killed (SIGKILL) in the middle of saving
 * a session leaves a whole session.json behind: the old one or the new one.
 */
#define _DEFAULT_SOURCE

#include "bm_test.h"
#include "bm_test_util.h"

#include "breadmix/bm_session.h"

#include <errno.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define ROUNDS 150

BM_TEST(kill_during_save)
{
    char root[512], dir[600], file[700], tmp[720];
    bm_model *m = calloc(1, sizeof *m);
    BM_REQUIRE(m && bm_test_tmpdir(root, sizeof root, "kill"));
    snprintf(dir, sizeof dir, "%s/s", root);
    snprintf(file, sizeof file, "%s/session.json", dir);
    snprintf(tmp, sizeof tmp, "%s.tmp", file);

    /* Two models that cannot be confused: generation n has n % 60 tracks,
     * all named after it. */
    bm_model_init(m);
    BM_REQUIRE(bm_session_create(dir, m) == BM_OK);

    int interrupted = 0;
    for (int round = 0; round < ROUNDS; round++) {
        int ready[2];
        BM_REQUIRE(pipe(ready) == 0);
        pid_t pid = fork();
        BM_REQUIRE(pid >= 0);
        if (pid == 0) {
            close(ready[0]);
            for (unsigned gen = 1;; gen++) {
                char name[32];
                snprintf(name, sizeof name, "gen %u", gen);
                bm_model_init(m);
                for (unsigned i = 0; i < 1 + gen % 60; i++) bm_model_add_track(m, name, 1, NULL);
                m->master.gain_db = -(float)(gen % 60);
                if (bm_session_save(dir, m) != BM_OK) _exit(1);
                if (gen == 1) {
                    ssize_t n;
                    do { n = write(ready[1], "x", 1); } while (n < 0 && errno == EINTR);
                    if (n != 1) _exit(1);
                    close(ready[1]);
                }
            }
        }
        /* Wait until the writer is running and has published a baseline.
         * Full disk syncs can take longer than the whole kill window. */
        close(ready[1]);
        char byte;
        ssize_t n;
        do { n = read(ready[0], &byte, 1); } while (n < 0 && errno == EINTR);
        close(ready[0]);
        BM_CHECK_EQ_I(n, 1);
        if (n == 1) usleep((useconds_t)(1000 + (round * 7919) % 9000));
        kill(pid, SIGKILL);
        int status = 0;
        BM_CHECK_EQ_I(waitpid(pid, &status, 0), pid);
        BM_CHECK(WIFSIGNALED(status));   /* it did not stop because a save failed */

        if (bm_fs_stat(tmp, NULL) == BM_OK) interrupted++;
        int rc = bm_session_load(dir, m);
        BM_CHECK_EQ_I(rc, BM_OK);
        if (rc != BM_OK) break;
        BM_CHECK(m->n_tracks > 0);
        BM_CHECK_EQ_I(m->n_tracks, 1 + (int)-m->master.gain_db);
        for (uint32_t i = 1; i < m->n_tracks; i++)
            BM_CHECK_STR(m->tracks[i].name, m->tracks[0].name);
    }
    printf("   (%d of %d kills hit a half-written temporary file)\n", interrupted, ROUNDS);
    bm_test_rmtree(root);
    free(m);
}

BM_TEST_MAIN("sess-kill", BM_CASE(kill_during_save))
