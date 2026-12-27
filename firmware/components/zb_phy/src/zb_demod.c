// SPDX-License-Identifier: AGPL-3.0-or-later AND MIT
/*
 * zb_demod.c - symbol-coherent streaming O-QPSK receiver. Contract: zb_demod.h.
 *
 * O-QPSK with half-sine pulses: at the peak of chip c's pulse the other arm is zero, so one complex
 * value per chip period, z[c] = A * e^(j*phi) * (+-1 for even c, +-j for odd c), carries it all.
 *
 *   window   z = sum of the middle samples of a chip's 8, minus DC: 4 of them, or 6 with
 *            ZB_DEMOD_TAPS=6, which is about 1.5 dB more sensitive but exceeds the cycle budget.
 *            (All 8 would add interference between chips.) "mid" windows lie half a chip earlier
 *            and serve the search and the timing.
 *   SEARCH   for both half-chip phases: sign of the phase step between neighbouring chips,
 *            averaged with the same chip of earlier symbols (the preamble repeats every 32 chips),
 *            compared with the preamble code. Signs only, so it needs no level and garbage is
 *            harmless.
 *   TRAIN    remaining preamble and SFD: estimate level, carrier offset and timing.
 *   DATA     rotate every z by the carrier offset, correlate with the 16 sequences, take the
 *            largest magnitude. No carrier phase is needed. An early/late comparison on the decided
 *            symbol moves the chip clock by whole samples between symbols.
 *
 * The work is split into short passes over arrays instead of one loop per sample: each pass then
 * fits the 16 registers of an Xtensa window.
 *
 * A spectrally inverted signal swaps symbols s and s ^ 8. "Observed" symbols below are what the
 * correlator sees; `flip` (0 or 8) converts them.
 *
 * Garbage samples (a bank seam, an impulse) can be a hundred times stronger than the signal. The
 * search looks at signs only; afterwards, chips far above the frame's level are blanked.
 *
 * Complex chip values are packed as re * 65536 + im in one word, exact modulo 2^32 as long as both
 * parts fit 16 bits, so that a complex addition is one instruction.
 *
 * The transition codes, the two-phase preamble search with its 12-bit prefix table and the general
 * streaming structure are adapted from daniloc/esp32s3-zigbee-sdr src/live.h and src/phy.h, MIT
 * License, Copyright (c) 2026 Danilo Campos. zb_demod_ref.c is a plain port of that receiver.
 */
#include "zb_demod_variant.h"

#if ZB_DEMOD_VARIANT == ZB_DEMOD_VARIANT_COHERENT

#include <string.h>

/* Tuning. Values chosen with tests/host/zb_phy/bench, see docs/measurements/phy-bench.md. */
#ifndef ZB_DEMOD_SYNC_ERRORS
#define ZB_DEMOD_SYNC_ERRORS 5 /* of 31 averaged preamble transitions */
#endif
#ifndef ZB_DEMOD_QUALITY_8
#define ZB_DEMOD_QUALITY_8 2 /* min. |S|^2 / (32 * sum |z|^2) of a training symbol, in 1/16 */
#endif
#ifndef ZB_DEMOD_SFD_EXTRA
#define ZB_DEMOD_SFD_EXTRA 2u /* added to that for the second SFD symbol */
#endif
#ifndef ZB_DEMOD_SEARCH_PHASES
/* 2: watch both half-chip phases. 1: in turn, 32 chips each: 20 % cheaper, 2 dB less sensitive. */
#define ZB_DEMOD_SEARCH_PHASES 2
#endif
#ifndef ZB_DEMOD_TAPS
#define ZB_DEMOD_TAPS 4 /* samples per chip used: 4 or 6 */
#endif

/* Hot loops stay functions of their own: inlined into one, they run out of registers. */
#define HOT __attribute__((noinline))

#ifndef ZB_DEMOD_TRACK_JUMP
#define ZB_DEMOD_TRACK_JUMP 8 /* timing errors from here on (1/8 sample) are corrected at once */
#endif
#ifndef ZB_DEMOD_SETTLED
/* How far the averages must have moved towards the preamble (0..32768) if the SFD follows directly
 * after the lock: see long_preamble(). 0 turns the check off. */
#define ZB_DEMOD_SETTLED 9500
#endif
#define MAX_BRIDGED_GAP 16u
#define MAX_PREAMBLE 10u   /* symbols in TRAIN before giving up */
#define WINDOW_LEAD 4u     /* a chip's 8-sample window ends this far after the nominal boundary */

enum { SEARCH, TRAIN_PREAMBLE, TRAIN_SFD, DATA };

/** Sums over the samples of one chip, on time and half a chip early. */
typedef struct {
    int32_t on_i, on_q, mid_i, mid_q;
} window_t;

typedef struct {
    /* --- stream position --- */
    uint32_t expect;    /* first_sample expected in the next call */
    uint32_t chip_pos;  /* sample position where the next chip window starts */
    uint32_t fill;      /* samples in carry[] */
    uint32_t skip;      /* samples to drop before the next chip */
    int32_t step;       /* requested move of the chip clock, applied after the current chip */
    bool started;
    uint8_t state;
    bool clean; /* the preamble was found with at most one wrong transition */
    bool lock_mid; /* found on the mid windows */
    uint8_t lock_column; /* of average[]: the last transition before the lock */
    /* --- front end --- */
    int32_t dc_i, dc_q; /* DC offset of one sample, times 1024 */
    int32_t sum_i, sum_q; /* of the on-time windows since the last update */
    uint32_t dc_age;
    int32_t half_i, half_q; /* second half of the previous window; I times 1024 */
    /* --- search --- */
    uint32_t reg_on, reg_mid;
    /* --- frame --- */
    uint32_t k; /* chips in window[]: of the current symbol, or modulo 32 while searching */
    uint32_t flip;
    uint32_t trained;    /* symbols used for training */
    int32_t theta;       /* carrier phase per chip, 2^32 = one turn */
    uint32_t upper;      /* always 0xffff0000, see rotate() */
    int32_t theta_error; /* theta minus the value in phasor[] */
    int32_t half_gain;   /* 2 * log2 of the scale of the phasors */
    uint32_t usual_power; /* |correlation|^2 of recent symbols */
    uint32_t bias, outside; /* range check of packed values: ((v + bias) & outside) != 0 */
    int32_t timing;      /* filtered timing error, 1/8 sample, positive = signal is later */
    uint32_t nibble;     /* symbols since the SFD */
    uint32_t len, crc, errors;
    uint32_t last_good;  /* boundary after the last good octet */
    bool end_pending;    /* END still to be delivered (callback stopped at the last BYTE) */
    uint32_t end_sample;
    uint8_t low;
    /* --- larger arrays --- */
    uint32_t carry[8];
    uint32_t average[32]; /* two 16-bit averages each: [31:16] on time, [15:0] mid */
#if ZB_DEMOD_SEARCH_PHASES == 1
    uint32_t average_mid[32]; /* then average[] is one 32-bit average, on time */
    uint32_t turn;
#endif
    window_t window[33];  /* SEARCH, first TRAIN symbol: [1 + n] = chip n, [0] = the one before */
    uint32_t chip[64];    /* rotated, packed: [0..31] on time; [32 + n], n odd: mid before chip n */
    uint32_t part[16];    /* see rotations() */
    int32_t phasor[64];   /* cos, sin of theta * k, scaled */
    uint32_t group[4][16]; /* sums of chips n and n+2 of a group of 4, see combine() */
    uint8_t pop[256];
    uint8_t prefix[4096];
} rx_t;

_Static_assert(sizeof(rx_t) <= sizeof((zb_demod_t *)0)->priv, "ZB_DEMOD_PRIV_WORDS too small");

typedef struct {
    int32_t re, im;
} cplx_t;

ZB_ALWAYS_INLINE rx_t *priv(zb_demod_t *d) { return (rx_t *)(void *)d->priv; }
ZB_ALWAYS_INLINE const rx_t *cpriv(const zb_demod_t *d) { return (const rx_t *)(const void *)d->priv; }

/* ---- small arithmetic ------------------------------------------------------------------------ */

ZB_ALWAYS_INLINE int32_t unpack_im(uint32_t w) { return (int16_t)(w & 0xffffu); }
ZB_ALWAYS_INLINE int32_t unpack_re(uint32_t w)
{
    return (int32_t)(w - (uint32_t)unpack_im(w)) >> 16;
}
/** v if bit 31 of sign is set, else -v. */
ZB_ALWAYS_INLINE uint32_t with_sign(uint32_t v, uint32_t sign)
{
    const uint32_t m = (uint32_t)((int32_t)~sign >> 31); /* cppcheck-suppress[shiftNegativeLHS,shiftTooManyBitsSigned] ; right shift */
    return (v ^ m) - m;
}
ZB_ALWAYS_INLINE uint32_t square(cplx_t v) { return (uint32_t)(v.re * v.re) + (uint32_t)(v.im * v.im); }

ZB_ALWAYS_INLINE uint32_t distance(const rx_t *s, uint32_t x)
{
    return (uint32_t)s->pop[x & 255u] + s->pop[(x >> 8) & 255u] + s->pop[(x >> 16) & 255u] +
           s->pop[(x >> 24) & 127u];
}

/* atan(2^-n) in units of 2^32 per turn. */
static const int32_t atan_table[13] = {536870912, 316933406, 167458907, 85004756, 42667331,
                                       21354465,  10679838,  5340245,   2670163,  1335087,
                                       667544,    333772,    166886};

/** Angle of (x, y) to 0.1 degree, 2^32 per turn, and floor(log2) of 1.65 * magnitude (0 for the zero vector). */
static int32_t angle_of(int32_t x, int32_t y, int32_t *log2_mag)
{
    const uint32_t ax = (uint32_t)(x < 0 ? -x : x), ay = (uint32_t)(y < 0 ? -y : y);
    *log2_mag = 0;
    if (!(ax | ay))
        return 0;
    /* Bring the larger part to bit 27: room for the CORDIC gain, precision for weak signals. */
    const int32_t up = (int32_t)__builtin_clz(ax | ay) - 4;
    if (up >= 0) {
        x = (int32_t)((uint32_t)x << up);
        y = (int32_t)((uint32_t)y << up);
    } else {
        x >>= -up;
        y >>= -up;
    }
    uint32_t a = 0;
    if (x < 0) {
        x = -x;
        y = -y;
        a = 0x80000000u;
    }
    for (uint32_t n = 0; n < 10u; n++) {
        const int32_t dx = x >> n, dy = y >> n;
        if (y > 0) {
            x += dy;
            y -= dx;
            a += (uint32_t)atan_table[n];
        } else {
            x -= dy;
            y += dx;
            a -= (uint32_t)atan_table[n];
        }
    }
    *log2_mag = 31 - (int32_t)__builtin_clz((uint32_t)x) - up;
    return (int32_t)a;
}

/** cos and sin of a (|a| below a quarter turn) in Q12. */
static cplx_t unit_phasor(int32_t a)
{
    int32_t x = 163008218, y = 0; /* 2^28 / CORDIC gain */
    for (uint32_t n = 0; n < 13u; n++) {
        const int32_t dx = x >> n, dy = y >> n;
        if (a >= 0) {
            x -= dy;
            y += dx;
            a -= atan_table[n];
        } else {
            x += dy;
            y -= dx;
            a += atan_table[n];
        }
    }
    return (cplx_t){(x + 0x8000) >> 16, (y + 0x8000) >> 16};
}

/** Fill phasor[] for the present theta and gain. */
static void build_phasors(rx_t *s)
{
    s->theta_error = 0;
    const cplx_t u = unit_phasor(s->theta);
    const int32_t re = u.re, im = u.im;
    int32_t c = (int32_t)((s->half_gain & 1 ? 92682u : 65536u) >> 5 << (uint32_t)(5 + (s->half_gain >> 1))),
            q = 0;
    int32_t *p = s->phasor;
    for (uint32_t k = 0; k < 32u; k++) {
        const int32_t next = (c * re - q * im + 2048) >> 12;
        p[0] = c;
        p[1] = q;
        p += 2;
        q = (c * im + q * re + 2048) >> 12;
        c = next;
    }
}

/** (i + jq) * conj(phasor), normalised to about 200..290 for a clean signal, packed.
 *  upper = 0xffff0000 in a register: as a constant the compiler makes two shifts of it. */
ZB_ALWAYS_INLINE uint32_t rotate(int32_t i, int32_t q, const int32_t *phasor, uint32_t upper)
{
    /* Unsigned, because full-scale garbage opposite a large DC offset can exceed 31 bits. The result
     * is then wrong, like the chip itself, but defined. */
    const uint32_t c = (uint32_t)phasor[0], s = (uint32_t)phasor[1], x = (uint32_t)i, y = (uint32_t)q;
    const uint32_t re = (x * c + y * s) & upper;
    return re + (uint32_t)((int32_t)(y * c - x * s) >> 16);
}

/* ---- front end ------------------------------------------------------------------------------- */

ZB_ALWAYS_INLINE int32_t sample_i(uint32_t w)
{
#ifdef ZB_PORT_RX_HAS_IQ
    return zb_port_rx_iq(w); /* the small error in I (see there) mostly looks like DC */
#else
    return zb_port_rx_i(w) * 1024;
#endif
}

enum { HALF = ZB_DEMOD_TAPS / 2, FIRST = 4 - HALF };

/** Sum of half a window from sample w on. I stays times 1024, as sample_i() delivers it. */
ZB_ALWAYS_INLINE void half_sum(const uint32_t *w, int32_t *i, int32_t *q)
{
    const uint32_t a = w[0], b = w[1];
    *i = sample_i(a) + sample_i(b);
    *q = zb_port_rx_q(a) + zb_port_rx_q(b);
#if ZB_DEMOD_TAPS == 6 /* HALF == 3 */
    const uint32_t c = w[2];
    *i += sample_i(c);
    *q += zb_port_rx_q(c);
#endif
}
/** What to subtract from a whole window for DC, including rounding of I. */
ZB_ALWAYS_INLINE int32_t dc_window_i(const rx_t *s) { return s->dc_i * ZB_DEMOD_TAPS - 512; }
ZB_ALWAYS_INLINE int32_t dc_window_q(const rx_t *s) { return (s->dc_q * ZB_DEMOD_TAPS + 512) >> 10; }

/**
 * Form the windows of n >= 1 chips starting at sample w, on time and half a chip early. In this
 * and the next two functions sums are written through locals to keep them in registers.
 */
static HOT void front_end(rx_t *s, const uint32_t *w, window_t *out, uint32_t n)
{
    const int32_t dci = dc_window_i(s), dcq = dc_window_q(s);
    int32_t hi = s->half_i - dci, hq = s->half_q - dcq, si = s->sum_i, sq = s->sum_q;
    const uint32_t *const end = w + 8u * n;
    do {
        int32_t i, q, ai, aq;
        half_sum(w + FIRST, &ai, &aq);
        i = (hi + ai) >> 10;
        q = hq + aq;
        out->mid_i = i;
        out->mid_q = q;
        half_sum(w + 4, &hi, &hq);
        hi -= dci;
        hq -= dcq;
        i = (ai + hi) >> 10;
        q = aq + hq;
        out->on_i = i;
        out->on_q = q;
        si += i;
        sq += q;
        out++;
        w += 8;
    } while (w != end);
    s->half_i = hi + dci;
    s->half_q = hq + dcq;
    s->sum_i = si;
    s->sum_q = sq;
}

/** Windows of pairs of chips, rotated: chip k (even) on into chip[]. No mid windows. */
static HOT void receive_pairs(rx_t *s, const uint32_t *w, uint32_t k, uint32_t pairs)
{
    const int32_t dci = dc_window_i(s), dcq = dc_window_q(s);
    const int32_t *ph = s->phasor + 2u * k;
    const uint32_t upper = s->upper;
    uint32_t *out = s->chip + k;
    for (; pairs; pairs--) {
        int32_t ai, aq, bi, bq;
        half_sum(w + FIRST, &ai, &aq);
        half_sum(w + 4, &bi, &bq);
        out[0] = rotate((ai + bi - dci) >> 10, aq + bq - dcq, ph, upper);
        half_sum(w + 8 + FIRST, &ai, &aq);
        half_sum(w + 12, &bi, &bq);
        out[1] = rotate((ai + bi - dci) >> 10, aq + bq - dcq, ph + 2, upper);
        out += 2;
        ph += 4;
        w += 16;
    }
}

/** Same, plus the mid windows before the odd chips into mid[]. */
static HOT void receive_pairs_mid(rx_t *s, const uint32_t *w, uint32_t k, uint32_t pairs)
{
    const int32_t dci = dc_window_i(s), dcq = dc_window_q(s);
    const int32_t *ph = s->phasor + 2u * k;
    const uint32_t upper = s->upper;
    uint32_t *out = s->chip + k;
    for (; pairs; pairs--) {
        int32_t ai, aq, bi, bq;
        half_sum(w + FIRST, &ai, &aq);
        half_sum(w + 4, &bi, &bq);
        bi -= dci;
        bq -= dcq;
        out[0] = rotate((ai + bi) >> 10, aq + bq, ph, upper);
        half_sum(w + 8 + FIRST, &ai, &aq);
        out[33] = rotate((bi + ai) >> 10, bq + aq, ph + 2, upper); /* mid[], same index as chip[] */
        half_sum(w + 12, &bi, &bq);
        out[1] = rotate((ai + bi - dci) >> 10, aq + bq - dcq, ph + 2, upper);
        out += 2;
        ph += 4;
        w += 16;
    }
}

/** Follow the DC offset after 32 chips: fully at first, then with a time constant of 8 symbols. */
static void update_dc(rx_t *s)
{
    /* Residual * 1024 / (32 * taps). */
#if ZB_DEMOD_TAPS == 4
    s->dc_i += (s->sum_i * 8) >> s->dc_age;
    s->dc_q += (s->sum_q * 8) >> s->dc_age;
#else
    s->dc_i += (s->sum_i * 21) >> (s->dc_age + 2u);
    s->dc_q += (s->sum_q * 21) >> (s->dc_age + 2u);
#endif
    s->sum_i = s->sum_q = 0;
    if (s->dc_age < 3u)
        s->dc_age++;
}

/* ---- search ---------------------------------------------------------------------------------- */

static void start_search(rx_t *s)
{
    s->state = SEARCH;
    for (uint32_t k = 0; k < 32u; k++)
        s->average[k] = 0x80008000u;
#if ZB_DEMOD_SEARCH_PHASES == 1
    for (uint32_t k = 0; k < 32u; k++)
        s->average_mid[k] = 0x80000000u;
#endif
    s->reg_on = s->reg_mid = 0;
    s->k = 0;
    s->sum_i = s->sum_q = 0;
    s->window[0] = (window_t){0, 0, 0, 0};
}

/** The prefix test fired: check all 31 transitions, choose the phase, start training. */
static HOT bool try_lock(zb_demod_t *d, rx_t *s)
{
    const uint32_t code = zb_transition_code(0);
    const uint32_t a = distance(s, s->reg_on ^ code), b = distance(s, s->reg_mid ^ code);
    const uint32_t ea = a > 15u ? 31u - a : a, eb = b > 15u ? 31u - b : b;
    const uint32_t e = eb < ea ? eb : ea;
    if (e > ZB_DEMOD_SYNC_ERRORS)
        return false;
    s->flip = (eb < ea ? b : a) > 15u ? 8u : 0u;
    s->lock_mid = eb < ea;
    s->step = eb < ea ? -4 : 0; /* the mid windows end half a chip earlier */
    s->state = TRAIN_PREAMBLE;
    s->clean = e <= 1u;
    s->k = 0;
    s->trained = 0;
    s->timing = 0;
    s->sum_i = s->sum_q = 0;
    d->stats.sync++;
    return true;
}

#if ZB_DEMOD_SEARCH_PHASES == 2
/**
 * Run up to n chips, from column k on, through the averages, stopping after a prefix hit.
 * @return chips left
 */
static HOT uint32_t scan(rx_t *s, uint32_t k, uint32_t n)
{
    const window_t *w = s->window + k;
    const uint8_t *const prefix = s->prefix;
    uint32_t *avg = s->average + k;
    uint32_t on = s->reg_on, mid = s->reg_mid;
    for (; n; n--) {
        /* Bit 31 of each product difference: phase advanced since the previous chip. */
        const uint32_t up_on = (uint32_t)(w[0].on_q * w[1].on_i - w[0].on_i * w[1].on_q);
        const uint32_t up_mid = (uint32_t)(w[0].mid_q * w[1].mid_i - w[0].mid_i * w[1].mid_q);
        w++;
        uint32_t v = *avg;
        v = v - ((v >> 2) & 0x3fff3fffu) + ((up_on >> 31) << 30) + ((up_mid >> 31) << 14);
        *avg++ = v;
        on = on * 2u + (v >> 31);
        mid = mid * 2u + ((v >> 15) & 1u);
        if (prefix[on & 4095u])
            break;
        if (prefix[mid & 4095u])
            break;
    }
    s->reg_on = on;
    s->reg_mid = mid;
    return n;
}

#else
/** scan() for one phase only; the other one gets the next 32 chips. */
static HOT uint32_t scan(rx_t *s, uint32_t k, uint32_t n)
{
    const uint32_t late = s->turn & 1u;
    const int32_t *w = late ? &s->window[k].on_i : &s->window[k].mid_i;
    const uint8_t *const prefix = s->prefix;
    uint32_t *avg = (late ? s->average : s->average_mid) + k;
    uint32_t reg = late ? s->reg_on : s->reg_mid;
    int32_t old_i = w[0], old_q = w[1];
    for (; n; n--) {
        const int32_t i = w[4], q = w[5];
        w += 4;
        const uint32_t up = (uint32_t)(old_q * i - old_i * q);
        old_i = i;
        old_q = q;
        uint32_t v = *avg;
        v = v - (v >> 2) + ((up >> 31) << 30);
        *avg++ = v;
        reg = reg * 2u + (v >> 31);
        if (prefix[reg & 4095u])
            break;
    }
    if (late)
        s->reg_on = reg;
    else
        s->reg_mid = reg;
    return n;
}
#endif

/** Search up to n chips (8 samples each). @return chips consumed, less than n after a lock. */
static uint32_t search(zb_demod_t *d, rx_t *s, const uint32_t *w, uint32_t n)
{
    const uint32_t k = s->k;
    if (n > 32u - k)
        n = 32u - k;
    front_end(s, w, s->window + 1 + k, n);
    uint32_t left = n;
    while (left) {
        left = scan(s, k + n - left, left);
        if (left) { /* a hit, in the last chip counted as left */
            s->lock_column = (uint8_t)(k + n - left);
            left--;
            if (try_lock(d, s))
                return n - left;
        }
    }
    s->k = k + n;
    if (s->k == 32u) {
        s->k = 0;
        s->window[0] = s->window[32];
#if ZB_DEMOD_SEARCH_PHASES == 1
        s->turn++;
#endif
        update_dc(s);
    }
    return n;
}

/* ---- symbol correlation ---------------------------------------------------------------------- */

/** Timing error from the mid windows, given the observed sequence and its correlation. */
static HOT void track(rx_t *s, uint32_t chips, cplx_t sum, uint32_t power)
{
    /* A mid window is half a chip late for the even chip before and early for the odd one after. */
    uint32_t late = 0, early = 0;
    for (uint32_t n = 0; n < 16u; n++) {
        const uint32_t m = s->chip[33u + 2u * n];
        late += with_sign(m, chips);
        early += with_sign(m, chips << 1);
        chips <<= 2;
    }
    /* late - (-j * early), then its component along the on-time correlation. */
    const int32_t re = (unpack_re(late) - unpack_im(early)) >> 2;
    const int32_t im = (unpack_im(late) + unpack_re(early)) >> 2;
    const int32_t e = sum.re * re + sum.im * im;
    uint32_t rest = (uint32_t)(e < 0 ? -e : e);
    /* |e| / power is about 0.14 per sample. Quotient in 1/8 sample, 5 bits, saturating. */
    uint32_t part = (power >> 2) + (power >> 5);
    int32_t error = 0;
    for (int32_t bit = 16; bit; bit >>= 1) {
        if (rest >= part) {
            rest -= part;
            error += bit;
        }
        part >>= 1;
    }
    /* Smooth small errors against noise; follow a time slip at once. */
    if (error < ZB_DEMOD_TRACK_JUMP)
        error = (error + 1) >> 1;
    s->timing += e < 0 ? -error : error;
    if (s->timing > 5 || s->timing < -5) {
        s->step = (s->timing + 4) >> 3; /* cppcheck-suppress shiftNegativeLHS ; right shift */
        s->timing -= s->step * 8;
    }
}

/**
 * Sums and differences of the two even and the two odd chips in each group of four; every sequence
 * is made of these: number s is number 0 rotated right by s groups, and s + 8 has its odd chips
 * negated. Stored twice so that a rotated sequence needs no modulo.
 * @return non-zero if a sum is far too large
 */
static HOT uint32_t combine_once(rx_t *s)
{
    const uint32_t *c = s->chip;
    uint32_t *g = s->group[0];
    const uint32_t bias = s->bias;
    uint32_t seen = 0;
    for (uint32_t n = 8; n; n--) {
        const uint32_t a = c[0], b = c[1], e = c[2], f = c[3];
        c += 4;
        const uint32_t es = a + e, ed = a - e, os = b + f, od = b - f;
        seen |= es + bias;
        seen |= os + bias;
        g[0] = es;
        g[8] = es;
        g[16] = ed;
        g[24] = ed;
        g[32] = os;
        g[40] = os;
        g[48] = od;
        g[56] = od;
        g++;
    }
    return seen & s->outside;
}

/** Zero the chips far above the frame's level. @return true if there were any */
static HOT bool blank_chips(rx_t *s)
{
    /* Half the limit that combine_once() applies to the sums of two chips. */
    const uint32_t bias = s->bias >> 1, outside = s->outside | s->bias;
    uint32_t count = 0, which = 0;
    for (uint32_t n = 0; n < 32u; n++)
        if ((s->chip[n] + bias) & outside) {
            which |= 1u << n;
            count++;
        }
    if (!count || count > 12u) /* noise, or a signal that really became stronger */
        return false;
    for (uint32_t n = 0; n < 32u; n++)
        if ((which >> n) & 1u)
            s->chip[n] = 0;
    return true;
}

/**
 * Fill group[]; chips far above the frame's level count as missing. @return false if there were any
 * The trigger is a compromise: garbage of 4 to 8 times the signal can escape it, but a lower limit
 * would fire on plain noise near 0 dB SNR and exceed the cycle budget. data_symbol() has another.
 */
static bool combine(rx_t *s)
{
    if (!combine_once(s) || !blank_chips(s))
        return true;
    (void)combine_once(s);
    return false;
}


/** window[] -> chip[], a whole symbol. */
static HOT void rotate_windows(rx_t *s)
{
    const window_t *w = s->window + 1;
    const int32_t *ph = s->phasor;
    const uint32_t upper = s->upper;
    uint32_t *out = s->chip;
    for (uint32_t n = 16; n; n--) {
        out[0] = rotate(w[0].on_i, w[0].on_q, ph, upper);
        out[1] = rotate(w[1].on_i, w[1].on_q, ph + 2, upper);
        out[33] = rotate(w[1].mid_i, w[1].mid_q, ph + 2, upper);
        out += 2;
        w += 2;
        ph += 4;
    }
}

/** window[n + 1] -> chip[n], and the mid window if n is odd. */
static void rotate_window(rx_t *s, uint32_t n)
{
    const window_t *const w = s->window + 1 + n;
    const int32_t *const ph = s->phasor + 2u * n;
    /* n < 32: collect() starts at s->k, which every completed symbol sets back to 0. */
    s->chip[n] = rotate(w->on_i, w->on_q, ph, s->upper); /* NOLINT(clang-analyzer-security.ArrayBound) */
    if (n & 1u)
        s->chip[32u + n] = rotate(w->mid_i, w->mid_q, ph, s->upper);
}

/** Phase step per chip left in chip[], from the four quarters of a symbol. 2^32 per turn. */
static int32_t residual_offset(const rx_t *s, uint32_t symbol)
{
    /* Sequence 0 by group: which row of group[] for even and odd chips, and their signs. */
    static const uint8_t row[8][4] = {{16, 0, 32, 0}, {16, 0, 48, 1}, {16, 0, 48, 0}, {16, 1, 48, 1},
                                      {0, 1, 32, 0},  {16, 1, 32, 1}, {16, 1, 32, 1}, {0, 0, 48, 0}};
    const uint32_t *y = s->group[0];
    int32_t unused;
    uint32_t re = 0, im = 0, old_re = 0, old_im = 0; /* unsigned: may wrap if the level jumped up */
    for (uint32_t g = 0; g < 8u; g += 2u) {
        const uint8_t *r = row[(g - symbol) & 7u];
        uint32_t even = y[r[0]], odd = y[r[2]];
        even = r[1] ? 0u - even : even;
        odd = r[3] ? 0u - odd : odd;
        r = row[(g + 1u - symbol) & 7u];
        const uint32_t e = y[r[0] + 1u], o = y[r[2] + 1u];
        even = r[1] ? even - e : even + e;
        odd = r[3] ? odd - o : odd + o;
        y += 2;
        if (symbol & 8u)
            odd = 0u - odd;
        const uint32_t now_re = (uint32_t)(unpack_re(even) + unpack_im(odd));
        const uint32_t now_im = (uint32_t)(unpack_im(even) - unpack_re(odd));
        re += now_re * old_re + now_im * old_im;
        im += now_im * old_re - now_re * old_im;
        old_re = now_re;
        old_im = now_im;
    }
    return angle_of((int32_t)re, (int32_t)im, &unused) >> 3;
}

/** Correlations of all 16 sequences: s and s + 8 are even[s] -+ j * odd[s]. */
static HOT void rotations(rx_t *s)
{
    /* y: es from the group on; +16: ed; +32: os; +48: od. Sequence 0 by group: D 9 C 3 5 2 2 E. */
    const uint32_t *y = s->group[0];
    uint32_t *out = s->part;
    for (uint32_t g = 0; g < 8u; g++) {
        uint32_t even = y[16] + y[17], odd = y[32] - y[49];
        even += y[18];
        odd += y[50];
        even -= y[19];
        odd -= y[51];
        even -= y[4];
        odd += y[36];
        even -= y[21];
        odd -= y[37];
        even -= y[22];
        odd -= y[38];
        even += y[7];
        odd += y[55];
        y++;
        out[0] = even;
        out[1] = odd;
        out += 2;
    }
}

/** Correlation / 4 of one symbol from part[]. */
static cplx_t pick(const rx_t *s, uint32_t symbol)
{
    const uint32_t *const p = s->part + 2u * (symbol & 7u);
    const uint32_t even = p[0], odd = symbol & 8u ? 0u - p[1] : p[1];
    return (cplx_t){(unpack_re(even) + unpack_im(odd)) >> 2, (unpack_im(even) - unpack_re(odd)) >> 2};
}

/** @return the observed symbol with the largest magnitude */
static HOT uint32_t strongest(const rx_t *s)
{
    const uint32_t *p = s->part;
    uint32_t best = 0, top = 0;
    for (uint32_t g = 0; g < 8u; g++) {
        const uint32_t even = p[0], odd = p[1];
        p += 2;
        const int32_t er = unpack_re(even) >> 2, ei = unpack_im(even) >> 2;
        const int32_t or = unpack_re(odd) >> 2, oi = unpack_im(odd) >> 2;
        const int32_t x = er * oi - ei * or;
        uint32_t power = (uint32_t)(er * er + ei * ei + or * or + oi * oi);
        power += 2u * (uint32_t)(x < 0 ? -x : x);
        if (power > top) {
            top = power;
            best = g + (((uint32_t)x >> 31) << 3);
        }
    }
    return best;
}

/** Bit 31 set if v points against the direction (re, im). */
ZB_ALWAYS_INLINE uint32_t against(uint32_t v, int32_t re, int32_t im)
{
    return (uint32_t)(re * unpack_re(v) + im * unpack_im(v));
}

/** Wrong transitions among 8 of the 31 in the symbol; a different part each time to save cycles. */
static HOT uint32_t count_errors(const rx_t *s, uint32_t chips, cplx_t sum, uint32_t which)
{
    uint32_t k = (which & 3u) * 8u; /* even */
    if (k > 22u)
        k = 22u;
    const uint32_t *c = s->chip + k;
    chips = ~chips << k; /* a 0 chip should point against the sum */
    const int32_t re = sum.re, im = sum.im;
    uint32_t wrong = (against(*c++, re, im) ^ chips) >> 31;
    chips <<= 1;
    for (uint32_t n = 4; n; n--) { /* odd chips are 90 degrees ahead: turn the sum instead */
        wrong = wrong * 2u + ((against(c[0], -im, re) ^ chips) >> 31);
        chips <<= 1;
        wrong = wrong * 2u + ((against(c[1], re, im) ^ chips) >> 31);
        chips <<= 1;
        c += 2;
    }
    return s->pop[(wrong ^ (wrong >> 1)) & 255u];
}

/* ---- training -------------------------------------------------------------------------------- */

/** Zero the chips of window[] that are far above the quietest quarter of the symbol. */
static HOT void blank_window(rx_t *s)
{
    window_t *w = s->window + 1;
    int32_t low = INT32_MAX, high = 0;
    for (uint32_t g = 4; g; g--) {
        int32_t sum = 0;
        for (uint32_t n = 8; n; n--) {
            const int32_t i = w->on_i, q = w->on_q;
            w++;
            sum += (i < 0 ? -i : i) + (q < 0 ? -q : q);
        }
        low = sum < low ? sum : low;
        high = sum > high ? sum : high;
    }
    if (high >> 1 <= low)
        return;
    low >>= 1; /* four times the mean of that quarter */
    for (uint32_t n = 32; n; n--) {
        w--;
        const int32_t i = w->on_i, q = w->on_q;
        if ((i < 0 ? -i : i) + (q < 0 ? -q : q) > low)
            *w = (window_t){0, 0, 0, 0};
    }
}

/** First training symbol: estimate level and carrier from window[]. */
static HOT bool coarse_estimate(rx_t *s, uint32_t *symbol)
{
    uint32_t zero = zb_transition_code(s->flip) << 1, seven = zb_transition_code(7u ^ s->flip) << 1;
    int32_t c0 = 0, d0 = 0, c7 = 0, d7 = 0;
    blank_window(s);
    const window_t *w = s->window + 1;
    for (uint32_t k = 1; k < 32u; k++) {
        const int32_t pr = w[0].on_i, pi = w[0].on_q, re = w[1].on_i, im = w[1].on_q;
        w++;
        const uint32_t cross = (uint32_t)(pr * im - pi * re), dot = (uint32_t)(pr * re + pi * im);
        c0 += (int32_t)with_sign(cross, zero);
        d0 += (int32_t)with_sign(dot, zero);
        c7 += (int32_t)with_sign(cross, seven);
        d7 += (int32_t)with_sign(dot, seven);
        zero <<= 1;
        seven <<= 1;
    }
    const bool c0_is_seven = c7 > c0;
    if (c0_is_seven) {
        c0 = c7;
        d0 = d7;
    }
    if (c0 <= 0)
        return false;
    int32_t level;
    s->theta = angle_of(c0, -d0, &level);
    /* Scale |z| to 200..290 in steps of 3 dB, by 2^2.5 at most: then full-scale garbage still fits
     * 16 bits, and the products in build_phasors() and rotate() fit 32. */
    const int32_t wanted = 21 - level, used = wanted > 5 ? 5 : wanted < -10 ? -10 : wanted;
    s->half_gain = used;
    /* A sum of two good chips stays below 600 plus noise: draw the line at 1024, or lower for
     * signals too weak for this scale. */
    uint32_t limit = 1024u >> (uint32_t)((wanted - used + 1) >> 1);
    limit = limit < 64u ? 64u : limit;
    s->bias = limit * 0x10001u;
    s->outside = (0x10000u - 2u * limit) * 0x10001u;
    build_phasors(s);
    *symbol = c0_is_seven ? 7u : 0u;
    return true;
}

/**
 * Was the preamble there for more than one symbol before the lock? One zero symbol moves the averages
 * by a quarter, five by three quarters, noise included. Without this check, any 0-7-A in the payload
 * of a frame joined midway starts a false frame, and that makes the receiver deaf for up to 4 ms
 * (29 % of the joined stretches of 256 random symbols, 7 % with it; costs about 0.1 dB).
 */
static HOT bool long_preamble(const rx_t *s)
{
    uint32_t code = zb_transition_code(s->flip);
    int32_t sum = 0;
    for (uint32_t n = 0; n < 31u; n++) {
        const uint32_t column = ((uint32_t)s->lock_column - n) & 31u;
#if ZB_DEMOD_SEARCH_PHASES == 2
        const uint32_t v = s->lock_mid ? s->average[column] & 0xffffu : s->average[column] >> 16;
#else
        const uint32_t v = (s->lock_mid ? s->average_mid : s->average)[column] >> 16;
#endif
        const int32_t moved = (int32_t)v - 0x8000;
        sum += code & 1u ? moved : -moved;
        code >>= 1;
    }
    return sum >= 31 * ZB_DEMOD_SETTLED;
}

/** One symbol of preamble or SFD. @return true when the SFD is complete. */
static bool train(rx_t *s)
{
    static const uint8_t weight[4] = {128, 64, 43, 32}; /* 128 / (n + 1) */
    uint32_t symbol = s->state == TRAIN_SFD ? 10u : 0u;
    if (!s->trained) {
        if (!coarse_estimate(s, &symbol)) {
            start_search(s);
            return false;
        }
        symbol = 0;
        rotate_windows(s);
    }
    const bool clean = combine(s);
    rotations(s);
    cplx_t sum = pick(s, symbol ^ s->flip);
    uint32_t power = square(sum);
    if (s->state == TRAIN_PREAMBLE) {
        const cplx_t alt = pick(s, 7u ^ s->flip);
        const uint32_t alt_power = square(alt);
        if (alt_power > power) {
            symbol = 7;
            sum = alt;
            power = alt_power;
        }
    }
    uint32_t energy = 0; /* of 16 chips, spread over the symbol */
    for (uint32_t k = 1; k < 32u; k += 4u) {
        const uint32_t a = s->chip[k], b = s->chip[k + 1u];
        const int32_t ar = unpack_re(a), ai = unpack_im(a), br = unpack_re(b), bi = unpack_im(b);
        energy += (uint32_t)(ar * ar) + (uint32_t)(ai * ai) + (uint32_t)(br * br) +
                  (uint32_t)(bi * bi);
    }
    /* The last symbol gets a stricter test: a false SFD makes the receiver deaf for up to 4 ms. */
    if (power < (energy >> 2) * (ZB_DEMOD_QUALITY_8 + (symbol == 10u ? ZB_DEMOD_SFD_EXTRA : 0u)) || !power ||
        (!symbol && s->trained >= MAX_PREAMBLE) ||
        (symbol == 7u && !s->trained && !long_preamble(s))) {
        start_search(s);
        return false;
    }
    /* The first symbols set the carrier; later preamble symbols add little. The SFD always counts.
     * After a clean lock the very first symbol, the most expensive one, can do without. */
    if (symbol || (s->trained <= 3u && (s->trained || !s->clean))) {
        const int32_t residual = residual_offset(s, symbol ^ s->flip);
        const int32_t change = (residual >> 7) * weight[s->trained < 2u ? 0u : s->trained < 4u ? s->trained - 1u : 3u];
        s->theta += change;
        s->theta_error += change;
        /* Rebuild the phasors only if they are off by over 0.35 degree per chip (0.7 for now). */
        const int32_t limit = symbol ? 1 << 22 : 1 << 23;
        if (s->theta_error > limit || s->theta_error < -limit)
            build_phasors(s);
    }
    if (clean && (s->trained < 2u || (s->trained & 1u) || symbol == 7u))
        track(s, zb_chip_seq(symbol ^ s->flip), sum, power);
    s->usual_power = s->trained && !clean ? s->usual_power : power;
    s->trained++;
    if (symbol == 7u)
        s->state = TRAIN_SFD;
    return symbol == 10u;
}

/* ---- frame ----------------------------------------------------------------------------------- */

/** Receive up to n chips of the current symbol. @return chips consumed */
static uint32_t collect(rx_t *s, const uint32_t *w, uint32_t n)
{
    const uint32_t k = s->k;
    if (n > 32u - k)
        n = 32u - k;
    s->k = k + n;
    if (s->state == TRAIN_PREAMBLE && !s->trained) { /* no carrier estimate yet */
        front_end(s, w, s->window + 1 + k, n);
        return n;
    }
    uint32_t left = n, at = k;
    if (at & 1u) { /* second of a pair that was split between two calls */
        front_end(s, w, s->window + 1 + at, 1);
        rotate_window(s, at++);
        w += 8;
        left--;
    }
    const uint32_t pairs = left >> 1;
    if (pairs) {
        if (s->state != DATA || !(s->nibble & 1u))
            receive_pairs_mid(s, w, at, pairs);
        else
            receive_pairs(s, w, at, pairs);
    }
    if (left & 1u) { /* front_end() also keeps the second half for the next chip's mid window */
        at += 2u * pairs;
        front_end(s, w + 16u * pairs, s->window + 1 + at, 1);
        rotate_window(s, at);
    }
    return n;
}

/** Nominal air position of the symbol boundary just passed. */
static uint32_t boundary(const rx_t *s) { return s->chip_pos + (uint32_t)s->step - WINDOW_LEAD; }

static bool abort_frame(zb_demod_t *d, rx_t *s, zb_demod_abort_t reason)
{
    const zb_demod_event_t ev = {.kind = ZB_DEMOD_EV_ABORT, .sample = s->last_good,
                                 .len = (uint8_t)s->len, .reason = reason};
    s->end_pending = false;
    start_search(s);
    d->stats.aborted++;
    return d->cb(d->cb_ctx, &ev);
}

static bool finish_frame(zb_demod_t *d, rx_t *s)
{
    /* errors * 31 / 8 / len * 16, by restoring division: at most 10 quotient bits. */
    uint32_t rest = s->errors * 62u + (s->len >> 1), quotient = 0;
    for (uint32_t bit = 512u; bit; bit >>= 1)
        if (rest >= s->len * bit) {
            rest -= s->len * bit;
            quotient += bit;
        }
    const zb_demod_event_t ev = {.kind = ZB_DEMOD_EV_END, .sample = s->end_sample,
                                 .len = (uint8_t)s->len, .fcs_ok = s->crc == 0u,
                                 .lqi = zb_lqi_from_chip_err((uint16_t)quotient),
                                 .chip_err_x16 = (uint16_t)quotient, .psdu = d->psdu};
    s->end_pending = false;
    start_search(s);
    if (ev.fcs_ok)
        d->stats.good++;
    else
        d->stats.bad_fcs++;
    return d->cb(d->cb_ctx, &ev);
}

static bool in_frame(const rx_t *s) { return s->state == DATA || s->end_pending; }

/** One symbol after the SFD. @return the callback's verdict */
static bool data_symbol(zb_demod_t *d, rx_t *s)
{
    cplx_t sum;
    bool clean = combine(s);
    rotations(s);
    uint32_t observed = strongest(s);
    sum = pick(s, observed);
    uint32_t power = square(sum);
    /* Garbage that slipped through mostly shows as a correlation well below the usual one. After a
     * time slip that is normal, though: believe the result without strong chips only if it is
     * better. */
    if (power < (s->usual_power >> 1) + (s->usual_power >> 3) && clean && blank_chips(s)) {
        (void)combine_once(s);
        rotations(s);
        const uint32_t again = strongest(s);
        const cplx_t sum_again = pick(s, again);
        const uint32_t power_again = square(sum_again);
        if (power_again > power) {
            clean = false;
            observed = again;
            sum = sum_again;
            power = power_again;
        }
    }
    s->usual_power += (uint32_t)((int32_t)(power - s->usual_power) >> 3);
    const uint32_t chips = zb_chip_seq(observed);
    const uint32_t value = observed ^ s->flip;
    const uint32_t nibble = s->nibble++;
    if (!(nibble & 1u)) { /* timing on even, quality and events on odd symbols: even load */
        if (power && clean)
            track(s, chips, sum, power);
        s->low = (uint8_t)value;
        return true;
    }
    if (nibble != 1u)
        s->errors += count_errors(s, chips, sum, nibble >> 1);
    const uint8_t octet = (uint8_t)(s->low | (value << 4));
    if (nibble == 1u) {
        if (octet < ZB_PSDU_MIN || octet > ZB_PSDU_MAX)
            return abort_frame(d, s, ZB_DEMOD_ABORT_BAD_PHR);
        s->len = octet;
        s->last_good = boundary(s);
        const zb_demod_event_t ev = {.kind = ZB_DEMOD_EV_PHR, .sample = s->last_good,
                                     .len = octet, .psdu = d->psdu};
        return d->cb(d->cb_ctx, &ev);
    }
    const uint32_t index = (nibble >> 1) - 1u;
    d->psdu[index] = octet;
    s->crc = zb_crc16_update((uint16_t)s->crc, octet);
    s->last_good = boundary(s);
    const bool last = index + 1u == s->len;
    if (last) { /* stop decoding now, so that nothing depends on how END gets delivered */
        s->end_sample = s->last_good;
        s->end_pending = true;
        s->state = SEARCH;
    }
    const zb_demod_event_t ev = {.kind = ZB_DEMOD_EV_BYTE, .sample = s->last_good,
                                 .len = (uint8_t)s->len, .index = (uint8_t)index, .value = octet,
                                 .psdu = d->psdu};
    if (!d->cb(d->cb_ctx, &ev))
        return false;
    return !last || finish_frame(d, s);
}

/** All 32 chips of a symbol are in. */
static bool symbol_done(zb_demod_t *d, rx_t *s)
{
    s->k = 0;
    if (s->state == DATA) {
        return data_symbol(d, s);
    }
    if (!s->trained)
        update_dc(s);
    if (!train(s))
        return true;
    s->state = DATA;
    s->nibble = 0;
    s->len = 0;
    s->crc = 0;
    s->errors = 0;
    s->last_good = boundary(s);
    d->stats.sfd++;
    const zb_demod_event_t ev = {.kind = ZB_DEMOD_EV_SFD, .sample = s->last_good};
    return d->cb(d->cb_ctx, &ev);
}

/* ---- streaming shell ------------------------------------------------------------------------- */

/**
 * Process n whole chips at w, stopping where the chip clock moves or the callback says so.
 * @return chips consumed
 */
static uint32_t chips(zb_demod_t *d, rx_t *s, const uint32_t *w, uint32_t n, bool *go_on)
{
    uint32_t done = 0;
    while (done < n && *go_on && !s->step) {
        const uint32_t *const from = w + 8u * done;
        const uint32_t left = n - done;
        uint32_t used;
        if (s->state == SEARCH)
            used = search(d, s, from, left);
        else
            used = collect(s, from, left);
        done += used;
        s->chip_pos += 8u * used;
        if (s->state != SEARCH && s->k == 32u)
            *go_on = symbol_done(d, s);
    }
    return done;
}

/** Feed contiguous samples. *go_on turns false when the callback stops. @return samples consumed */
static uint32_t run(zb_demod_t *d, rx_t *s, const uint32_t *words, uint32_t n, bool *go_on)
{
    uint32_t at = 0;
    while (at < n && *go_on) {
        if (s->skip) {
            const uint32_t m = s->skip < n - at ? s->skip : n - at;
            s->skip -= m;
            at += m;
            continue;
        }
        const uint32_t *end; /* of the last chip processed */
        if (s->fill || n - at < 8u) {
            while (s->fill < 8u && at < n)
                s->carry[s->fill++] = words[at++];
            if (s->fill < 8u)
                break;
            s->fill = 0;
            (void)chips(d, s, s->carry, 1, go_on);
            end = s->carry + 8;
        } else {
            at += 8u * chips(d, s, words + at, (n - at) >> 3, go_on);
            end = words + at;
        }
        const int32_t step = s->step;
        if (step) {
            s->step = 0;
            s->chip_pos += (uint32_t)step;
            if (step > 0) {
                s->skip = (uint32_t)step;
            } else { /* start the next chip inside the last one */
                const uint32_t back = (uint32_t)-step;
                for (uint32_t k = 0; k < back; k++)
                    s->carry[k] = end[(int32_t)k - (int32_t)back];
                s->fill = back;
            }
        }
    }
    return at;
}

/** Forget all samples. */
static void restart(rx_t *s)
{
    s->started = false;
    s->fill = s->skip = 0;
    s->step = 0;
    s->half_i = s->half_q = 0;
    s->dc_age = 0;
    s->end_pending = false;
    start_search(s);
}

void zb_demod_init(zb_demod_t *d, zb_demod_cb_t cb, void *cb_ctx)
{
    memset(d, 0, sizeof *d);
    d->cb = cb;
    d->cb_ctx = cb_ctx;
    rx_t *const s = priv(d);
    s->upper = 0xffff0000u;
    for (uint32_t k = 1; k < 256u; k++)
        s->pop[k] = (uint8_t)(s->pop[k >> 1] + (k & 1u));
    for (uint32_t k = 0; k < 4096u; k++) {
        const uint32_t e = distance(s, (k ^ zb_transition_code(0)) & 4095u);
        s->prefix[k] = e <= 2u || e >= 10u;
    }
    restart(s);
}

void zb_demod_reset(zb_demod_t *d)
{
    rx_t *const s = priv(d);
    if (in_frame(s))
        (void)abort_frame(d, s, ZB_DEMOD_ABORT_RESET);
    restart(s);
}

uint32_t zb_demod_feed(zb_demod_t *d, const uint32_t *words, uint32_t n, uint32_t first_sample)
{
    rx_t *const s = priv(d);
    if (s->end_pending && !finish_frame(d, s))
        return 0;
    if (!n)
        return 0;
    bool go_on = true;
    if (s->started && first_sample != s->expect) {
        uint32_t gap = first_sample - s->expect;
        if (gap > MAX_BRIDGED_GAP) {
            go_on = !in_frame(s) || abort_frame(d, s, ZB_DEMOD_ABORT_GAP);
            restart(s);
            if (!go_on)
                return 0;
        } else {
            /* Stand-ins without energy keep the chip clock right. */
            const uint32_t nothing =
                zb_port_rx_word(s->dc_i >> 10, s->dc_q >> 10, 0);
            for (; gap; gap--) {
                s->expect++;
                (void)run(d, s, &nothing, 1, &go_on);
                if (!go_on)
                    return 0;
            }
        }
    }
    if (!s->started) {
        s->started = true;
        s->chip_pos = first_sample;
    }
    const uint32_t used = run(d, s, words, n, &go_on);
    s->expect = first_sample + used;
    return used;
}

bool zb_demod_in_frame(const zb_demod_t *d) { return in_frame(cpriv(d)); }

bool zb_demod_frame_end(const zb_demod_t *d, uint32_t *end_sample)
{
    const rx_t *const s = cpriv(d);
    if (s->end_pending) {
        *end_sample = s->end_sample;
        return true;
    }
    if (s->state != DATA || !s->len)
        return false;
    *end_sample = s->chip_pos - 8u * s->k - WINDOW_LEAD + (uint32_t)s->step +
                  ZB_RX_SPS * (2u + 2u * s->len - s->nibble);
    return true;
}

#ifdef ZB_DEMOD_CARRIER
int32_t zb_demod_carrier(const zb_demod_t *d) { return cpriv(d)->theta; }
#endif

#endif
