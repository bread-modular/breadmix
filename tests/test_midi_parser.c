/*
 * test_midi_parser.c - the MIDI byte-stream parser: the rules of the MIDI
 * specification by example, then a fuzz run against an independent model.
 */
#include "bm_test.h"

#include "breadmix/bm_midi.h"

#include <stdlib.h>

/* Feeds bytes and writes what comes out as text: "B0:07:40 F8 ". */
static const char *parse(bm_midi_parser *p, const uint8_t *bytes, size_t n)
{
    static char text[4096];
    size_t len = 0;
    text[0] = '\0';
    for (size_t i = 0; i < n; i++) {
        bm_midi_msg m;
        if (!bm_midi_parser_feed(p, bytes[i], &m)) continue;
        const uint8_t b[3] = { m.status, m.data1, m.data2 };
        for (uint8_t k = 0; k < m.len && len + 8 < sizeof text; k++)
            len += (size_t)snprintf(text + len, sizeof text - len, "%s%02X", k ? ":" : "", b[k]);
        if (len + 2 < sizeof text) {
            text[len++] = ' ';
            text[len] = '\0';
        }
    }
    return text;
}

#define EXPECT(want, ...)                                        \
    do {                                                         \
        bm_midi_parser p_;                                       \
        bm_midi_parser_init(&p_);                                \
        const uint8_t b_[] = { __VA_ARGS__ };                    \
        BM_CHECK_STR(parse(&p_, b_, sizeof b_), want);           \
    } while (0)

BM_TEST(channel_messages)
{
    EXPECT("B0:07:40 ", 0xB0, 0x07, 0x40);
    EXPECT("90:3C:64 80:3C:00 ", 0x90, 0x3C, 0x64, 0x80, 0x3C, 0x00);
    EXPECT("C5:11 D5:22 ", 0xC5, 0x11, 0xD5, 0x22);
    EXPECT("EF:00:40 A1:01:02 ", 0xEF, 0x00, 0x40, 0xA1, 0x01, 0x02);
}

BM_TEST(running_status)
{
    EXPECT("B0:07:40 B0:07:41 B0:08:42 ", 0xB0, 7, 0x40, 7, 0x41, 8, 0x42);
    EXPECT("C0:01 C0:02 ", 0xC0, 1, 2);
    /* System common and SysEx end it: the data bytes that follow are lost. */
    EXPECT("B0:07:40 F6 ", 0xB0, 7, 0x40, 0xF6, 7, 0x41);
    EXPECT("B0:07:40 F1:33 ", 0xB0, 7, 0x40, 0xF1, 0x33, 7, 0x41);
    EXPECT("B0:07:40 B1:07:42 ", 0xB0, 7, 0x40, 0xF0, 1, 2, 0xF7, 7, 0x41, 0xB1, 7, 0x42);
}

BM_TEST(realtime_inside_messages)
{
    EXPECT("F8 FE B0:07:40 ", 0xB0, 0xF8, 0x07, 0xFE, 0x40);
    EXPECT("B0:07:40 F8 B0:07:41 FA B0:07:42 ", 0xB0, 7, 0x40, 0xF8, 7, 0x41, 7, 0xFA, 0x42);
    EXPECT("F8 FF B0:07:40 ", 0xF0, 1, 0xF8, 2, 3, 0xFF, 4, 0xF7, 0xB0, 7, 0x40);
    EXPECT("B0:07:40 ", 0xB0, 0xF9, 7, 0xFD, 0x40);   /* undefined ones vanish */
}

BM_TEST(sysex)
{
    EXPECT("", 0xF0, 0x7E, 0x7F, 0x06, 0x01, 0xF7);
    /* Cut off by a status byte, without F7. */
    EXPECT("B2:07:01 ", 0xF0, 1, 2, 3, 0xB2, 7, 1);
    /* Two in a row; F7 alone. */
    EXPECT("B0:01:02 ", 0xF0, 1, 0xF0, 2, 0xF7, 0xF7, 0xB0, 1, 2);
    /* Data that looks like a controller stays inside. */
    EXPECT("", 0xF0, 0x00, 0x07, 0x40, 0x07, 0x41, 0xF7, 0x07, 0x41);

    /* A very long one costs no memory and ends like any other. */
    bm_midi_parser p;
    bm_midi_msg m;
    bm_midi_parser_init(&p);
    int out = 0;
    out += bm_midi_parser_feed(&p, 0xF0, &m);
    for (int i = 0; i < 10 * 1000 * 1000; i++) out += bm_midi_parser_feed(&p, (uint8_t)(i & 0x7F), &m);
    out += bm_midi_parser_feed(&p, 0xF7, &m);
    BM_CHECK_EQ_I(out, 0);
    const uint8_t cc[] = { 0xB0, 7, 1 };
    BM_CHECK_STR(parse(&p, cc, 3), "B0:07:01 ");
}

BM_TEST(garbage)
{
    EXPECT("B0:07:40 ", 0x12, 0x34, 0x56, 0xB0, 7, 0x40);       /* starts in the middle */
    EXPECT("B1:07:40 ", 0xB0, 7, 0xB1, 7, 0x40);                /* cut short */
    EXPECT("B0:07:40 ", 0xB0, 0xB0, 0xB0, 7, 0x40);
    EXPECT("B0:07:40 ", 0xF4, 1, 2, 0xF5, 3, 0xB0, 7, 0x40);    /* undefined status */
    EXPECT("F2:01:02 F3:05 ", 0xF2, 1, 2, 3, 4, 0xF3, 5, 6);
    EXPECT("", 0xF1);
}

/* ---- fuzz ---------------------------------------------------------------- */

static uint64_t rng = 0x9E3779B97F4A7C15ull;
static uint32_t rnd(void)
{
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return (uint32_t)(rng >> 32);
}

/*
 * A second parser, written from the specification in another way: the
 * whole stream is first stripped of realtime bytes, then cut at status
 * bytes, then each piece is read.  It needs the whole stream in memory, so
 * it is no use in the daemon, but it must give the same channel messages.
 */
static size_t model(const uint8_t *in, size_t n, uint8_t (*out)[3], size_t max)
{
    uint8_t *s = malloc(n + 1);
    size_t len = 0, k = 0;
    if (!s) return 0;
    for (size_t i = 0; i < n; i++)
        if (in[i] < 0xF8) s[len++] = in[i];
    for (size_t i = 0; i < len;) {
        size_t end = i + 1;
        while (end < len && s[end] < 0x80) end++;
        if (s[i] >= 0x80 && s[i] < 0xF0) {
            const size_t step = s[i] >= 0xC0 && s[i] < 0xE0 ? 1 : 2;
            for (size_t d = i + 1; d + step <= end && k < max; d += step, k++) {
                out[k][0] = s[i];
                out[k][1] = s[d];
                out[k][2] = step == 2 ? s[d + 1] : 0;
            }
        }
        i = end;
    }
    free(s);
    return k;
}

BM_TEST(fuzz)
{
    enum { LEN = 4096, ROUNDS = 3000 };
    static uint8_t in[LEN];
    static uint8_t want[LEN][3];
    uint64_t messages = 0, wrong = 0;
    for (int round = 0; round < ROUNDS; round++) {
        /* From pure noise to a stream that is mostly controllers. */
        const uint32_t sense = rnd() % 100;
        size_t n = 0;
        while (n + 8 < LEN) {
            if (rnd() % 100 >= sense) {
                in[n++] = (uint8_t)rnd();
            } else {
                if (rnd() % 3 == 0) in[n++] = (uint8_t)(0xB0 | (rnd() & 15));
                if (rnd() % 4 == 0) in[n++] = 0xF8;
                in[n++] = rnd() & 0x7F;
                if (rnd() % 8 == 0) in[n++] = 0xFE;
                in[n++] = rnd() & 0x7F;
            }
        }
        const size_t expected = model(in, n, want, LEN);
        bm_midi_parser p;
        /* Any state at all, as after a bad start, must recover; here the
         * first byte is made a status byte so both start in step. */
        memset(&p, 0, sizeof p);
        size_t got = 0;
        for (size_t i = 0; i < n; i++) {
            bm_midi_msg m;
            if (!bm_midi_parser_feed(&p, in[i], &m)) continue;
            wrong += m.status < 0x80 || m.data1 > 127 || m.data2 > 127 || m.len < 1 || m.len > 3;
            if (m.status >= 0xF0) continue;
            if (got < expected)
                wrong += m.status != want[got][0] || m.data1 != want[got][1] ||
                         m.data2 != want[got][2] ||
                         m.len != (m.status >= 0xC0 && m.status < 0xE0 ? 2 : 3);
            got++;
        }
        wrong += got != expected;
        messages += got;
    }
    printf("   fuzz: %d streams of %d bytes, %llu channel messages, %llu differences\n", ROUNDS,
           LEN, (unsigned long long)messages, (unsigned long long)wrong);
    BM_CHECK_EQ_U(wrong, 0);
    BM_CHECK(messages > 100000);
}

/* Any four bytes of parser state, also ones it never reaches, are survived:
 * after a status byte everything is right again. */
BM_TEST(fuzz_state)
{
    for (int i = 0; i < 200000; i++) {
        bm_midi_parser p;
        bm_midi_msg m;
        p.status = (uint8_t)(rnd() | 0x80);
        if (p.status >= 0xF8 || rnd() % 4 == 0) p.status = 0;
        p.data1 = rnd() & 0x7F;
        p.have = rnd() & 1;
        p.in_sysex = rnd() & 1;
        for (int k = 0; k < 5; k++) (void)bm_midi_parser_feed(&p, (uint8_t)rnd(), &m);
        const uint8_t cc[] = { 0xB3, 10, 20 };
        if (strcmp(parse(&p, cc, 3), "B3:0A:14 ") != 0) {
            BM_CHECK(!"the parser did not recover");
            return;
        }
    }
    BM_CHECK(true);
}

BM_TEST_MAIN("midi parser",
             BM_CASE(channel_messages),
             BM_CASE(running_status),
             BM_CASE(realtime_inside_messages),
             BM_CASE(sysex),
             BM_CASE(garbage),
             BM_CASE(fuzz),
             BM_CASE(fuzz_state))
