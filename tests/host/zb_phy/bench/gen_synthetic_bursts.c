// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * gen_synthetic_bursts.c - writes the SYNTHETIC fixture for "phy_bench --replay" to stdout, in the
 * text format of the bring-up command "sdump". Nothing in it was received: the samples come from the
 * reference modulator (refmod.c) and its channel model.
 *
 *   gen_synthetic_bursts | gzip -9n > tests/host/zb_phy/bench/synthetic-weak-bursts.log.gz
 *
 * Eight recordings of 8192 samples (512 us at 16 MS/s), each with the beginning of a broadcast data
 * frame of the test PAN 0x1062 (MAC header and the first payload octet; the rest does not fit).
 * Amplitude (4.2 to 5.0 LSB), carrier offset (+81 kHz) and DC offset are of the size that
 * docs/measurements/M1-bringup.md reports for a weak signal. The SNR is 6 dB in 2 MHz, 2 dB more than
 * there: at 4 dB the demodulator misses some frames by design. In the last recording a second, 14 dB stronger 802.15.4 signal
 * starts at the third octet of the frame, so its header cannot be read; the SFD can.
 */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "refmod.h"

enum { BURSTS = 8, SAMPLES = 8192, PSDU = 50, OCTET = 512, GAIN = 64, SNR_2MHZ = 6 };

int main(void)
{
    static float re[SAMPLES], im[SAMPLES], re2[SAMPLES], im2[SAMPLES];
    static uint32_t words[SAMPLES];
    uint64_t seed = 0x53594e5448ull;
    printf("# SYNTHETIC samples from gen_synthetic_bursts.c (reference modulator). Not a recording.\n");
    for (int b = 0; b < BURSTS; b++) {
        /* Frame control 0x8841, sequence, PAN 0x1062, broadcast, source 0x1234; random payload. The
         * FCS does not match, but it lies far behind the end of the recording. */
        const uint8_t header[9] = {0x41, 0x88, (uint8_t)b, 0x62, 0x10, 0xff, 0xff, 0x34, 0x12};
        uint8_t psdu[PSDU], ppdu[6 + PSDU];
        refmod_random_psdu(psdu, PSDU, &seed);
        memcpy(psdu, header, sizeof header);
        const size_t octets = refmod_ppdu(ppdu, psdu, PSDU);
        memset(re, 0, sizeof re);
        memset(im, 0, sizeof im);
        /* Any sample phase and fraction of a sample; at least nine PSDU octets fit. */
        const double start = 300 + 200 * refmod_uniform(&seed);
        refmod_add(re, im, SAMPLES, ppdu, octets, start);

        const double amplitude = 4.2 + 0.8 * refmod_uniform(&seed);
        if (b == BURSTS - 1) {
            memset(re2, 0, sizeof re2);
            memset(im2, 0, sizeof im2);
            refmod_random_psdu(psdu, PSDU, &seed);
            refmod_add(re2, im2, SAMPLES, ppdu, refmod_ppdu(ppdu, psdu, PSDU), start + 8 * OCTET);
            const double gain = pow(10, 14 / 20.0);
            for (int k = 0; k < SAMPLES; k++) { /* its carrier is 50 kHz away from the wanted one */
                const double p = 6.283185307179586 * -50e3 / 16e6 * k + 1;
                re[k] += (float)(gain * ((double)re2[k] * cos(p) - (double)im2[k] * sin(p)));
                im[k] += (float)(gain * ((double)re2[k] * sin(p) + (double)im2[k] * cos(p)));
            }
        }
        const refmod_channel_t ch = {
            .amplitude = amplitude,
            .cfo_hz = 81e3,
            .phase = 6.283185307179586 * refmod_uniform(&seed),
            .noise = refmod_noise_for(amplitude, SNR_2MHZ - 9), /* 9 dB: 2 to 16 MHz */
            .dc_i = -20,
            .dc_q = -10,
        };
        const size_t n = refmod_receive(&ch, re, im, SAMPLES, words, &seed);
        printf("DUMP ch=0 count=%zu gain=%d synthetic burst=%d\n", n, GAIN, b);
        for (size_t k = 0; k < n; k++)
            printf("%07x%s", (unsigned)(words[k] | (uint32_t)GAIN << 20), k % 16 == 15 ? "\n" : "");
        printf("DUMP end\n");
    }
    return fflush(stdout) || ferror(stdout);
}
