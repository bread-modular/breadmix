#include "bm_test.h"
#include "test_fx_util.h"

static double settled_gain_at(bm_processor *p, double hz)
{
    enum { N = 12000 };
    float *x = fxt_alloc(N);
    fxt_sine(x,N,48000,hz,0.125);
    double ref = fxt_rms(x,N/2,N);
    fxt_run_mono(p,x,N,123);
    double db = fxt_db(fxt_rms(x,N/2,N)/ref);
    free(x); return db;
}

static double gain_at(bm_processor *p, double hz)
{
    p->vt->reset(p);
    return settled_gain_at(p, hz);
}

BM_TEST(response_and_audition)
{
    bm_processor *p = fxt_make("contour",48000,1);
    BM_REQUIRE(p);
    BM_CHECK_NEAR(gain_at(p,1000),0,0.00001);
    fxt_set(p,"b1_type",1);
    fxt_set(p,"b1_gain",30); BM_CHECK_NEAR(gain_at(p,1000),30,0.01);
    fxt_set(p,"b1_gain",-30); BM_CHECK_NEAR(gain_at(p,1000),-30,0.01);
    fxt_set(p,"b1_gain",9);
    BM_CHECK_NEAR(gain_at(p,1000),9,0.01);
    fxt_set(p,"b1_curve",1); double broad = gain_at(p,1500);
    fxt_set(p,"b1_curve",2); BM_CHECK(gain_at(p,1500) < broad - 2);
    fxt_set(p,"b2_type",1); fxt_set(p,"b2_gain",-4);
    BM_CHECK_NEAR(gain_at(p,1000),5,0.01);
    fxt_set(p,"listen",1); BM_CHECK_NEAR(gain_at(p,1000),9,0.01);
    fxt_set(p,"listen",6); BM_CHECK_NEAR(gain_at(p,1000),9,0.01);
    BM_CHECK(gain_at(p,200) < -20);
    fxt_set(p,"b1_on",0); BM_CHECK_NEAR(gain_at(p,1000),-4,0.01);
    fxt_set(p,"listen",0); fxt_set(p,"b2_type",0); fxt_set(p,"b1_on",1);
    fxt_set(p,"b1_type",2); BM_CHECK_NEAR(gain_at(p,40),9,0.15);
    fxt_set(p,"b1_type",3); BM_CHECK_NEAR(gain_at(p,10000),9,0.15);
    fxt_set(p,"b1_type",4); BM_CHECK(gain_at(p,100) < -38);
    fxt_set(p,"b1_type",5); BM_CHECK(gain_at(p,10000) < -38);
    fxt_set(p,"b1_type",6); BM_CHECK_NEAR(gain_at(p,1000),0,0.01);
    fxt_set(p,"b1_type",7); BM_CHECK(gain_at(p,1000) < -70);
    fxt_free(p);
}

BM_TEST(focus_keeps_live_band_edits)
{
    bm_processor *p = fxt_make("contour",48000,1);
    BM_REQUIRE(p);
    fxt_set(p,"b1_type",1); fxt_set(p,"b1_gain",-12);
    fxt_set(p,"b2_type",1); fxt_set(p,"b2_q",2);
    fxt_set(p,"listen",7); /* only band 2, with the narrow audition window */
    BM_CHECK_NEAR(settled_gain_at(p,1000),0,0.01);
    BM_CHECK(settled_gain_at(p,200) < -20);
    BM_CHECK(settled_gain_at(p,5000) < -20);
    fxt_set(p,"b2_gain",9); BM_CHECK_NEAR(settled_gain_at(p,1000),9,0.01);
    fxt_set(p,"b2_gain",-12); BM_CHECK_NEAR(settled_gain_at(p,1000),-12,0.01);
    fxt_set(p,"b2_gain",9);
    fxt_set(p,"b2_curve",1); double broad = settled_gain_at(p,1200);
    fxt_set(p,"b2_curve",2); double tight = settled_gain_at(p,1200);
    BM_CHECK(tight < broad-2);
    fxt_set(p,"b2_q",6); BM_CHECK(settled_gain_at(p,1200) < tight-3);
    fxt_set(p,"b2_freq",2000); BM_CHECK_NEAR(settled_gain_at(p,2000),9,0.01);
    BM_CHECK(settled_gain_at(p,1000) < -17);
    fxt_set(p,"b2_type",7); BM_CHECK(settled_gain_at(p,2000) < -70);
    fxt_free(p);
}

BM_TEST(measured_stereo_spectra)
{
    enum { N = 16384 };
    bm_processor *p = fxt_make("contour",48000,2);
    BM_REQUIRE(p);
    float *l = fxt_alloc(N), *r = fxt_alloc(N);
    double hz = 96*48000.0/4096;
    fxt_sine(l,N,48000,hz,0.25);
    for (int i = 0; i < N; i++) r[i] = -l[i]; /* a mono sum would lose this */
    fxt_set(p,"b1_type",1); fxt_set(p,"b1_gain",-9); fxt_set(p,"b1_freq",(float)hz);
    p->vt->reset(p);
    bm_dynamics_meter m;
    for (int i = 0; i < N; i += 128) {
        float *io[] = {l+i,r+i};
        p->vt->process_metered(p,io,2,NULL,0,128,&m);
    }
    unsigned bin = (unsigned)round(log(hz/20)/log(1000)*(BM_SPECTRUM_BINS-1));
    BM_CHECK(m.spectrum.ready);
    BM_CHECK_NEAR(m.spectrum.level[0][bin]-96,-12,1);
    BM_CHECK_NEAR(m.spectrum.level[1][bin]-96,-21,1);
    BM_CHECK(m.spectrum.level[0][bin+10] < m.spectrum.level[0][bin]-30);
    float *io[] = {l,r};
    p->vt->process(p,io,2,128); /* closing the watch drops the old analysis */
    p->vt->process_metered(p,io,2,NULL,0,128,&m); BM_CHECK(!m.spectrum.ready);
    free(l); free(r); fxt_free(p);
}
BM_TEST(resolves_nearby_bass_tones)
{
    enum { N = 16384 };
    bm_processor *p = fxt_make("contour",48000,1);
    BM_REQUIRE(p);
    float *x = fxt_alloc(N), *y = fxt_alloc(N);
    const double df = 48000./8192;
    fxt_sine(x,N,48000,df*12,0.25); fxt_sine(y,N,48000,df*16,0.25);
    for (int i = 0; i < N; i++) x[i] += y[i];
    bm_dynamics_meter m;
    for (int i = 0; i < N; i += 128) {
        float *io[] = {x+i}; p->vt->process_metered(p,io,1,NULL,0,128,&m);
    }
    unsigned bins[3];
    for (int i = 0; i < 3; i++) bins[i] = (unsigned)round(log(df*(12+2*i)/20)/log(1000)*(BM_SPECTRUM_BINS-1));
    BM_REQUIRE(m.spectrum.ready);
    BM_CHECK(m.spectrum.level[0][bins[0]] > m.spectrum.level[0][bins[1]] + 12);
    BM_CHECK(m.spectrum.level[0][bins[2]] > m.spectrum.level[0][bins[1]] + 12);
    free(x); free(y); fxt_free(p);
}
BM_TEST_MAIN("Contour EQ",BM_CASE(response_and_audition),BM_CASE(focus_keeps_live_band_edits),
             BM_CASE(measured_stereo_spectra),BM_CASE(resolves_nearby_bass_tones))
