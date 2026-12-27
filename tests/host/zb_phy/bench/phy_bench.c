// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * phy_bench.c - packet error rate of the demodulator variants over a floating-point channel model,
 * and their relative speed on the host. Output is Markdown (docs/measurements/phy-bench.md).
 *
 *   phy_bench [--smoke] [--dump FILE] [--frames N] [--variant coherent|reference] [table ...]
 *   gunzip -c tests/host/zb_phy/bench/synthetic-weak-bursts.log.gz | phy_bench --replay
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "refmod.h"
#include "zb_demod.h"
#include "zb_energy.h"
#include "zb_mod.h"

void ref_demod_init(zb_demod_t *d, zb_demod_cb_t cb, void *ctx);
uint32_t ref_demod_feed(zb_demod_t *d, const uint32_t *w, uint32_t n, uint32_t first);

typedef struct {
    const char *name;
    void (*init)(zb_demod_t *, zb_demod_cb_t, void *);
    uint32_t (*feed)(zb_demod_t *, const uint32_t *, uint32_t, uint32_t);
} variant_t;
static const variant_t variants[2] = {{"reference", ref_demod_init, ref_demod_feed},
                                      {"coherent", zb_demod_init, zb_demod_feed}};
static bool enabled[2] = {true, true};
static int frames = 1000;

typedef struct {
    const uint8_t *psdu;
    uint8_t len;
    int hits, sfd;
} expect_t;

static bool on_event(void *ctx, const zb_demod_event_t *ev)
{
    expect_t *const e = ctx;
    e->sfd += ev->kind == ZB_DEMOD_EV_SFD;
    if (ev->kind == ZB_DEMOD_EV_END && ev->fcs_ok && ev->len == e->len &&
        !memcmp(ev->psdu, e->psdu, e->len))
        e->hits++;
    return true;
}

typedef struct {
    refmod_channel_t ch;
    int back_to_back; /* frames without a pause between them */
    double snr;       /* used when noisy */
    bool noisy;
} setup_t;

/* Room for a label with any double: %.0f alone may write 310 characters. */
enum { LABEL = 352 };

/* Packet error rate in percent for both variants on the same samples. */
static void per(const setup_t *setup, uint8_t len, int count, double out[2])
{
    enum { LEAD = 3000, TAIL = 600 };
    static zb_demod_t rx[2];
    const int burst = setup->back_to_back > 1 ? setup->back_to_back : 1;
    const size_t air = (6u + len) * 512u, total = LEAD + air * (size_t)burst + TAIL;
    float *const re = malloc(total * sizeof *re), *const im = malloc(total * sizeof *im);
    uint32_t *const words = malloc(total * sizeof *words);
    if (!re || !im || !words)
        abort();
    int lost[2] = {0, 0}, sent = 0;
    uint64_t seed = 0x123456789abcdefull;
    refmod_channel_t ch = setup->ch;
    if (setup->noisy)
        ch.noise = refmod_noise_for(ch.amplitude, setup->snr);
    expect_t expect = {0};
    for (int v = 0; v < 2; v++)
        variants[v].init(&rx[v], on_event, &expect);
    uint32_t pos = 0;
    while (sent < count) {
        uint8_t psdu[8][127], ppdu[133];
        memset(re, 0, total * sizeof *re);
        memset(im, 0, total * sizeof *im);
        /* Random start: any sample phase, any fraction of a sample. */
        const double start = (double)LEAD - 1024 * refmod_uniform(&seed);
        for (int b = 0; b < burst; b++) {
            refmod_random_psdu(psdu[b], len, &seed);
            refmod_ppdu(ppdu, psdu[b], len);
            refmod_add(re, im, total, ppdu, 6u + len, start + (double)(air * (size_t)b));
        }
        ch.phase = 6.283185307 * refmod_uniform(&seed);
        const size_t n = refmod_receive(&ch, re, im, total, words, &seed);
        for (int v = 0; v < 2; v++) {
            if (!enabled[v])
                continue;
            /* Continuous reception: the demodulator is never reset between frames. */
            int got = 0;
            for (int b = 0; b < burst; b++) {
                expect = (expect_t){.psdu = psdu[b], .len = len};
                /* END may come up to LOOKAHEAD samples after the frame. */
                const size_t from = b ? LEAD + ZB_DEMOD_LOOKAHEAD + air * (size_t)b : 0;
                const size_t to =
                    b == burst - 1 ? n : LEAD + ZB_DEMOD_LOOKAHEAD + air * (size_t)(b + 1);
                for (size_t k = from; k < to; k += 1024)
                    variants[v].feed(&rx[v], words + k, (uint32_t)(to - k < 1024 ? to - k : 1024),
                                     pos + (uint32_t)k);
                got += expect.hits > 0;
            }
            lost[v] += burst - got;
        }
        pos += (uint32_t)n;
        sent += burst;
    }
    for (int v = 0; v < 2; v++)
        out[v] = 100.0 * lost[v] / sent;
    free(re);
    free(im);
    free(words);
}

static void head(const char *title, const char *column)
{
    printf("\n### %s\n\n| %s |", title, column);
    for (int len = 0; len < 2; len++)
        for (int v = 0; v < 2; v++)
            if (enabled[v])
                printf(" %s %d |", variants[v].name, len ? 127 : 20);
    printf("\n|---|");
    for (int k = 0; k < 2 * (enabled[0] + enabled[1]); k++)
        printf("---|");
    printf("\n");
}

static void row(const char *label, const setup_t *s)
{
    printf("| %s |", label);
    for (int len = 0; len < 2; len++) {
        double p[2];
        per(s, len ? 127 : 20, len ? frames / 4 : frames, p);
        for (int v = 0; v < 2; v++)
            if (enabled[v])
                printf(" %.1f |", p[v]);
    }
    printf("\n");
    fflush(stdout);
}

static setup_t base(double snr)
{
    return (setup_t){.ch = {.amplitude = 150}, .snr = snr, .noisy = true};
}

static void table_snr(void)
{
    char label[LABEL];
    static const double offsets[3] = {0, 100e3, -200e3};
    for (int o = 0; o < 3; o++) {
        snprintf(label, sizeof label, "SNR, carrier offset %+.0f kHz", offsets[o] / 1e3);
        head(label, "SNR dB");
        for (int snr = -12; snr <= 14; snr += snr < 6 ? 1 : 2) {
            setup_t s = base(snr);
            s.ch.cfo_hz = offsets[o];
            snprintf(label, sizeof label, "%d", snr);
            row(label, &s);
        }
    }
}

static void table_cfo(void)
{
    static const double khz[9] = {-200, -100, -50, 0, 50, 100, 200, 250, 300};
    for (int k = 0; k < 2; k++) {
        head(k ? "Carrier offset at 0 dB SNR" : "Carrier offset at +10 dB SNR", "offset");
        for (int c = 0; c < 9; c++)
            for (int inv = 0; inv < 2; inv++) {
                setup_t s = base(k ? 0 : 10);
                s.ch.cfo_hz = khz[c] * 1e3;
                s.ch.invert = inv;
                char label[LABEL];
                snprintf(label, sizeof label, "%+.0f kHz%s", khz[c], inv ? ", inverted" : "");
                row(label, &s);
            }
    }
}

static void table_amplitude(void)
{
    static const double amp[11] = {1, 1.5, 2, 3, 5, 10, 50, 300, 500, 1000, 2000};
    head("Amplitude (peak LSB; above 511 it clips), +6 dB SNR", "amplitude");
    for (int k = 0; k < 11; k++) {
        setup_t s = base(6);
        s.ch.amplitude = amp[k];
        s.ch.cfo_hz = 60e3;
        char label[64];
        snprintf(label, sizeof label, "%g", amp[k]);
        row(label, &s);
    }
}

static void table_dc(void)
{
    static const double dc[6] = {0, 0.1, 0.2, 0.4, 0.7, 1.0};
    head("DC offset relative to the amplitude (on I and, negated, on Q), +10 dB SNR", "DC / A");
    for (int k = 0; k < 6; k++) {
        setup_t s = base(10);
        s.ch.dc_i = 150 * dc[k];
        s.ch.dc_q = -150 * dc[k];
        s.ch.cfo_hz = 60e3;
        char label[LABEL];
        snprintf(label, sizeof label, "%.1f", dc[k]);
        row(label, &s);
    }
}

static void table_seams(void)
{
    for (int amp = 0; amp < 2; amp++) {
        head(amp ? "Seams every 1024 samples, amplitude 20, +10 dB SNR"
                 : "Seams every 1024 samples, amplitude 150, +10 dB SNR",
             "seam");
        for (int drop = 0; drop < 2; drop++)
            for (int n = 0; n <= (drop ? 8 : 48); n += drop ? 1 : 16) {
                if (drop && !n)
                    continue;
                setup_t s = base(10);
                s.ch.amplitude = amp ? 20 : 150;
                if (drop)
                    s.ch.seam_drop = n;
                else
                    s.ch.seam_garbage = n;
                s.ch.cfo_hz = 60e3;
                char label[64];
                snprintf(label, sizeof label, "%d samples %s", n, drop ? "lost" : "garbage");
                row(label, &s);
            }
    }
}

static void table_interferer(void)
{
    head("Another 802.15.4 signal, +15 dB SNR", "interferer");
    for (int c = 0; c < 3; c++)
        for (int db = c ? 0 : -9; db <= (c ? 24 : 6); db += c ? 6 : 3) {
            setup_t s = base(15);
            s.ch.amplitude = 20;
            s.ch.cfo_hz = -60e3;
            s.ch.interferer = 20 * pow(10, db / 20.0);
            s.ch.interferer_hz = c == 0 ? 0.03e6 : c == 1 ? 5e6 : -5e6;
            char label[LABEL];
            snprintf(label, sizeof label, "%+d dB at %+.0f MHz", db, s.ch.interferer_hz / 1e6);
            row(label, &s);
        }
}

static void table_burst(void)
{
    head("Six frames back to back without a pause", "SNR dB");
    for (int snr = 0; snr <= 15; snr += 5) {
        setup_t s = base(snr);
        s.back_to_back = 6;
        s.ch.cfo_hz = -40e3;
        char label[64];
        snprintf(label, sizeof label, "%d", snr);
        row(label, &s);
    }
}

/* Receive words for bench/xtensa/lx7sim.py: noise, a 127-octet frame, an ACK, noise. */
static int dump(const char *path)
{
    enum { N = 1024 * 92 };
    static float re[N], im[N];
    static uint32_t words[N];
    uint64_t seed = 11;
    uint8_t psdu[127], ppdu[133];
    refmod_random_psdu(psdu, 127, &seed);
    refmod_add(re, im, N, ppdu, refmod_ppdu(ppdu, psdu, 127), 8 * 1024 + 377.3);
    refmod_random_psdu(psdu, 5, &seed);
    refmod_add(re, im, N, ppdu, refmod_ppdu(ppdu, psdu, 5), 79 * 1024 + 100);
    const refmod_channel_t ch = {.amplitude = 150, .noise = 75, .cfo_hz = 70e3};
    refmod_receive(&ch, re, im, N, words, &seed);
    FILE *const f = fopen(path, "wb");
    if (!f)
        return 1;
    const bool ok = fwrite(words, sizeof words[0], N, f) == N;
    return fclose(f) || !ok;
}

/*
 * Samples in the text format of the bring-up command "sdump" on stdin: eight times 8192 samples with
 * the beginning of a frame. The fixture is synthetic, see gen_synthetic_bursts.c: weak data frames
 * with frame control 0x8841 and the test PAN 0x1062.
 */
static struct {
    int sfd, octets;
    uint8_t psdu[127];
} seen;

static bool on_replay(void *ctx, const zb_demod_event_t *ev)
{
    (void)ctx;
    if (ev->kind == ZB_DEMOD_EV_SFD)
        seen.sfd++;
    if (ev->kind == ZB_DEMOD_EV_BYTE && seen.sfd == 1)
        seen.psdu[seen.octets++] = ev->value;
    return true;
}

static int replay(void)
{
    static uint32_t words[32768];
    static zb_demod_t rx;
    static char line[4096];
    int bursts = 0, header[2] = {0, 0}, full[2] = {0, 0};
    uint32_t n = 0;
    while (fgets(line, sizeof line, stdin)) {
        if (!strncmp(line, "DUMP ch", 7)) {
            n = 0;
        } else if (!strncmp(line, "DUMP end", 8)) {
            bursts++;
            for (int v = 0; v < 2; v++) {
                memset(&seen, 0, sizeof seen);
                variants[v].init(&rx, on_replay, NULL);
                for (uint32_t k = 0; k < n; k += 1024)
                    variants[v].feed(&rx, words + k, n - k < 1024 ? n - k : 1024, k);
                header[v] += seen.sfd > 0;
                full[v] += seen.octets >= 5 && seen.psdu[0] == 0x41 && seen.psdu[1] == 0x88 &&
                           seen.psdu[3] == 0x62 && seen.psdu[4] == 0x10;
            }
        } else {
            for (const char *c = line; strspn(c, "0123456789abcdef") >= 7 && n < 32768; c += 7) {
                char word[8] = {0};
                memcpy(word, c, 7);
                words[n++] = (uint32_t)strtoul(word, NULL, 16);
            }
        }
    }
    for (int v = 0; v < 2; v++)
        printf("%s: %d recordings, SFD found in %d, frame control and PAN right in %d\n",
               variants[v].name, bursts, header[v], full[v]);
    /* One of the eight is hit by a 14 dB stronger signal from the third octet on. */
    return bursts != 8 || header[1] != 8 || full[1] < 7;
}

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1e9 + (double)t.tv_nsec;
}

static void table_noise_only(void)
{
    printf("\n### Noise only\n\n| variant | seconds | locks/s | SFD events | good frames |\n"
           "|---|---|---|---|---|\n");
    static uint32_t words[1024];
    static zb_demod_t rx[2];
    expect_t none = {.psdu = (const uint8_t *)"", .len = 0};
    uint64_t seed = 99;
    const int blocks = frames * 15625 / 100; /* 10 s at 1000 frames */
    for (int v = 0; v < 2; v++)
        variants[v].init(&rx[v], on_event, &none);
    static const float zero[1024];
    const refmod_channel_t ch = {.noise = 30};
    for (int b = 0; b < blocks; b++) {
        refmod_receive(&ch, zero, zero, 1024, words, &seed);
        for (int v = 0; v < 2; v++)
            variants[v].feed(&rx[v], words, 1024, (uint32_t)b * 1024u);
    }
    const double seconds = blocks * 64e-6;
    for (int v = 0; v < 2; v++)
        printf("| %s | %.1f | %.0f | %u | %u |\n", variants[v].name, seconds,
               rx[v].stats.sync / seconds, rx[v].stats.sfd, rx[v].stats.good);
}

static void table_speed(void)
{
    printf("\n### Host speed (relative comparison only)\n\n| what | ns per sample |\n|---|---|\n");
    enum { N = 1024 * 72 };
    static float re[2][N], im[2][N];
    static uint32_t words[2][N];
    uint64_t seed = 5;
    uint8_t psdu[127], ppdu[133];
    for (int k = 0; k < 1; k++) {
        refmod_random_psdu(psdu, 127, &seed);
        refmod_ppdu(ppdu, psdu, 127);
        refmod_add(re[1], im[1], N, ppdu, 133, 2000);
    }
    for (int f = 0; f < 2; f++) {
        const refmod_channel_t ch = {.amplitude = 150, .noise = 30, .cfo_hz = 50e3};
        refmod_receive(&ch, re[f], im[f], N, words[f], &seed);
    }
    static zb_demod_t rx;
    expect_t e = {.psdu = psdu, .len = 127};
    for (int v = 0; v < 2; v++)
        for (int f = 0; f < 2; f++) {
            double best = 1e30;
            for (int r = 0; r < 50; r++) {
                variants[v].init(&rx, on_event, &e);
                const double t = now();
                for (uint32_t k = 0; k < N; k += 1024)
                    variants[v].feed(&rx, words[f] + k, 1024, k);
                const double d = now() - t;
                best = d < best ? d : best;
            }
            printf("| zb_demod_feed, %s, %s | %.2f |\n", variants[v].name,
                   f ? "95 % in a frame" : "noise", best / (double)N);
        }
    static zb_mod_lut_t lut;
    static uint32_t bank[24 * 640];
    zb_mod_wave_t wave;
    zb_mod_t mod;
    for (int l = 0; l < 2; l++) {
        zb_mod_wave_init(&wave, 230, false, l ? &lut : NULL);
        if (!zb_mod_init(&mod, &wave, psdu, 127))
            return;
        double best = 1e30;
        for (int r = 0; r < 200; r++) {
            const double t = now();
            zb_mod_render(&mod, 24 * 640, bank, 24 * 640);
            const double d = now() - t;
            best = d < best ? d : best;
        }
        printf("| zb_mod_render, %s | %.2f |\n", l ? "LUT" : "no LUT", best / (24 * 640));
    }
    zb_energy_t en;
    zb_energy_reset(&en);
    const double t = now();
    for (int r = 0; r < 1000; r++)
        zb_energy_add(&en, words[1] + 1024 * (r % 72), 1024, 8);
    printf("| zb_energy_add, stride 8, per sample of the block | %.3f |\n",
           (now() - t) / 1024000);
}

int main(int argc, char **argv)
{
    static const struct {
        const char *name;
        void (*fn)(void);
    } tables[] = {{"snr", table_snr},       {"cfo", table_cfo},     {"amplitude", table_amplitude},
                  {"dc", table_dc},         {"seams", table_seams}, {"interferer", table_interferer},
                  {"burst", table_burst},   {"noise", table_noise_only}, {"speed", table_speed}};
    bool chosen = false;
    bool smoke = false;
    for (int k = 1; k < argc; k++) {
        if (!strcmp(argv[k], "--smoke")) {
            smoke = true;
        } else if (!strcmp(argv[k], "--dump") && k + 1 < argc) {
            return dump(argv[k + 1]);
        } else if (!strcmp(argv[k], "--replay")) {
            return replay();
        } else if (!strcmp(argv[k], "--frames") && k + 1 < argc) {
            frames = atoi(argv[++k]);
        } else if (!strcmp(argv[k], "--variant") && k + 1 < argc) {
            k++;
            enabled[0] = !strcmp(argv[k], "reference");
            enabled[1] = !enabled[0];
        } else {
            for (size_t t = 0; t < sizeof tables / sizeof tables[0]; t++)
                if (!strcmp(argv[k], tables[t].name)) {
                    tables[t].fn();
                    chosen = true;
                }
        }
    }
    if (smoke) { /* ctest: the program runs, and the kept variant is not the worse one */
        setup_t s = base(6);
        double p[2];
        per(&s, 20, 100, p);
        printf("smoke: PER %% at +6 dB: reference %.1f, coherent %.1f\n", p[0], p[1]);
        return p[1] > 1.0 || p[1] > p[0];
    }
    printf("Frames per point: %d with a 20-octet PSDU, %d with 127 octets. Values are packet error "
           "rates in %%.\n", frames, frames / 4);
    for (size_t t = 0; !chosen && t < sizeof tables / sizeof tables[0]; t++)
        tables[t].fn();
    return 0;
}
