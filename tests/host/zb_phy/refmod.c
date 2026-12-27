// SPDX-License-Identifier: AGPL-3.0-or-later
/* refmod.c - see refmod.h. */
#include "refmod.h"

#include <math.h>
#include <string.h>

#include "zb_phy_port.h"

#define PI 3.14159265358979323846

/* c0 c1 ... c31, from the table in the standard, as text to exclude bit order mistakes. */
static const char *const rows[16] = {
    "11011001110000110101001000101110", "11101101100111000011010100100010",
    "00101110110110011100001101010010", "00100010111011011001110000110101",
    "01010010001011101101100111000011", "00110101001000101110110110011100",
    "11000011010100100010111011011001", "10011100001101010010001011101101",
    "10001100100101100000011101111011", "10111000110010010110000001110111",
    "01111011100011001001011000000111", "01110111101110001100100101100000",
    "00000111011110111000110010010110", "01100000011101111011100011001001",
    "10010110000001110111101110001100", "11001001011000000111011110111000",
};

const uint32_t refmod_chips[16] = {
    0xD9C3522E, 0xED9C3522, 0x2ED9C352, 0x22ED9C35, 0x522ED9C3, 0x3522ED9C, 0xC3522ED9, 0x9C3522ED,
    0x8C96077B, 0xB8C96077, 0x7B8C9607, 0x77B8C960, 0x077B8C96, 0x6077B8C9, 0x96077B8C, 0xC96077B8,
};

static int chip(const uint8_t *ppdu, long count, long c)
{
    if (c < 0 || c >= count)
        return 0;
    const unsigned octet = ppdu[c / 64];
    const unsigned symbol = (c % 64) < 32 ? octet % 16 : octet / 16;
    return rows[symbol][c % 32] == '1' ? 1 : -1;
}

void refmod_iq(const uint8_t *ppdu, size_t octets, double t, double *i, double *q)
{
    const long count = (long)octets * 64;
    /* Chip c is sin(pi/2 * (t - c)) on c <= t < c + 2; even chips on I, odd on Q. */
    const double even = floor(t / 2), odd = floor((t - 1) / 2);
    const long e = 2 * (long)even, o = 2 * (long)odd + 1;
    *i = chip(ppdu, count, e) * sin(PI / 2 * (t - (double)e));
    *q = chip(ppdu, count, o) * sin(PI / 2 * (t - (double)o));
}

static uint64_t next(uint64_t *s) /* xorshift64* */
{
    uint64_t x = *s;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    *s = x;
    return x * 2685821657736338717ull;
}

double refmod_uniform(uint64_t *s) { return (double)(next(s) >> 11) / 9007199254740992.0; }

double refmod_gauss(uint64_t *s)
{
    /* Polar method without a cached second value, so that the state is just the seed. */
    double a, b, r;
    do {
        a = 2 * refmod_uniform(s) - 1;
        b = 2 * refmod_uniform(s) - 1;
        r = a * a + b * b;
    } while (r >= 1 || r <= 0);
    return a * sqrt(-2 * log(r) / r);
}

double refmod_noise_for(double amplitude, double snr_db)
{
    return amplitude / sqrt(2.0) * pow(10, -snr_db / 20);
}

size_t refmod_ppdu(uint8_t *ppdu, const uint8_t *psdu, uint8_t len)
{
    static const uint8_t header[5] = {0, 0, 0, 0, 0xA7};
    memcpy(ppdu, header, 5);
    ppdu[5] = len;
    memcpy(ppdu + 6, psdu, len);
    return 6u + len;
}

void refmod_random_psdu(uint8_t *psdu, uint8_t len, uint64_t *state)
{
    unsigned crc = 0;
    for (int k = 0; k < len - 2; k++) {
        psdu[k] = (uint8_t)(next(state) >> 32);
        for (int b = 0; b < 8; b++) {
            const unsigned bit = (((unsigned)psdu[k] >> b) ^ crc) & 1u;
            crc = (crc >> 1) ^ (bit ? 0x8408u : 0u);
        }
    }
    psdu[len - 2] = (uint8_t)crc;
    psdu[len - 1] = (uint8_t)(crc >> 8);
}

void refmod_add(float *re, float *im, size_t n, const uint8_t *ppdu, size_t octets, double start)
{
    const double last = start + (double)octets * 512 + 8;
    for (size_t k = start > 0 ? (size_t)start : 0; k < n && (double)k <= last; k++) {
        double i, q;
        refmod_iq(ppdu, octets, ((double)k - start) / 8, &i, &q);
        re[k] += (float)i;
        im[k] += (float)q;
    }
}

static int quantise(double v)
{
    const double r = floor(v + 0.5);
    return r > 511 ? 511 : r < -512 ? -512 : (int)r;
}

size_t refmod_receive(const refmod_channel_t *ch, const float *re, const float *im, size_t n,
                      uint32_t *words, uint64_t *state)
{
    /* The interferer: random chips, the same pulse shape, its own carrier. */
    uint8_t other[64];
    for (int k = 0; k < 64; k++)
        other[k] = (uint8_t)(next(state) >> 32);
    const double shift = refmod_uniform(state) * 4096, phase2 = refmod_uniform(state) * 2 * PI;
    size_t out = 0;
    double c = cos(ch->phase), s = sin(ch->phase);
    const double dc = cos(2 * PI * ch->cfo_hz / 16e6), ds = sin(2 * PI * ch->cfo_hz / 16e6);
    size_t block = 0;
    for (size_t k = 0; k < n; k++) {
        const double nc = c * dc - s * ds;
        const double c0 = c, s0 = s;
        s = s * dc + c * ds;
        c = nc;
        if (block == 1024)
            block = 0;
        if (block++ < (size_t)ch->seam_drop && k >= 1024)
            continue;
        double i = ch->amplitude * ((double)re[k] * c0 - (double)im[k] * s0);
        double q = ch->amplitude * ((double)re[k] * s0 + (double)im[k] * c0);
        if (ch->interferer > 0) {
            double a, b;
            refmod_iq(other, 64, fmod((double)k + shift, 32768 - 64) / 8 + 4, &a, &b);
            const double p = 2 * PI * ch->interferer_hz / 16e6 * (double)k + phase2;
            i += ch->interferer * (a * cos(p) - b * sin(p));
            q += ch->interferer * (a * sin(p) + b * cos(p));
        }
        if (ch->invert)
            q = -q;
        if (ch->noise > 0) {
            i += ch->noise * refmod_gauss(state);
            q += ch->noise * refmod_gauss(state);
        }
        int qi = quantise(i + ch->dc_i), qq = quantise(q + ch->dc_q);
        if ((out & 1023u) < (size_t)ch->seam_garbage) {
            const uint64_t r = next(state);
            qi = (int)(r >> 20 & 1023) - 512;
            qq = (int)(r >> 40 & 1023) - 512;
        }
        words[out++] = zb_port_rx_word(qi, qq, 0);
    }
    return out;
}
