// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * refmod.h - test helper: an independent floating-point O-QPSK modulator and channel model at
 * 16 MS/s. Shares no code with zb_mod.c; the chip table is typed in from the standard.
 */
#ifndef REFMOD_H
#define REFMOD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/** IEEE 802.15.4-2006 Table 24, all 16 rows; bit 31 = c0. */
extern const uint32_t refmod_chips[16];

/** Baseband of a PPDU (octets from the preamble on) at time t in chips (0.5 us). */
void refmod_iq(const uint8_t *ppdu, size_t octets, double t_chips, double *i, double *q);

/** Standard normal numbers and uniform ones. State: any seed but 0. */
double refmod_gauss(uint64_t *state);
double refmod_uniform(uint64_t *state);

typedef struct {
    double amplitude;  /* LSB */
    double cfo_hz;
    double phase;      /* radians at sample 0 */
    double noise;      /* standard deviation per I and per Q, LSB */
    double dc_i, dc_q;
    bool invert;       /* spectrum inversion: Q negated */
    double interferer; /* amplitude of an 802.15.4-like signal, LSB */
    double interferer_hz;
    int seam_garbage;  /* first N samples of each 1024 replaced by random words */
    int seam_drop;     /* N samples missing at each 1024-sample seam */
} refmod_channel_t;

/** SNR in dB in the 16 MHz sample bandwidth -> noise for a channel of this amplitude. */
double refmod_noise_for(double amplitude, double snr_db);

/** Wrap a PSDU (with FCS) into preamble, SFD, PHR. @return PPDU octets */
size_t refmod_ppdu(uint8_t *ppdu, const uint8_t *psdu, uint8_t len);
/** Random PSDU with a valid FCS (own CRC). */
void refmod_random_psdu(uint8_t *psdu, uint8_t len, uint64_t *state);

/** Add a unit-amplitude PPDU to re/im (n samples), first chip at sample position start. */
void refmod_add(float *re, float *im, size_t n, const uint8_t *ppdu, size_t octets, double start);

/**
 * Apply the channel to the clean baseband re/im and quantise to receive words. Rounds and clips to
 * 10 bits. @return words written (fewer than n when samples are dropped)
 */
size_t refmod_receive(const refmod_channel_t *ch, const float *re, const float *im, size_t n,
                      uint32_t *words, uint64_t *state);

#endif
