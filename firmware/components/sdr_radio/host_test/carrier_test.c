/* carrier_test.c - zb_demod_carrier(): sign and scale. SPDX-License-Identifier: AGPL-3.0-or-later */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "refmod.h"
#include "zb_demod.h"

static int good;
static bool on_event(void *ctx, const zb_demod_event_t *ev)
{
    (void)ctx;
    good += ev->kind == ZB_DEMOD_EV_END && ev->fcs_ok;
    return ev->kind != ZB_DEMOD_EV_END; /* as sdr_rt.c: read it before noise can start a false preamble */
}

int main(void)
{
    enum { MAX = 60000, LEN = 40 };
    static float re[MAX], im[MAX];
    static uint32_t words[MAX];
    static zb_demod_t rx;
    static const double khz[] = {-100, -40, -5, 0, 5, 40, 100};
    uint64_t seed = 7;
    double worst = 0;
    for (unsigned k = 0; k < sizeof khz / sizeof khz[0]; k++)
        for (int round = 0; round < 20; round++) {
            uint8_t psdu[LEN], ppdu[133];
            refmod_random_psdu(psdu, LEN, &seed);
            const size_t octets = refmod_ppdu(ppdu, psdu, LEN), n = octets * 512 + 2400;
            memset(re, 0, sizeof re);
            memset(im, 0, sizeof im);
            refmod_add(re, im, n, ppdu, octets, 1000.3);
            /* refmod turns by exp(+j 2 pi f t): a sender above our centre frequency */
            const refmod_channel_t ch = {.amplitude = 60, .cfo_hz = khz[k] * 1e3, .phase = round * 0.3,
                                         .noise = refmod_noise_for(60, 10)};
            const size_t m = refmod_receive(&ch, re, im, n, words, &seed);
            zb_demod_init(&rx, on_event, NULL);
            good = 0;
            (void)zb_demod_feed(&rx, words, (uint32_t)m, 0);
            zb_demod_reset(&rx); /* as before an ACK: the value must survive */
            const int32_t carrier = zb_demod_carrier(&rx);
            const double got = (double)carrier * 2000.0 / 4294967296.0, off = fabs(got - khz[k]);
            if (off > worst)
                worst = off;
            if (good != 1 || off > 5) {
                printf("FAIL carrier %+.0f kHz reads %+.2f, %d frames\n", khz[k], got, good);
                return 1;
            }
        }
    printf("carrier offset: worst error %.2f kHz at -100 to +100 kHz\n", worst);
    return 0;
}
