/* test_server_meter.c - the binary meter frame, against the example worked
 * out byte by byte in docs/PROTOCOL.md, section 6. */
#include "bm_test.h"

#include "../src/server/meter_frame.h"

#include <stdlib.h>

BM_TEST(documented_example)
{
    static const uint8_t want[52] = {
        0x01, 0x01, 0x00, 0x00, 0x11, 0x00, 0x00, 0x00, 0x01, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x5c, 0x26, 0x05, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0xa6, 0xfd, 0x00, 0x80, 0x4c, 0xfb, 0x4c, 0xfb,
        0x30, 0xf8, 0x30, 0xf8, 0x00, 0x80, 0x00, 0x80,
        0x4c, 0xfb, 0x4c, 0xfb,
    };
    bm_model *m = calloc(1, sizeof *m);
    bm_meter_snapshot *s = calloc(1, sizeof *s);
    BM_REQUIRE(m && s);
    bm_model_init(m);
    bm_model_add_track(m, "gone", 1, NULL);   /* so that slots and order differ */
    bm_model_add_track(m, "Kick", 1, NULL);
    bm_model_remove_track(m, m->tracks[0].id);
    m->revision = 17;
    s->frame = 86400000;
    s->transport_frame = 4711;                /* not shown while stopped */
    s->track_in[1][0] = 0.5f;
    s->track_in[1][1] = 0.9f;                 /* a mono track has no right input */
    s->track_out[1][0] = s->track_out[1][1] = 0.25f;
    s->bus_out[0][0] = s->bus_out[0][1] = 0.1f;
    s->master_out[0] = s->master_out[1] = 0.25f;

    bm_meter_layout l;
    uint8_t out[BM_METER_FRAME_MAX];
    bm_meter_layout_from_model(&l, m);
    BM_CHECK_EQ_U(bm_meter_frame(out, &l, s), sizeof want);
    for (size_t i = 0; i < sizeof want; i++) {
        bm_test_checks_++;
        if (out[i] != want[i]) BM_FAIL_("byte %d: %02x, want %02x", (int)i, out[i], want[i]);
    }

    s->transport_state = BM_TRANSPORT_RECORDING;
    bm_meter_frame(out, &l, s);
    BM_CHECK(out[2] == 1 && out[24] == 0x67 && out[25] == 0x12);

    while (bm_model_add_track(m, NULL, 2, NULL) >= 0) {}
    while (bm_model_add_bus(m, NULL) >= 0) {}
    bm_meter_layout_from_model(&l, m);
    BM_CHECK_EQ_U(bm_meter_frame(out, &l, s), BM_METER_FRAME_MAX);
    free(m);
    free(s);
}

BM_TEST(levels)
{
    BM_CHECK_EQ_I(bm_meter_level(1.0f), 0);
    BM_CHECK_EQ_I(bm_meter_level(0.5f), -602);
    BM_CHECK_EQ_I(bm_meter_level(2.0f), 602);
    BM_CHECK_EQ_I(bm_meter_level(0.0f), -32768);
    BM_CHECK_EQ_I(bm_meter_level(-1.0f), -32768);
    BM_CHECK_EQ_I(bm_meter_level(NAN), -32768);
    BM_CHECK_EQ_I(bm_meter_level(INFINITY), 2400);
    BM_CHECK_EQ_I(bm_meter_level(100.0f), 2400);
    BM_CHECK_EQ_I(bm_meter_level(1.001e-6f), -11999);
    BM_CHECK_EQ_I(bm_meter_level(0.99e-6f), -32768);
    BM_CHECK_EQ_I(bm_meter_level(1e-45f), -32768);
}

BM_TEST(merging_keeps_the_peaks)
{
    bm_meter_snapshot *a = calloc(1, sizeof *a), *b = calloc(1, sizeof *b);
    BM_REQUIRE(a && b);
    a->frame = 100;
    a->track_in[3][1] = 0.9f;
    a->bus_out[7][0] = 0.1f;
    b->frame = 200;
    b->transport_frame = 7;
    b->track_in[3][1] = 0.2f;
    b->bus_out[7][0] = 0.4f;
    b->master_out[1] = 0.3f;
    a->insert[0].stream = b->insert[0].stream = 5;
    a->insert[0].meter.band_gr_db[0] = 7;
    b->insert[0].meter.band_gr_db[1] = 10;
    bm_meter_merge(a, b);
    BM_CHECK(a->insert[0].meter.band_gr_db[0] == 7 && a->insert[0].meter.band_gr_db[1] == 10);
    BM_CHECK_EQ_U(a->frame, 200);
    BM_CHECK_EQ_U(a->transport_frame, 7);
    BM_CHECK(a->track_in[3][1] == 0.9f && a->bus_out[7][0] == 0.4f && a->master_out[1] == 0.3f);
    free(a);
    free(b);
}

BM_TEST_MAIN("meterframe", BM_CASE(documented_example), BM_CASE(levels),
             BM_CASE(merging_keeps_the_peaks))
