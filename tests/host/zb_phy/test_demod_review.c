// SPDX-License-Identifier: AGPL-3.0-or-later
/* Adversarial tests of the demodulator, beyond the acceptance list: overflow, near and far
 * transmitters, turnaround, clock error, awkward payloads, interrupted calls. */
#include <math.h>

#include "refmod.h"
#include "zb_demod.h"
#include "zbtest.h"

enum { MAX = 160000 };
static float re[MAX], im[MAX];
static uint32_t words[MAX];
static zb_demod_t rx;

static struct {
    int sfd, end, good, abort, state, next, len;
    bool order_ok, stop;
    uint32_t end_sample;
    uint8_t psdu[127];
} rec;

static bool on_event(void *ctx, const zb_demod_event_t *ev)
{
    (void)ctx;
    switch (ev->kind) {
    case ZB_DEMOD_EV_SFD:
        rec.order_ok &= rec.state == 0;
        rec.state = 1;
        rec.sfd++;
        break;
    case ZB_DEMOD_EV_PHR:
        rec.order_ok &= rec.state == 1;
        rec.state = 2;
        rec.next = 0;
        rec.len = ev->len;
        break;
    case ZB_DEMOD_EV_BYTE:
        rec.order_ok &= rec.state == 2 && ev->index == rec.next++;
        break;
    case ZB_DEMOD_EV_END:
        rec.order_ok &= rec.state == 2 && rec.next == rec.len;
        rec.state = 0;
        rec.end++;
        if (ev->fcs_ok) {
            rec.good++;
            rec.end_sample = ev->sample;
            memcpy(rec.psdu, ev->psdu, ev->len);
        }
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
    return !rec.stop;
}

static void begin(void)
{
    memset(&rec, 0, sizeof rec);
    rec.order_ok = true;
    zb_demod_init(&rx, on_event, NULL);
}

static void clear(void)
{
    memset(re, 0, sizeof re);
    memset(im, 0, sizeof im);
}

/* Add a frame with its own level, carrier and clock (ppm fast). start may be negative. */
static void add(const uint8_t *psdu, uint8_t len, double start, double amp, double cfo, double ppm)
{
    uint8_t ppdu[133];
    const size_t octets = refmod_ppdu(ppdu, psdu, len);
    const double stop = start + (double)octets * 512 + 30;
    const double first = ceil(start);
    for (int k = start > 0 ? (int)first : 0; k < MAX && k < stop; k++) {
        double i, q;
        refmod_iq(ppdu, octets, (k - start) * (1 + ppm * 1e-6) / 8, &i, &q);
        const double p = 0.7 + 6.283185307 * cfo / 16e6 * k;
        re[k] += (float)(amp * (i * cos(p) - q * sin(p)));
        im[k] += (float)(amp * (i * sin(p) + q * cos(p)));
    }
}

static void receive(size_t n, double noise, double dc, uint64_t *seed)
{
    const refmod_channel_t ch = {.amplitude = 1, .noise = noise, .dc_i = dc, .dc_q = -dc};
    refmod_receive(&ch, re, im, n, words, seed);
}

static void feed_all(size_t n, uint32_t pos)
{
    for (size_t k = 0; k < n; k += 1024) {
        const uint32_t m = n - k < 1024 ? (uint32_t)(n - k) : 1024;
        CHECK_EQ(zb_demod_feed(&rx, words + k, m, pos + (uint32_t)k), m);
    }
}

/* A weak signal on a DC offset at one end of the range, garbage at the other: the largest numbers
 * the arithmetic can meet. The sanitizer is the judge. */
TEST(opposite_extremes)
{
    uint64_t seed = 21;
    begin();
    for (int t = 0; t < 1500; t++) {
        const uint8_t len = (uint8_t)(5 + t % 50);
        const size_t n = (6u + len) * 512u + 2500;
        const double amp = 1 + 4 * refmod_uniform(&seed);
        const int si = t & 1 ? 1 : -1, sq = t & 2 ? 1 : -1;
        uint8_t psdu[127];
        refmod_random_psdu(psdu, len, &seed);
        memset(re, 0, n * sizeof *re);
        memset(im, 0, n * sizeof *im);
        add(psdu, len, 1100, amp, 4e5 * (refmod_uniform(&seed) - 0.5), 0);
        const refmod_channel_t ch = {.amplitude = 1, .dc_i = si * (511 - amp), .dc_q = sq * (511 - amp)};
        refmod_receive(&ch, re, im, n, words, &seed);
        const double rate = 0.01 * (t % 5) * (t % 5);
        for (size_t k = 2200; k < n; k++)
            if (refmod_uniform(&seed) < rate)
                for (size_t end = k + 4 + (size_t)(40 * refmod_uniform(&seed)); k < n && k < end; k++)
                    words[k] = zb_port_rx_word(si > 0 ? -512 : 511, sq > 0 ? -512 : 511, 0);
        zb_demod_reset(&rx);
        feed_all(n, 0);
    }
    CHECK(rec.order_ok);
    CHECK(rec.good >= 200); /* the undamaged fifth at least mostly arrives */
}

/* The level jumps in the middle of a frame (gain control). Up to 4x must be survived; after any
 * jump the next frame must be found. */
TEST(gain_steps)
{
    static const double factor[7] = {0.05, 0.1, 0.5, 2, 4, 10, 40};
    uint64_t seed = 22;
    for (int f = 0; f < 7; f++)
        for (int at = 300; at < 9000; at += 443) {
            uint8_t a[40], b[40];
            refmod_random_psdu(a, 40, &seed);
            refmod_random_psdu(b, 40, &seed);
            clear();
            add(a, 40, 2000, 20, 40e3, 0);
            for (int k = 2000 + at; k < 30000; k++) {
                re[k] *= (float)factor[f];
                im[k] *= (float)factor[f];
            }
            /* No earlier than the end of the longest frame a damaged PHR could announce. */
            const double second = 2000 + 133 * 512 + 3072;
            add(b, 40, second, 20, 40e3, 0);
            const size_t n = (size_t)second + 46 * 512 + 600;
            receive(n, factor[f] < 1 ? 0.1 : 1, 0, &seed);
            begin();
            feed_all(n, 0);
            CHECK(rec.order_ok);
            CHECK(rec.good >= 1 && !memcmp(rec.psdu, b, 40));
            if (factor[f] <= 4)
                CHECK_EQ(rec.good, 2);
        }
}

/* A data frame and, 192 us later, the ACK of a station that is up to 40 dB stronger or weaker and
 * has another carrier: received without a reset. */
TEST(near_far_turnaround)
{
    static const double level[5] = {5, 15, 50, 160, 500};
    uint64_t seed = 23;
    int bad = 0;
    for (int a = 0; a < 5; a++)
        for (int b = 0; b < 5; b++)
            for (int t = 0; t < 8; t++) {
                uint8_t data[30], ack[5] = {0x02, 0x00, (uint8_t)(t * 31 + a * 5 + b)};
                refmod_random_psdu(data, 30, &seed);
                zb_psdu_set_fcs(ack, 5);
                const double start = 1500 + 37.7 * t, second = start + 36 * 512 + 3072;
                const size_t n = (size_t)second + 11 * 512 + 40;
                clear();
                add(data, 30, start, level[a], 20e3 * (t - 4), 0);
                add(ack, 5, second, level[b], -25e3 * (t - 3), 0);
                receive(n, 1.5, 3, &seed);
                begin();
                feed_all(n, 0xFFFF8000u);
                const bool ok = rec.good == 2 && rec.order_ok && !memcmp(rec.psdu, ack, 5);
                bad += !ok;
                if (ok)
                    CHECK_NEAR((int32_t)(rec.end_sample - 0xFFFF8000u), second + 11 * 512, 8);
            }
    printf("     %d of 200 pairs damaged\n", bad);
    CHECK_EQ(bad, 0);
}

/* Reception starts inside a strong frame of somebody else, or directly at a frame after our own
 * transmission (no time to settle, large DC offset). */
TEST(joining_late)
{
    uint64_t seed = 24;
    int bad = 0;
    for (int t = 0; t < 40; t++) {
        uint8_t other[100], psdu[20];
        refmod_random_psdu(other, 100, &seed);
        refmod_random_psdu(psdu, 20, &seed);
        clear();
        const double end = 3000 + 700 * t, start = end + 3072;
        add(other, 100, end - 106 * 512, 400, 50e3, 0);
        add(psdu, 20, start, 10, -50e3, 0);
        size_t n = (size_t)start + 26 * 512 + 40;
        receive(n, 2, 4, &seed);
        begin();
        feed_all(n, 0);
        bad += !(rec.good >= 1 && !memcmp(rec.psdu, psdu, 20));
        clear();
        add(psdu, 20, t * 6.4, 20, 50e3, 0);
        n = 26 * 512 + 300;
        receive(n, 3, 200, &seed);
        begin();
        feed_all(n, 0);
        CHECK(rec.good == 1 && !memcmp(rec.psdu, psdu, 20));
    }
    CHECK(bad <= 1); /* payload can look like preamble and SFD, see the next test */
}

/* Only payload, no start of a frame: how often do 256 random symbols pass for preamble and SFD? The
 * limit is 10 %; the reference receiver has 3 %, and 29 % were seen with too lax a rule. */
TEST(payload_mistaken_for_a_start)
{
    static const double noise[3] = {5, 20, 70};
    uint64_t seed = 29;
    for (int s = 0; s < 3; s++) {
        int hits = 0;
        for (int t = 0; t < 500; t++) {
            uint8_t octets[128];
            for (int k = 0; k < 128; k++)
                octets[k] = (uint8_t)(refmod_uniform(&seed) * 256);
            memset(re, 0, 65536 * sizeof *re);
            memset(im, 0, 65536 * sizeof *im);
            refmod_add(re, im, 65536, octets, 128, 0);
            const refmod_channel_t ch = {.amplitude = 100, .noise = noise[s], .cfo_hz = 5e4,
                                         .phase = t, .invert = t & 1};
            refmod_receive(&ch, re, im, 65536, words, &seed);
            begin();
            feed_all(65536, 0);
            hits += rec.sfd > 0;
        }
        printf("     noise %.0f: false start in %d of 500 stretches\n", noise[s], hits);
        CHECK(hits <= 50);
    }
}

/* 802.15.4 allows +-40 ppm at each end. Over the longest frame that is more than half a chip. */
TEST(clock_error)
{
    uint64_t seed = 25;
    for (int ppm = -80; ppm <= 80; ppm += 40) {
        int bad = 0;
        for (int t = 0; t < 50; t++) {
            uint8_t psdu[127];
            refmod_random_psdu(psdu, 127, &seed);
            clear();
            const double start = 1500 + 21.3 * t;
            add(psdu, 127, start, 100, 2450.0 * ppm, ppm);
            const size_t n = (size_t)start + 133 * 512 + 60;
            receive(n, refmod_noise_for(100, 6), 0, &seed);
            begin();
            feed_all(n, 0);
            if (rec.good != 1 || memcmp(rec.psdu, psdu, 127) != 0)
                bad++;
            else
                CHECK_NEAR(rec.end_sample, start + 133 * 512 / (1 + ppm * 1e-6), 8);
        }
        CHECK_EQ(bad, 0);
    }
}

/* Payloads without variety, and one full of preambles, SFDs and headers. */
TEST(awkward_payloads)
{
    static const uint8_t trap[8] = {0, 0, 0, 0, 0xA7, 9, 0x41, 0x88};
    uint64_t seed = 26;
    int bad = 0;
    for (int v = 0; v < 257; v++) {
        uint8_t psdu[127];
        for (int k = 0; k < 125; k++)
            psdu[k] = v == 256 ? trap[k % 8] : (uint8_t)v;
        zb_psdu_set_fcs(psdu, 127);
        clear();
        add(psdu, 127, 1500 + v, 100, 1500.0 * (v - 128), 0);
        const size_t n = 1500 + (size_t)v + 133 * 512 + 40;
        receive(n, 70, v & 1 ? 40 : 0, &seed);
        begin();
        feed_all(n, 0);
        bad += !(rec.good == 1 && rec.sfd == 1 && !memcmp(rec.psdu, psdu, 127));
    }
    CHECK_EQ(bad, 0);
}

/* Every event stops the call, while announced gaps fall on every position in a symbol, so that
 * events also occur inside the bridged gap. */
TEST(stops_and_gaps_together)
{
    uint64_t seed = 27;
    for (uint32_t shift = 0; shift < 256; shift += 5) {
        uint8_t psdu[24];
        refmod_random_psdu(psdu, 24, &seed);
        clear();
        add(psdu, 24, 1500, 100, 30e3, 0);
        const uint32_t n = 1500 + 30 * 512 + 600;
        receive(n, 5, 0, &seed);
        begin();
        rec.stop = true;
        uint32_t pos = 0, calls = 0;
        while (pos < n && calls < 5000) {
            /* Samples [cut, cut + 16) are missing in every stretch of 1024. */
            uint32_t end = pos - (pos + shift) % 1024 + 1024;
            end = end > n ? n : end;
            if ((pos + shift) % 1024 < 16) {
                pos += 16 - (pos + shift) % 1024;
                continue;
            }
            uint32_t used = 0;
            while (pos + used < end && calls++ < 5000)
                used += zb_demod_feed(&rx, words + pos + used, end - pos - used, pos + used);
            pos += used;
        }
        CHECK(calls < 5000);
        CHECK(rec.good == 1 && rec.order_ok && !memcmp(rec.psdu, psdu, 24));
        CHECK_EQ(rec.sfd, 1);
        CHECK_NEAR(rec.end_sample, 1500 + 30 * 512, 8);
    }
}

/* Reset at any point: at most one ABORT, and a frame that follows at once is received. */
TEST(reset_anywhere)
{
    uint64_t seed = 28;
    uint8_t psdu[9];
    refmod_random_psdu(psdu, 9, &seed);
    clear();
    add(psdu, 9, 700, 100, -60e3, 0);
    const uint32_t n = 700 + 15 * 512 + 40;
    receive(n, 10, 0, &seed);
    for (uint32_t cut = 0; cut <= n; cut += 37) {
        begin();
        zb_demod_feed(&rx, words, cut, 5);
        const bool busy = zb_demod_in_frame(&rx);
        const int before = rec.good;
        zb_demod_reset(&rx);
        CHECK_EQ(rec.abort, busy);
        CHECK(!zb_demod_in_frame(&rx));
        feed_all(n, 1u << 31);
        CHECK_EQ(rec.good, before + 1);
        CHECK(rec.order_ok);
    }
}

ZBTEST_MAIN()
