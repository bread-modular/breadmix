/* Unit tests for the platform layer (bm_platform.h) and bm_util.h. */
#include "bm_test.h"
#include "bm_test_util.h"

#include "breadmix/bm_platform.h"
#include "breadmix/bm_util.h"

#include <stdlib.h>

BM_TEST(time_and_sleep)
{
    uint64_t a = bm_time_ns();
    bm_sleep_ns(5 * 1000 * 1000);
    uint64_t b = bm_time_ns();
    BM_CHECK(b - a >= 5 * 1000 * 1000);
    BM_CHECK(b - a < 2000ull * 1000 * 1000);   /* generous: loaded machines */

    bm_sleep_until_ns(b + 3 * 1000 * 1000);
    uint64_t c = bm_time_ns();
    BM_CHECK(c >= b + 3 * 1000 * 1000);
    bm_sleep_until_ns(0);                      /* in the past: returns at once */
    BM_CHECK(bm_time_ns() - c < 1000ull * 1000 * 1000);

    BM_CHECK(bm_wallclock_ms() > 1600000000000ll);   /* after 2020 */
    BM_CHECK(bm_cpu_count() >= 1);
}

typedef struct ping {
    bm_mutex *mu;
    bm_cond  *cv;
    int       turn;      /* 0 = main's turn, 1 = worker's turn */
    int       rounds;
    int       counter;
} ping;

static void ping_worker(void *arg)
{
    ping *p = arg;
    bm_mutex_lock(p->mu);
    for (int i = 0; i < p->rounds; i++) {
        while (p->turn != 1) bm_cond_wait(p->cv, p->mu);
        p->counter++;
        p->turn = 0;
        bm_cond_broadcast(p->cv);
    }
    bm_mutex_unlock(p->mu);
}

BM_TEST(threads_mutex_cond)
{
    ping p = { bm_mutex_create(), bm_cond_create(), 0, 200, 0 };
    BM_REQUIRE(p.mu != NULL && p.cv != NULL);

    bm_thread *t = bm_thread_create("ping", BM_PRIO_NORMAL, ping_worker, &p);
    BM_REQUIRE(t != NULL);
    BM_CHECK_EQ_I(bm_thread_priority(t), BM_PRIO_NORMAL);

    bm_mutex_lock(p.mu);
    for (int i = 0; i < p.rounds; i++) {
        p.turn = 1;
        bm_cond_broadcast(p.cv);
        while (p.turn != 0) bm_cond_wait(p.cv, p.mu);
        BM_CHECK_EQ_I(p.counter, i + 1);
    }
    /* Nobody signals now: the timed wait gives up. */
    uint64_t t0 = bm_time_ns();
    bool signalled = bm_cond_wait_ms(p.cv, p.mu, 20);
    uint64_t waited = bm_time_ns() - t0;
    BM_CHECK(!signalled);
    BM_CHECK(waited >= 15ull * 1000 * 1000);
    bm_mutex_unlock(p.mu);

    bm_thread_join(t);
    bm_thread_join(NULL);
    bm_cond_destroy(p.cv);
    bm_mutex_destroy(p.mu);
}

static void prio_worker(void *arg)
{
    (void)arg;
}

/* A realtime request never fails the thread: it runs at what it could get. */
BM_TEST(thread_priority_request)
{
    bm_thread *t = bm_thread_create("rt-probe", BM_PRIO_REALTIME, prio_worker, NULL);
    BM_REQUIRE(t != NULL);
    bm_thread_prio got = bm_thread_priority(t);
    BM_CHECK(got == BM_PRIO_REALTIME || got == BM_PRIO_NORMAL);
    bm_thread_join(t);

    BM_CHECK_EQ_I(bm_thread_set_self_priority(BM_PRIO_NORMAL), BM_PRIO_NORMAL);
}

BM_TEST(stop_flag)
{
    BM_CHECK(!bm_platform_stop_requested());
    bm_platform_request_stop();
    BM_CHECK(bm_platform_stop_requested());
}

typedef struct list_ctx {
    int files, dirs;
    bool saw_data, saw_sub;
} list_ctx;

static bool list_cb(void *user, const char *name, bool is_dir)
{
    list_ctx *c = user;
    if (is_dir) c->dirs++;
    else c->files++;
    if (strcmp(name, "data.bin") == 0 && !is_dir) c->saw_data = true;
    if (strcmp(name, "sub") == 0 && is_dir) c->saw_sub = true;
    return true;
}

BM_TEST(files)
{
    char dir[BM_PATH_LEN], path[BM_PATH_LEN], path2[BM_PATH_LEN], sub[BM_PATH_LEN];
    BM_REQUIRE(bm_test_tmpdir(dir, sizeof dir, "platform"));
    BM_REQUIRE(bm_path_join(path, sizeof path, dir, "data.bin"));
    BM_REQUIRE(bm_path_join(path2, sizeof path2, dir, "moved.bin"));
    BM_REQUIRE(bm_path_join(sub, sizeof sub, dir, "sub/deeper/deepest"));

    bm_file *f = NULL;
    BM_CHECK_EQ_I(bm_file_open(&f, path, BM_FILE_READ), BM_ERR_NOT_FOUND);
    BM_CHECK(f == NULL);
    BM_CHECK_EQ_I(bm_fs_stat(path, NULL), BM_ERR_NOT_FOUND);

    BM_REQUIRE(bm_file_open(&f, path, BM_FILE_READ | BM_FILE_WRITE | BM_FILE_CREATE) == BM_OK);
    BM_CHECK_EQ_I(bm_file_write(f, "0123456789", 10), BM_OK);
    BM_CHECK_EQ_I(bm_file_write(f, "abcdef", 6), BM_OK);
    BM_CHECK_EQ_I(bm_file_size(f), 16);

    /* Rewrite the "header" without moving the append position. */
    BM_CHECK_EQ_I(bm_file_pwrite(f, "HDR", 3, 0), BM_OK);
    BM_CHECK_EQ_I(bm_file_write(f, "!", 1), BM_OK);
    BM_CHECK_EQ_I(bm_file_sync(f), BM_OK);
    BM_CHECK_EQ_I(bm_file_size(f), 17);

    char buf[32] = { 0 };
    BM_CHECK_EQ_I(bm_file_pread(f, buf, 5, 0), 5);
    BM_CHECK(memcmp(buf, "HDR34", 5) == 0);
    BM_CHECK_EQ_I(bm_file_seek(f, 10, BM_SEEK_SET), 10);
    BM_CHECK_EQ_I(bm_file_read(f, buf, sizeof buf), 7);   /* short at the end */
    BM_CHECK(memcmp(buf, "abcdef!", 7) == 0);
    BM_CHECK_EQ_I(bm_file_read(f, buf, sizeof buf), 0);   /* end of file */
    BM_CHECK_EQ_I(bm_file_seek(f, -1, BM_SEEK_END), 16);

    BM_CHECK_EQ_I(bm_file_truncate(f, 4), BM_OK);
    BM_CHECK_EQ_I(bm_file_size(f), 4);
    bm_file_close(f);
    bm_file_close(NULL);

    /* EXCL refuses an existing file; APPEND always writes at the end. */
    BM_CHECK_EQ_I(bm_file_open(&f, path, BM_FILE_WRITE | BM_FILE_CREATE | BM_FILE_EXCL),
                  BM_ERR_EXISTS);
    BM_REQUIRE(bm_file_open(&f, path, BM_FILE_WRITE | BM_FILE_APPEND) == BM_OK);
    BM_CHECK_EQ_I(bm_file_write(f, "++", 2), BM_OK);
    bm_file_close(f);

    bm_fs_info info;
    BM_CHECK_EQ_I(bm_fs_stat(path, &info), BM_OK);
    BM_CHECK(!info.is_dir);
    BM_CHECK_EQ_U(info.size, 6);
    BM_CHECK(info.mtime_ms > 1600000000000ll);

    BM_CHECK_EQ_I(bm_fs_mkdir_p(sub), BM_OK);
    BM_CHECK_EQ_I(bm_fs_mkdir_p(sub), BM_OK);              /* already there */
    BM_CHECK_EQ_I(bm_fs_stat(sub, &info), BM_OK);
    BM_CHECK(info.is_dir);
    BM_CHECK_EQ_I(bm_fs_mkdir_p(path), BM_ERR_EXISTS);     /* a file is in the way */

    list_ctx lc = { 0 };
    BM_CHECK_EQ_I(bm_fs_list(dir, list_cb, &lc), BM_OK);
    BM_CHECK_EQ_I(lc.files, 1);
    BM_CHECK_EQ_I(lc.dirs, 1);
    BM_CHECK(lc.saw_data && lc.saw_sub);
    BM_CHECK_EQ_I(bm_fs_list(path2, list_cb, &lc), BM_ERR_NOT_FOUND);

    BM_CHECK_EQ_I(bm_fs_rename(path, path2), BM_OK);
    BM_CHECK_EQ_I(bm_fs_stat(path, NULL), BM_ERR_NOT_FOUND);
    BM_CHECK_EQ_I(bm_fs_stat(path2, NULL), BM_OK);
    BM_CHECK_EQ_I(bm_fs_sync_dir(dir), BM_OK);

    uint64_t free_bytes = 0;
    BM_CHECK_EQ_I(bm_fs_free_bytes(dir, &free_bytes), BM_OK);
    BM_CHECK(free_bytes > 0);

    BM_CHECK_EQ_I(bm_fs_remove(dir), BM_ERR_EXISTS);       /* not empty */
    bm_test_rmtree(dir);
    BM_CHECK_EQ_I(bm_fs_stat(dir, NULL), BM_ERR_NOT_FOUND);

    char home[BM_PATH_LEN];
    if (getenv("HOME")) {
        BM_CHECK_EQ_I(bm_fs_home(home, sizeof home), BM_OK);
        BM_CHECK(home[0] != '\0');
    }
}

BM_TEST(util_strings_and_atomic_files)
{
    char small[4];
    BM_CHECK(bm_strlcpy(small, "abc", sizeof small));
    BM_CHECK_STR(small, "abc");
    BM_CHECK(!bm_strlcpy(small, "abcdef", sizeof small));
    BM_CHECK_STR(small, "abc");                            /* cut, terminated */

    char p[32];
    BM_CHECK(bm_path_join(p, sizeof p, "/a/b", "c.wav"));
    BM_CHECK_STR(p, "/a/b/c.wav");
    BM_CHECK(bm_path_join(p, sizeof p, "/a/b/", "/c.wav"));
    BM_CHECK_STR(p, "/a/b/c.wav");
    BM_CHECK(bm_path_join(p, sizeof p, "/", "c.wav"));
    BM_CHECK_STR(p, "/c.wav");
    BM_CHECK(!bm_path_join(p, 8, "/a/b", "c.wav"));

    BM_CHECK_STR(bm_strerror(BM_OK), "ok");
    BM_CHECK(strlen(bm_strerror(BM_ERR_NO_SPACE)) > 0);
    BM_CHECK(strlen(bm_strerror(-9999)) > 0);
    BM_CHECK_STR(bm_err_code(BM_OK), "ok");
    BM_CHECK_STR(bm_err_code(BM_ERR_NOT_FOUND), "not_found");
    BM_CHECK_STR(bm_err_code(BM_ERR_FORMAT), "format");
    BM_CHECK_STR(bm_err_code(BM_ERR_NOMEM), "internal");
    BM_CHECK_STR(bm_err_code(-9999), "internal");

    char dir[BM_PATH_LEN], path[BM_PATH_LEN], tmp[BM_PATH_LEN];
    BM_REQUIRE(bm_test_tmpdir(dir, sizeof dir, "util"));
    BM_REQUIRE(bm_path_join(path, sizeof path, dir, "session.json"));
    BM_REQUIRE(bm_path_join(tmp, sizeof tmp, dir, "session.json.tmp"));

    char *data = NULL;
    size_t len = 0;
    BM_CHECK_EQ_I(bm_fs_read_all(path, &data, &len, 1024), BM_ERR_NOT_FOUND);
    BM_CHECK_EQ_I(bm_fs_write_atomic(path, "{\"v\":1}", 7), BM_OK);
    BM_CHECK_EQ_I(bm_fs_write_atomic(path, "{\"v\":22}", 8), BM_OK);   /* replaces */
    BM_CHECK_EQ_I(bm_fs_stat(tmp, NULL), BM_ERR_NOT_FOUND);            /* no leftovers */
    BM_CHECK_EQ_I(bm_fs_read_all(path, &data, &len, 1024), BM_OK);
    BM_REQUIRE(data != NULL);
    BM_CHECK_EQ_U(len, 8);
    BM_CHECK_STR(data, "{\"v\":22}");                                  /* 0-terminated */
    free(data);
    BM_CHECK_EQ_I(bm_fs_read_all(path, &data, &len, 4), BM_ERR_INVALID);   /* too large */
    BM_CHECK(data == NULL);
    bm_test_rmtree(dir);
}

/* Waits until the socket is ready for `want`; false after a second. */
static bool wait_for(bm_socket *s, uint8_t want)
{
    bm_poll_item it = { s, want, 0 };
    return bm_socket_poll(&it, 1, 1000) == 1 && (it.got & want);
}

/* One side ends its sending direction; the other way stays open.  And a
 * small send buffer fills up soon when nobody reads. */
BM_TEST(socket_shutdown_and_send_buffer)
{
    bm_socket *listener = NULL, *client = NULL, *server = NULL;
    BM_REQUIRE(bm_tcp_listen(&listener, "127.0.0.1", 0) == BM_OK);
    BM_REQUIRE(bm_tcp_connect(&client, "127.0.0.1", bm_tcp_port(listener), 1000) == BM_OK);
    BM_REQUIRE(wait_for(listener, BM_POLL_READ));
    BM_REQUIRE(bm_tcp_accept(listener, &server) == BM_OK);

    char buf[32];
    BM_CHECK_EQ_I(bm_socket_send(server, "bye", 3), 3);
    BM_CHECK_EQ_I(bm_socket_shutdown_write(server), BM_OK);
    BM_REQUIRE(wait_for(client, BM_POLL_READ));
    BM_CHECK_EQ_I(bm_socket_recv(client, buf, sizeof buf), 3);
    BM_REQUIRE(wait_for(client, BM_POLL_READ));
    BM_CHECK_EQ_I(bm_socket_recv(client, buf, sizeof buf), BM_ERR_CLOSED);
    BM_CHECK_EQ_I(bm_socket_send(client, "still here", 10), 10);
    BM_REQUIRE(wait_for(server, BM_POLL_READ));
    BM_CHECK_EQ_I(bm_socket_recv(server, buf, sizeof buf), 10);

    BM_CHECK_EQ_I(bm_socket_set_send_buffer(client, 32 * 1024), BM_OK);
    static char block[4096];
    int64_t sent = 0, rc = 0;
    while (sent < 64 * 1024 * 1024 && (rc = bm_socket_send(client, block, sizeof block)) > 0)
        sent += rc;
    BM_CHECK_EQ_I(rc, BM_ERR_WOULD_BLOCK);

    bm_socket_close(client);
    bm_socket_close(server);
    bm_socket_close(listener);
}

BM_TEST(sockets_loopback)
{
    bm_socket *listener = NULL, *client = NULL, *server = NULL;
    BM_CHECK_EQ_I(bm_tcp_listen(&listener, "not an address", 0), BM_ERR_INVALID);
    BM_REQUIRE(bm_tcp_listen(&listener, "127.0.0.1", 0) == BM_OK);
    uint16_t port = bm_tcp_port(listener);
    BM_CHECK(port != 0);

    /* Nothing is waiting yet. */
    BM_CHECK_EQ_I(bm_tcp_accept(listener, &server), BM_ERR_WOULD_BLOCK);
    bm_poll_item none = { listener, BM_POLL_READ, 0 };
    BM_CHECK_EQ_I(bm_socket_poll(&none, 1, 0), 0);

    BM_REQUIRE(bm_tcp_connect(&client, "127.0.0.1", port, 1000) == BM_OK);
    BM_REQUIRE(wait_for(listener, BM_POLL_READ));
    BM_REQUIRE(bm_tcp_accept(listener, &server) == BM_OK);

    char buf[64];
    BM_CHECK_EQ_I(bm_socket_recv(server, buf, sizeof buf), BM_ERR_WOULD_BLOCK);

    BM_CHECK(wait_for(client, BM_POLL_WRITE));
    BM_CHECK_EQ_I(bm_socket_send(client, "GET / HTTP/1.1\r\n", 16), 16);
    BM_REQUIRE(wait_for(server, BM_POLL_READ));
    BM_CHECK_EQ_I(bm_socket_recv(server, buf, sizeof buf), 16);
    BM_CHECK(memcmp(buf, "GET / HTTP/1.1\r\n", 16) == 0);

    BM_CHECK_EQ_I(bm_socket_send(server, "pong", 4), 4);
    BM_REQUIRE(wait_for(client, BM_POLL_READ));
    BM_CHECK_EQ_I(bm_socket_recv(client, buf, sizeof buf), 4);
    BM_CHECK(memcmp(buf, "pong", 4) == 0);
    BM_CHECK_EQ_I(bm_socket_recv(client, buf, 0), 0);

    /* The browser tab closes: the server sees "closed", not a signal. */
    bm_socket_close(client);
    BM_REQUIRE(wait_for(server, BM_POLL_READ));
    BM_CHECK_EQ_I(bm_socket_recv(server, buf, sizeof buf), BM_ERR_CLOSED);
    int64_t rc = BM_OK;
    for (int i = 0; i < 50 && rc >= 0; i++) {
        rc = bm_socket_send(server, "x", 1);
        bm_sleep_ns(1000 * 1000);
    }
    BM_CHECK_EQ_I(rc, BM_ERR_CLOSED);

    bm_socket_close(server);
    bm_socket_close(listener);
    bm_socket_close(NULL);

    /* Nobody listens there any more. */
    BM_CHECK(bm_tcp_connect(&client, "127.0.0.1", port, 200) != BM_OK);
    BM_CHECK(client == NULL);
}

static void ignore_me(void *arg)
{
    (void)arg;
}

BM_TEST(platform_init)
{
    BM_CHECK_EQ_I(bm_platform_init(), BM_OK);
    BM_CHECK_EQ_I(bm_platform_init(), BM_OK);   /* harmless twice */
    int rc = bm_mem_lock_all();
    BM_CHECK(rc == BM_OK || rc == BM_ERR_UNSUPPORTED || rc == BM_ERR_NOMEM ||
             rc == BM_ERR_ACCESS);
    BM_CHECK(bm_thread_create("x", BM_PRIO_NORMAL, NULL, NULL) == NULL);
    (void)ignore_me;
}

BM_TEST_MAIN("platform",
             BM_CASE(platform_init),
             BM_CASE(time_and_sleep),
             BM_CASE(threads_mutex_cond),
             BM_CASE(thread_priority_request),
             BM_CASE(files),
             BM_CASE(util_strings_and_atomic_files),
             BM_CASE(sockets_loopback), BM_CASE(socket_shutdown_and_send_buffer),
             BM_CASE(stop_flag))
