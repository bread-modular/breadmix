/* Read-only native smoke: never open a stream or create an aggregate. */
#include "bm_test.h"
#include "../../../src/os/macos/audio/coreaudio_io.h"

#include <stdlib.h>

BM_TEST(read_only_native_device_list)
{
    bm_audio_backend *b = bm_audio_coreaudio_create();
    BM_REQUIRE(b);
    int n = b->vt->enumerate(b, NULL, 0);
    if (!n) {
        printf("   SKIP native listing: no audio devices visible\n");
    } else if (n < 0) {
        BM_CHECK(n >= 0);
    } else {
        bm_audio_device_info *list = calloc((size_t)n, sizeof *list);
        BM_CHECK(list != NULL);
        if (list) {
            int got = b->vt->enumerate(b, list, n);
            BM_CHECK(got >= 0);
            int defaults = 0;
            for (int i = 0; i < got && i < n; ++i) {
                const bm_audio_device_info *d = &list[i];
                BM_CHECK(d->id[0] && d->name[0]);
                BM_CHECK(d->in_channels || d->out_channels);
                BM_CHECK(d->n_rates <= 1);
                for (unsigned r = 1; r < d->n_rates && r < BM_MAX_RATES; ++r)
                    BM_CHECK(d->rates[r - 1] < d->rates[r]);
                for (int j = 0; j < i; ++j) BM_CHECK(strcmp(d->id, list[j].id) != 0);
                bool def = (d->flags & BM_AUDIO_DEV_DEFAULT) != 0;
                defaults += def;
                if (def) printf("   native default: %u in / %u out; listed rate %u Hz (0 = none)\n",
                                d->in_channels, d->out_channels, d->n_rates ? d->rates[0] : 0);
            }
            if (got == n) BM_CHECK_EQ_I(defaults, 1);
            free(list);
        }
    }
    b->vt->destroy(b);
}

BM_TEST_MAIN("coreaudio-list", BM_CASE(read_only_native_device_list))
