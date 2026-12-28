// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * Receive samples into the demodulator of zb_phy, and what it makes of them into zb_mac.
 *
 * Input: control octet, then by its bit 0
 *   0  one frame through the modulator and channel model of the unit tests (zb_phy/refmod.c):
 *      amplitude, noise, carrier offset, DC, start phase, seed (one octet each), PHR octet, count of PSDU octets, PSDU
 *   1  samples written out: (repeat, I, Q) in three octets each
 * then how the samples are handed over: pairs (operation, argument), see hand_over(). What is left goes in
 * blocks of 1,024.
 *   control: bit 1 inverted spectrum, bit 2 good FCS, bits 3-5 the callback stops the call at this event
 *
 * Checks: the sanitizers, with every run of samples in a block of its exact size; order and content of the
 * events as zb_demod.h gives them; a frame reported as good has a good FCS.
 */
#include "fuzz.h"
#include "refmod.h"
#include "zb_demod.h"
#include "zb_mac_rx.h"

enum { SAMPLES = 300 + 133 * 512 + 400 };
static uint32_t words[SAMPLES];
static zb_demod_t rx;

static struct {
    int state; /* 0 idle, 1 after SFD, 2 after PHR */
    unsigned next, len, stop_at;
    zb_mac_rx_t mac;
    zb_mac_rx_cfg_t cfg;
} rec;

static bool on_event(void *ctx, const zb_demod_event_t *ev)
{
    FUZZ_CHECK(ctx == &rec);
    switch (ev->kind) {
    case ZB_DEMOD_EV_SFD:
        FUZZ_CHECK(rec.state == 0);
        rec.state = 1;
        break;
    case ZB_DEMOD_EV_PHR:
        FUZZ_CHECK(rec.state == 1 && ev->len >= ZB_PSDU_MIN && ev->len <= ZB_PSDU_MAX);
        rec.state = 2;
        rec.next = 0;
        rec.len = ev->len;
        zb_mac_rx_begin(&rec.mac, &rec.cfg, ev->len);
        break;
    case ZB_DEMOD_EV_BYTE:
        FUZZ_CHECK(rec.state == 2 && ev->index == rec.next && rec.next < rec.len);
        FUZZ_CHECK(ev->len == rec.len && ev->psdu[ev->index] == ev->value);
        rec.next++;
        (void)zb_mac_rx_byte(&rec.mac, ev->value);
        break;
    case ZB_DEMOD_EV_END:
        FUZZ_CHECK(rec.state == 2 && rec.next == rec.len && ev->len == rec.len);
        FUZZ_CHECK(ev->fcs_ok == (zb_fcs16(ev->psdu, ev->len) == 0));
        FUZZ_CHECK(ev->lqi == zb_lqi_from_chip_err(ev->chip_err_x16));
        rec.state = 0;
        FUZZ_CHECK(zb_mac_rx_end(&rec.mac, ev->fcs_ok)->ack != ZB_DECISION_PENDING);
        break;
    case ZB_DEMOD_EV_ABORT:
        FUZZ_CHECK(rec.state != 0);
        rec.state = 0;
        break;
    default: FUZZ_CHECK(false); break; /* a kind that the header does not have */
    }
    return (unsigned)ev->kind != rec.stop_at;
}

/* Samples of one frame. The number of octets on air is free of what the PHR says. */
static size_t modulate(fuzz_in_t *in, uint8_t control)
{
    static float re[SAMPLES], im[SAMPLES];
    const double amplitude = 4.0 * fuzz_u8(in), noise = fuzz_u8(in);
    const refmod_channel_t ch = {
        .amplitude = amplitude,
        .noise = noise,
        .cfo_hz = 2000.0 * (int8_t)fuzz_u8(in),
        .dc_i = (int8_t)fuzz_u8(in),
        .invert = control & 2u,
    };
    const double start = 200.0 + fuzz_u8(in) / 16.0;
    uint64_t seed = 1u + fuzz_u8(in);
    const uint8_t phr = fuzz_u8(in);
    uint8_t len = fuzz_u8(in) & 0x7Fu, psdu[127], ppdu[133];
    fuzz_bytes(in, psdu, len);
    if ((control & 4u) && len >= ZB_FCS_LEN)
        zb_psdu_set_fcs(psdu, len);
    const size_t octets = refmod_ppdu(ppdu, psdu, len);
    ppdu[5] = phr;
    const size_t n = (size_t)start + octets * 512 + 400;
    memset(re, 0, n * sizeof *re);
    memset(im, 0, n * sizeof *im);
    refmod_add(re, im, n, ppdu, octets, start);
    return refmod_receive(&ch, re, im, n, words, &seed);
}

static size_t written_out(fuzz_in_t *in)
{
    size_t n = 0;
    while (in->left > 32 && n < SAMPLES) { /* the rest is for hand_over() */
        const size_t repeat = 1u + fuzz_u8(in) % 64u;
        const uint32_t i = fuzz_u8(in), q = fuzz_u8(in);
        for (size_t k = 0; k < repeat && n < SAMPLES; k++)
            words[n++] = zb_port_rx_word((int32_t)(i << 2) - 512, (int32_t)(q << 2) - 512, i);
    }
    return n;
}

static uint32_t feed(size_t at, size_t n, uint32_t pos)
{
    uint32_t *exact = fuzz_alloc(n * sizeof *exact);
    if (n)
        memcpy(exact, words + at, n * sizeof *exact);
    const uint32_t used = zb_demod_feed(&rx, exact, (uint32_t)n, pos);
    free(exact);
    FUZZ_CHECK(used <= n && (used == n || rec.stop_at <= ZB_DEMOD_EV_ABORT));
    FUZZ_CHECK(zb_demod_in_frame(&rx) == (rec.state != 0));
    uint32_t end;
    if (zb_demod_frame_end(&rx, &end))
        FUZZ_CHECK(rec.state == 2);
    return used;
}

static void hand_over(fuzz_in_t *in, size_t n)
{
    uint32_t pos = (uint32_t)fuzz_u8(in) << 24; /* the position wraps in half of all runs near 2^32 */
    pos -= 0x2000u;
    size_t at = 0;
    while (at < n) {
        size_t run = 1024;
        if (in->left) {
            const uint8_t op = fuzz_u8(in), arg = fuzz_u8(in);
            switch (op % 8u) {
            case 0: run = arg; break;
            case 1: run = 8u * arg; break;
            case 2: run = 64u * arg; break;
            case 3: /* announced gap: samples lost */
                at += arg;
                pos += arg;
                break;
            case 4: pos -= arg; break; /* backwards */
            case 5: /* not announced: lost at a bank seam */ at += arg % 8u; break;
            case 6: /* garbage */
                for (size_t k = 0; k < arg && at + k < n; k++)
                    words[at + k] = (uint32_t)(k * 0x9E3779B1u) ^ (uint32_t)op << 13;
                break;
            default: zb_demod_reset(&rx); FUZZ_CHECK(rec.state == 0); break;
            }
        }
        if (at >= n)
            break;
        if (run > n - at)
            run = n - at;
        const uint32_t used = feed(at, run, pos);
        at += used;
        pos += used;
    }
    zb_demod_reset(&rx);
    FUZZ_CHECK(rec.state == 0 && !zb_demod_in_frame(&rx));
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static zb_srcmatch_t match;
    fuzz_in_t in = {data, size};
    const uint8_t control = fuzz_u8(&in);
    zb_srcmatch_init(&match);
    memset(&rec, 0, sizeof rec);
    rec.cfg = (zb_mac_rx_cfg_t){.rx_on = true, .pan_id = 0x1062, .srcmatch = &match};
    rec.stop_at = control >> 3 & 7u; /* 5 to 7: never */
    memset(&rx, 0xA5, sizeof rx);
    zb_demod_init(&rx, on_event, &rec);
    const size_t n = control & 1u ? written_out(&in) : modulate(&in, control);
    hand_over(&in, n);
    return 0;
}
