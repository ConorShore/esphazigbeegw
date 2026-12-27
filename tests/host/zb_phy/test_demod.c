// SPDX-License-Identifier: AGPL-3.0-or-later
/* Acceptance tests of the demodulator, docs/INTERFACES.md section 7.1. */
#include <math.h>

#include "refmod.h"
#include "zb_demod.h"
#include "zb_mod.h"
#include "zbtest.h"

enum { MAX = 200000 };
static float re[MAX], im[MAX];
static uint32_t words[MAX];
static zb_demod_t rx;

/* Records all events and checks everything that must hold for every one of them. */
static struct {
    zb_demod_event_t ev[1000];
    int n, sfd, end, good, abort;
    uint32_t fed;     /* position after the samples supplied so far */
    int late;         /* worst (fed - sample) minus the size of the present call */
    uint32_t call;
    zb_demod_ev_kind_t stop_at;
    bool stop, order_ok, latency_ok;
    int state, next;  /* 0 idle, 1 after SFD, 2 after PHR; next PSDU index */
    int len;
    uint8_t psdu[127];
} rec;

static bool on_event(void *ctx, const zb_demod_event_t *ev)
{
    CHECK(ctx == &rec);
    if (rec.n < 1000)
        rec.ev[rec.n++] = *ev;
    switch (ev->kind) {
    case ZB_DEMOD_EV_SFD:
        rec.order_ok &= rec.state == 0;
        rec.state = 1;
        rec.sfd++;
        break;
    case ZB_DEMOD_EV_PHR:
        rec.order_ok &= rec.state == 1 && ev->len >= 5 && ev->len <= 127;
        rec.state = 2;
        rec.next = 0;
        rec.len = ev->len;
        break;
    case ZB_DEMOD_EV_BYTE:
        rec.order_ok &= rec.state == 2 && ev->index == rec.next && ev->len == rec.len &&
                        ev->psdu[ev->index] == ev->value;
        rec.next++;
        break;
    case ZB_DEMOD_EV_END:
        rec.order_ok &= rec.state == 2 && rec.next == rec.len && ev->len == rec.len;
        rec.state = 0;
        rec.end++;
        rec.good += ev->fcs_ok;
        memcpy(rec.psdu, ev->psdu, ev->len);
        break;
    case ZB_DEMOD_EV_ABORT:
        rec.order_ok &= rec.state != 0;
        rec.state = 0;
        rec.abort++;
        break;
    default: /* there are no others */
        rec.order_ok = false;
        break;
    }
    /* No event may be held back: delivered by the call that supplies sample + LOOKAHEAD - 1. */
    if (ev->kind != ZB_DEMOD_EV_ABORT) {
        const int32_t behind = (int32_t)(rec.fed - rec.call - ev->sample);
        rec.latency_ok &= behind < (int32_t)ZB_DEMOD_LOOKAHEAD;
        rec.latency_ok &= (int32_t)(ev->sample - rec.fed) <= 8;
        if (behind > rec.late)
            rec.late = behind;
    }
    return !(rec.stop && ev->kind == rec.stop_at);
}

static void begin(void)
{
    memset(&rec, 0, sizeof rec);
    rec.order_ok = rec.latency_ok = true;
    rec.late = -100000;
    zb_demod_init(&rx, on_event, &rec);
}

static uint32_t feed(const uint32_t *w, uint32_t n, uint32_t pos)
{
    rec.call = n;
    rec.fed = pos + n;
    return zb_demod_feed(&rx, w, n, pos);
}
static void feed_blocks(const uint32_t *w, size_t n, uint32_t pos, uint32_t block)
{
    for (size_t k = 0; k < n; k += block) {
        const uint32_t m = n - k < block ? (uint32_t)(n - k) : block;
        CHECK_EQ(feed(w + k, m, pos + (uint32_t)k), m);
    }
}

/* Make samples of one frame; start is the true position of the first chip. */
static size_t make(const refmod_channel_t *ch, const uint8_t *psdu, uint8_t len, double start,
                   uint64_t *seed)
{
    uint8_t ppdu[133];
    const size_t octets = refmod_ppdu(ppdu, psdu, len);
    const size_t n = (size_t)start + octets * 512 + 1200;
    memset(re, 0, n * sizeof *re);
    memset(im, 0, n * sizeof *im);
    refmod_add(re, im, n, ppdu, octets, start);
    return refmod_receive(ch, re, im, n, words, seed);
}

/* Exactly one good frame with this content, all rules kept. */
static bool got(const uint8_t *psdu, uint8_t len)
{
    return rec.sfd == 1 && rec.end == 1 && rec.good == 1 && rec.abort == 0 && rec.order_ok &&
           rec.latency_ok && rec.len == len && !memcmp(rec.psdu, psdu, len);
}

static int worst_error;
static void check_positions(double start)
{
    int octet = 5;
    for (int k = 0; k < rec.n; k++) {
        const zb_demod_event_t *const e = &rec.ev[k];
        if (e->kind != ZB_DEMOD_EV_END && e->kind != ZB_DEMOD_EV_SFD)
            octet++;
        const int err = (int)lround(fabs(e->sample - (start + 512.0 * octet)));
        if (err > worst_error)
            worst_error = err;
    }
}

TEST(loopback_noiseless)
{
    static const uint8_t lens[3] = {5, 12, 127};
    static const double cfo[5] = {0, 100e3, -100e3, 200e3, -200e3};
    uint64_t seed = 1;
    uint8_t psdu[127];
    int bad = 0, late = -1000;
    worst_error = 0;
    for (int l = 0; l < 3; l++)
        for (int c = 0; c < 5; c++)
            for (int inv = 0; inv < 2; inv++)
                for (int phase = 0; phase < 16; phase++) {
                    refmod_random_psdu(psdu, lens[l], &seed);
                    const refmod_channel_t ch = {.amplitude = 150, .cfo_hz = cfo[c], .invert = inv,
                                                 .phase = phase};
                    const double start = 700 + phase * 0.5 + phase / 31.0;
                    const size_t n = make(&ch, psdu, lens[l], start, &seed);
                    begin();
                    feed_blocks(words, n, 0, 1024);
                    if (!got(psdu, lens[l]))
                        bad++;
                    check_positions(start);
                    late = rec.late > late ? rec.late : late;
                    REQUIRE(rec.n > 0);
                    CHECK_EQ(rec.ev[rec.n - 1].kind, ZB_DEMOD_EV_END);
                    CHECK_EQ(rec.ev[rec.n - 1].chip_err_x16, 0);
                    CHECK_EQ(rec.ev[rec.n - 1].lqi, 255);
                }
    printf("     480 frames, %d lost; worst position error %d samples\n", bad, worst_error);
    CHECK_EQ(bad, 0);
    CHECK(worst_error <= 8);
}

/* Our own modulator -> 2.5:1 resampler as in rcp_sim -> demodulator, every PSDU length. */
TEST(loopback_own_modulator_every_length)
{
    static zb_mod_lut_t lut;
    static uint32_t tx[171000];
    uint64_t seed = 2;
    int bad = 0;
    for (int len = 5; len <= 127; len++) {
        uint8_t psdu[127];
        refmod_random_psdu(psdu, (uint8_t)len, &seed);
        if (len == 5) { /* a real ACK */
            memcpy(psdu, (const uint8_t[]){0x12, 0x00, 0x5A, 0xF2, 0xCD}, 5);
        }
        zb_mod_wave_t wave;
        zb_mod_t mod;
        zb_mod_wave_init(&wave, 230, len & 1, &lut);
        REQUIRE(zb_mod_init(&mod, &wave, psdu, (uint8_t)len));
        const uint32_t total = zb_mod_samples(&mod) + 40;
        zb_mod_render(&mod, 0, tx, total);
        const uint32_t lead = 500 + (uint32_t)len;
        uint32_t n = 0;
        while (n < lead)
            words[n++] = 0;
        for (uint32_t m = 0; (5 * m + 1) / 2 < total; m++) {
            int32_t i0, q0, i1, q1;
            zb_port_tx_unpack(tx[5 * m / 2], &i0, &q0);
            zb_port_tx_unpack(tx[(5 * m + 1) / 2], &i1, &q1);
            words[n++] = zb_port_rx_word((i0 + i1) / 2, (q0 + q1) / 2, 0);
        }
        for (int k = 0; k < 40; k++)
            words[n++] = 0;
        begin();
        feed_blocks(words, n, 0xFFFFF000u, 1024); /* the sample counter wraps on the way */
        if (!got(psdu, (uint8_t)len))
            bad++;
        REQUIRE(rec.n > 0);
        const uint32_t end = 0xFFFFF000u + lead + 512u * (6u + (uint32_t)len);
        CHECK_NEAR((int32_t)(rec.ev[rec.n - 1].sample - end), 0, 8);
    }
    printf("     123 lengths, %d lost\n", bad);
    CHECK_EQ(bad, 0);
}

static zb_demod_event_t kept[1000];
TEST(block_sizes)
{
    uint64_t seed = 3;
    uint32_t r = 5;
    uint8_t psdu[40];
    refmod_random_psdu(psdu, 40, &seed);
    const refmod_channel_t ch = {.amplitude = 150, .cfo_hz = 80e3, .noise = 40};
    const size_t n = make(&ch, psdu, 40, 1234.4, &seed);
    begin();
    feed_blocks(words, n, 0, 1024);
    CHECK(got(psdu, 40));
    memcpy(kept, rec.ev, sizeof kept);
    const int count = rec.n;
    static const uint32_t sizes[8] = {1, 3, 7, 8, 64, 1000, 0, 0};
    for (int s = 0; s < 8; s++) {
        begin();
        if (sizes[s]) {
            feed_blocks(words, n, 0, sizes[s]);
        } else {
            for (size_t k = 0; k < n;) {
                uint32_t m = s == 6 ? zbtest_rand(&r) % 1500 : 1024;
                m = n - k < m ? (uint32_t)(n - k) : m;
                if (s == 7) { /* 1024 split at a random point */
                    const uint32_t part = zbtest_rand(&r) % (m + 1);
                    CHECK_EQ(feed(words + k, part, (uint32_t)k), part);
                    CHECK_EQ(feed(words + k + part, m - part, (uint32_t)k + part), m - part);
                } else {
                    CHECK_EQ(feed(words + k, m, (uint32_t)k), m);
                }
                k += m;
            }
        }
        CHECK_EQ(rec.n, count);
        CHECK_MEM(rec.ev, kept, (size_t)count * sizeof kept[0]);
        CHECK(rec.latency_ok && rec.order_ok);
        if (sizes[s] == 1)
            printf("     one sample at a time: event at most %d samples after its position\n",
                   rec.late + 1);
    }
}

/* The last block ends at zb_demod_frame_end() + LOOKAHEAD and must deliver END. */
TEST(end_in_the_cut_block)
{
    uint64_t seed = 4;
    uint8_t psdu[127];
    static const uint8_t lens[4] = {5, 9, 30, 127};
    for (int t = 0; t < 64; t++) {
        const uint8_t len = lens[t % 4];
        refmod_random_psdu(psdu, len, &seed);
        const refmod_channel_t ch = {.amplitude = 150, .noise = 60, .cfo_hz = -150e3 + 5e3 * t};
        const double start = 900 + 61.7 * t;
        const size_t n = make(&ch, psdu, len, start, &seed);
        begin();
        uint32_t pos = 0, end = 0;
        CHECK(!zb_demod_frame_end(&rx, &end));
        while (pos + 1024 < n && !rec.end) {
            uint32_t m = 1024;
            const bool cut = zb_demod_frame_end(&rx, &end) &&
                             (int32_t)(end + ZB_DEMOD_LOOKAHEAD - pos - m) <= 0;
            if (cut) {
                m = end + ZB_DEMOD_LOOKAHEAD - pos;
                CHECK_NEAR(end, start + 512.0 * (6 + len), 8);
                CHECK(zb_demod_in_frame(&rx));
            }
            feed(words + pos, m, pos);
            pos += m;
            if (cut)
                CHECK_EQ(rec.end, 1);
        }
        CHECK(got(psdu, len));
        CHECK(!zb_demod_in_frame(&rx));
        CHECK(!zb_demod_frame_end(&rx, &end));
    }
}

TEST(stop_and_resume)
{
    uint64_t seed = 5;
    uint8_t a[20], b[33], ppdu[133];
    refmod_random_psdu(a, 20, &seed);
    refmod_random_psdu(b, 33, &seed);
    const size_t n = 1000 + 26 * 512 + 39 * 512 + 1000;
    memset(re, 0, n * sizeof *re);
    memset(im, 0, n * sizeof *im);
    refmod_add(re, im, n, ppdu, refmod_ppdu(ppdu, a, 20), 1000);
    refmod_add(re, im, n, ppdu, refmod_ppdu(ppdu, b, 33), 1000 + 26 * 512);
    const refmod_channel_t ch = {.amplitude = 100, .cfo_hz = 50e3};
    refmod_receive(&ch, re, im, n, words, &seed);
    /* 0..3: stop at that kind; 4: at the last BYTE, so END is owed at the next call. */
    for (int kind = ZB_DEMOD_EV_SFD; kind <= ZB_DEMOD_EV_END; kind++) {
        begin();
        rec.stop = true;
        rec.stop_at = (zb_demod_ev_kind_t)kind;
        uint32_t pos = 0;
        int calls = 0, last = 0;
        while (pos < n && calls++ < 2000) {
            const uint32_t m = n - pos < 1024 ? (uint32_t)n - pos : 1024;
            const uint32_t used = feed(words + pos, m, pos);
            if (used < m) {
                REQUIRE(rec.n > last);
                CHECK_EQ(rec.ev[rec.n - 1].kind, kind);
            }
            last = rec.n;
            pos += used;
        }
        CHECK_EQ(rec.good, 2);
        CHECK_EQ(rec.sfd, 2);
        CHECK(rec.order_ok);
        CHECK_MEM(rec.psdu, b, 33);
        CHECK_EQ(rx.stats.good, 2);
        CHECK_EQ(rx.stats.sfd, 2);
    }
}

/* Remove or damage samples at every 1024-sample seam. */
static size_t seams(double amplitude, int garbage, int lost, uint8_t *psdu, double start,
                    uint64_t *seed)
{
    refmod_random_psdu(psdu, 127, seed);
    const refmod_channel_t ch = {.amplitude = amplitude, .cfo_hz = 70e3, .seam_garbage = garbage,
                                 .seam_drop = lost};
    return make(&ch, psdu, 127, start, seed);
}

/* The garbage is full scale, so at low amplitudes a few of its samples outweigh a symbol. At 1/64
 * of full scale about 0.2 % of such frames are lost (2 of 1000 measured), hence the one allowed. */
TEST(unannounced_seams)
{
    static const double amplitude[5] = {500, 150, 50, 20, 8};
    uint64_t seed = 6;
    uint8_t psdu[127];
    for (int a = 0; a < 5; a++) {
        int bad[2] = {0, 0};
        for (int t = 0; t < 40; t++)
            for (int kind = 0; kind < 2; kind++) {
                const size_t n = seams(amplitude[a], kind ? 0 : 16, kind ? 4 : 0, psdu,
                                       800 + 51.3 * t, &seed);
                begin();
                feed_blocks(words, n, 0, 1024);
                bad[kind] += !(rec.good == 1 && rec.order_ok && !memcmp(rec.psdu, psdu, 127));
            }
        printf("     amplitude %3.0f, lost of 40: %d with garbage, %d with missing samples\n",
               amplitude[a], bad[0], bad[1]);
        CHECK(bad[0] <= (amplitude[a] < 20));
        CHECK_EQ(bad[1], 0);
    }
}

TEST(announced_gaps)
{
    uint64_t seed = 7;
    uint8_t psdu[127];
    for (uint32_t gap = 1; gap <= 16; gap++) {
        const double start = 800 + 37.7 * gap;
        const size_t n = seams(150, 0, 0, psdu, start, &seed);
        begin();
        for (size_t k = 0; k < n; k += 1024) {
            const uint32_t m = n - k < 1024 ? (uint32_t)(n - k) : 1024;
            if (m > gap)
                CHECK_EQ(feed(words + k + gap, m - gap, (uint32_t)k + gap), m - gap);
        }
        CHECK(got(psdu, 127));
        CHECK_NEAR(rec.ev[rec.n - 1].sample, start + 133 * 512, 8);
    }
}

TEST(long_and_backward_gaps_abort)
{
    uint64_t seed = 8;
    uint8_t psdu[127];
    static const int32_t jumps[5] = {17, 100, 1 << 30, -1, -5000};
    for (int j = 0; j < 5; j++) {
        const size_t n = seams(150, 0, 0, psdu, 800, &seed);
        begin();
        feed_blocks(words, 30 * 1024, 0, 1024);
        CHECK(zb_demod_in_frame(&rx));
        const double good_end = rec.ev[rec.n - 1].sample;
        const uint32_t pos = 30 * 1024 + (uint32_t)jumps[j];
        feed(words + 30 * 1024, 1024, pos);
        CHECK_EQ(rec.abort, 1);
        CHECK_EQ(rec.ev[rec.n - 1].kind, ZB_DEMOD_EV_ABORT);
        CHECK_EQ(rec.ev[rec.n - 1].reason, ZB_DEMOD_ABORT_GAP);
        CHECK_NEAR(rec.ev[rec.n - 1].sample, good_end, 0);
        CHECK(!zb_demod_in_frame(&rx));
        CHECK_EQ(rx.stats.aborted, 1);
        /* The next frame is found. */
        const size_t m = seams(150, 0, 0, psdu, 800, &seed);
        feed_blocks(words, m, pos + 1024, 1024);
        CHECK_EQ(rec.good, 1);
        CHECK(!memcmp(rec.psdu, psdu, 127));
        (void)n;
    }
}

TEST(reset_during_frame)
{
    uint64_t seed = 9;
    uint8_t psdu[127];
    const size_t n = seams(150, 0, 0, psdu, 800, &seed);
    begin();
    zb_demod_reset(&rx);
    CHECK_EQ(rec.n, 0);
    feed_blocks(words, 20 * 1024, 0, 1024);
    zb_demod_reset(&rx);
    CHECK_EQ(rec.abort, 1);
    CHECK_EQ(rec.ev[rec.n - 1].reason, ZB_DEMOD_ABORT_RESET);
    zb_demod_reset(&rx);
    CHECK_EQ(rec.abort, 1);
    feed_blocks(words, n, 77, 1024);
    CHECK_EQ(rec.good, 1);
    CHECK_EQ(rx.stats.sfd, 2);
}

TEST(dc_clipping_level)
{
    static const struct {
        const char *name;
        refmod_channel_t ch;
    } cases[] = {{"DC 60 at 150", {.amplitude = 150, .dc_i = 60, .dc_q = -60, .cfo_hz = 90e3}},
                 {"DC 60, no offset", {.amplitude = 150, .dc_i = -60, .dc_q = -60}},
                 {"3x overdrive", {.amplitude = 1533, .cfo_hz = -120e3}},
                 {"3x overdrive, no offset", {.amplitude = 1533}},
                 {"5 LSB", {.amplitude = 5, .cfo_hz = 60e3}},
                 {"2 LSB", {.amplitude = 2, .cfo_hz = 60e3}},
                 {"2 LSB, DC 200", {.amplitude = 2, .dc_i = 200.3, .dc_q = 199.8, .cfo_hz = 60e3}}};
    uint64_t seed = 10;
    for (size_t c = 0; c < sizeof cases / sizeof cases[0]; c++) {
        int bad = 0;
        for (int t = 0; t < 32; t++) {
            uint8_t psdu[60];
            refmod_random_psdu(psdu, 60, &seed);
            refmod_channel_t ch = cases[c].ch;
            ch.invert = t & 1;
            ch.phase = t;
            const size_t n = make(&ch, psdu, 60, 1500 + 8.3 * t, &seed);
            begin();
            feed_blocks(words, n, 0, 1024);
            bad += !got(psdu, 60);
        }
        printf("     %-24s %d of 32 lost\n", cases[c].name, bad);
        CHECK_EQ(bad, 0);
    }
}

static int noisy(double snr, int frames, uint64_t *seed)
{
    int good = 0;
    begin();
    uint32_t pos = 0;
    for (int t = 0; t < frames; t++) {
        uint8_t psdu[20];
        refmod_random_psdu(psdu, 20, seed);
        const refmod_channel_t ch = {.amplitude = 150, .noise = refmod_noise_for(150, snr),
                                     .cfo_hz = 150e3 * (2 * refmod_uniform(seed) - 1),
                                     .invert = t & 1, .phase = t};
        const size_t n = make(&ch, psdu, 20, 1000 + 1024 * refmod_uniform(seed), seed);
        const int before = rec.good;
        feed_blocks(words, n, pos, 1024);
        good += rec.good == before + 1 && !memcmp(rec.psdu, psdu, 20);
        pos += (uint32_t)n;
        rec.n = 0;
    }
    return good;
}

TEST(sensitivity)
{
    uint64_t seed = 11;
    printf("     20-octet frames, random offset within +-150 kHz; received %%:");
    for (int snr = -6; snr <= 6; snr += 1)
        printf(" %+d:%.1f", snr, noisy(snr, 200, &seed) / 2.0);
    const int good = noisy(3, 1000, &seed);
    printf("\n     +3 dB: %d of 1000\n", good);
    CHECK(good >= 990);
}

TEST(noise_only)
{
    uint64_t seed = 12;
    static const float zero[1024];
    const refmod_channel_t ch = {.noise = 30};
    begin();
    for (uint32_t b = 0; b < 15625; b++) { /* one second */
        refmod_receive(&ch, zero, zero, 1024, words, &seed);
        feed(words, 1024, b * 1024);
        rec.n = 0;
    }
    printf("     one second of noise: %u locks, %d SFD events, %d good frames\n", rx.stats.sync,
           rec.sfd, rec.good);
    CHECK_EQ(rec.good, 0);
    CHECK(rec.sfd <= 5);
    CHECK(rec.order_ok);
    CHECK_EQ(rx.stats.sync > 0, true);
}

TEST(silence_and_tones)
{
    begin();
    memset(words, 0, 4096);
    for (uint32_t b = 0; b < 200; b++)
        feed(words, 1024, b * 1024);
    for (uint32_t b = 200; b < 2000; b++) { /* continuous wave, slowly swept */
        for (uint32_t k = 0; k < 1024; k++) {
            const double p = 2e-7 * pow(b * 1024.0 + k - 1.1e6, 2);
            words[k] = zb_port_rx_word((int)(400 * cos(p)), (int)(400 * sin(p)), 0);
        }
        feed(words, 1024, b * 1024);
    }
    CHECK_EQ(rec.sfd, 0);
}

TEST(bad_frames)
{
    uint64_t seed = 13;
    uint8_t psdu[127];
    const refmod_channel_t ch = {.amplitude = 150, .cfo_hz = 30e3};
    refmod_random_psdu(psdu, 25, &seed);
    psdu[9] ^= 1;
    size_t n = make(&ch, psdu, 25, 900, &seed);
    begin();
    feed_blocks(words, n, 0, 1024);
    CHECK_EQ(rec.end, 1);
    CHECK_EQ(rec.good, 0);
    CHECK_EQ(rec.ev[rec.n - 1].lqi, 255);
    CHECK_EQ(rx.stats.bad_fcs, 1);
    static const uint8_t phr[5] = {0, 4, 128, 200, 255};
    for (int k = 0; k < 5; k++) {
        uint8_t ppdu[133] = {0, 0, 0, 0, 0xA7, phr[k], 1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
        n = 900 + 16 * 512 + 100;
        memset(re, 0, n * sizeof *re);
        memset(im, 0, n * sizeof *im);
        refmod_add(re, im, n, ppdu, 16, 900);
        refmod_receive(&ch, re, im, n, words, &seed);
        begin();
        feed_blocks(words, n, 0, 1024);
        CHECK_EQ(rec.sfd, 1);
        CHECK_EQ(rec.abort, 1);
        CHECK_EQ(rec.n, 2);
        CHECK_EQ(rec.ev[1].reason, ZB_DEMOD_ABORT_BAD_PHR);
        CHECK_NEAR(rec.ev[1].sample, 900 + 5 * 512, 8);
    }
}

TEST(lqi_falls_with_noise)
{
    uint64_t seed = 14;
    int last = 1000;
    for (int snr = 6; snr >= -3; snr -= 3) {
        uint32_t sum = 0;
        int frames = 0;
        for (int t = 0; t < 20; t++) {
            uint8_t psdu[100];
            refmod_random_psdu(psdu, 100, &seed);
            const refmod_channel_t ch = {.amplitude = 150, .noise = refmod_noise_for(150, snr)};
            const size_t n = make(&ch, psdu, 100, 900 + t, &seed);
            begin();
            feed_blocks(words, n, 0, 1024);
            if (rec.end) {
                sum += rec.ev[rec.n - 1].lqi;
                CHECK_EQ(rec.ev[rec.n - 1].lqi,
                         zb_lqi_from_chip_err(rec.ev[rec.n - 1].chip_err_x16));
                frames++;
            }
        }
        REQUIRE(frames >= 19);
        const int mean = (int)sum / frames;
        printf("     LQI at %+d dB: %d\n", snr, mean);
        CHECK(mean < last || mean == 255);
        last = mean;
    }
    CHECK(last < 235);
}

/* Random words, sizes, jumps, stops and resets: rules hold, sanitizers stay silent. */
TEST(fuzz)
{
    uint32_t r = 15;
    uint64_t seed = 15;
    uint8_t psdu[127];
    begin();
    uint32_t pos = 0;
    for (int t = 0; t < 300; t++) {
        const uint8_t len = (uint8_t)(5 + zbtest_rand(&r) % 60);
        refmod_random_psdu(psdu, len, &seed);
        const refmod_channel_t ch = {.amplitude = 1 + zbtest_rand(&r) % 3000,
                                     .noise = zbtest_rand(&r) % 300,
                                     .cfo_hz = (double)(zbtest_rand(&r) % 800000) - 400e3,
                                     .dc_i = (double)(zbtest_rand(&r) % 1000) - 500,
                                     .seam_garbage = (int)(zbtest_rand(&r) % 200)};
        const size_t n = make(&ch, psdu, len, 900, &seed);
        rec.stop = zbtest_rand(&r) % 2;
        rec.stop_at = (zb_demod_ev_kind_t)(zbtest_rand(&r) % 5);
        for (size_t k = 0; k < n;) {
            uint32_t m = zbtest_rand(&r) % 3000;
            m = n - k < m ? (uint32_t)(n - k) : m;
            const uint32_t used = feed(words + k, m, pos);
            CHECK(used <= m);
            k += used;
            pos += used;
            rec.n = 0;
            const uint32_t dice = zbtest_rand(&r) % 100;
            if (dice < 5)
                pos += zbtest_rand(&r) % 40;
            else if (dice == 5)
                pos = zbtest_rand(&r);
            else if (dice == 6)
                zb_demod_reset(&rx);
        }
    }
    CHECK(rec.order_ok);
}

ZBTEST_MAIN()
