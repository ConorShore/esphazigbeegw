// SPDX-License-Identifier: AGPL-3.0-or-later
/* Linked with zb_phy for the ESP32-S3 and run in lx7sim.py, not on hardware. */
#include "zb_demod.h"
#include "zb_energy.h"
#include "zb_mod.h"

/* What lx7sim.py finds by name in the ELF file: nothing here is called from C. */
extern uint32_t words[1024];
extern uint32_t events[8];
void h_init(void);
void h_callback(void);
void h_feed(uint32_t n, uint32_t first);
void h_render(void);
void h_patch(void);
void h_slice(void);
void h_energy(void);

static zb_demod_t rx;
static zb_mod_lut_t lut;
static zb_mod_wave_t wave;
static zb_mod_t mod;
static uint32_t bank[24 * 640 + 40];
static zb_energy_t energy;
uint32_t words[1024];
uint32_t events[8];

static bool on_event(void *ctx, const zb_demod_event_t *ev)
{
    (void)ctx;
    events[ev->kind]++;
    events[5] += ev->fcs_ok;
    return true;
}

void h_init(void)
{
    zb_demod_init(&rx, on_event, NULL);
    zb_mod_wave_init(&wave, 230, false, &lut);
    uint8_t psdu[127];
    for (unsigned k = 0; k < 127u; k++)
        psdu[k] = (uint8_t)(k * 73u);
    (void)zb_mod_init(&mod, &wave, psdu, 127);
    zb_energy_reset(&energy);
}
void h_callback(void)
{
    static const zb_demod_event_t ev = {.kind = ZB_DEMOD_EV_ABORT};
    (void)on_event(NULL, &ev);
}
void h_feed(uint32_t n, uint32_t first) { (void)zb_demod_feed(&rx, words, n, first); }
void h_render(void) { zb_mod_render(&mod, 24 * 640, bank, 24 * 640); }
void h_patch(void) { zb_mod_patch(&mod, 16, 7, bank); }
void h_slice(void) { zb_mod_render(&mod, 640, bank, 640); }
void h_energy(void) { zb_energy_add(&energy, words, 1024, 8); }

/* The ROM versions on the chip are at least as fast as these. */
void *memcpy(void *restrict d, const void *restrict s, size_t n);
void *memset(void *d, int c, size_t n);
__attribute__((optimize("no-tree-loop-distribute-patterns"))) void *memcpy(void *restrict d,
                                                                         const void *restrict s, size_t n)
{
    uint32_t *a = d;
    const uint32_t *b = s;
    for (; n >= 16u; n -= 16u, a += 4, b += 4) {
        const uint32_t p = b[0], q = b[1], r = b[2], t = b[3];
        a[0] = p;
        a[1] = q;
        a[2] = r;
        a[3] = t;
    }
    for (; n >= 4u; n -= 4u)
        *a++ = *b++;
    uint8_t *e = (uint8_t *)a;
    const uint8_t *f = (const uint8_t *)b;
    while (n--)
        *e++ = *f++;
    return d;
}
__attribute__((optimize("no-tree-loop-distribute-patterns"))) void *memset(void *d, int c, size_t n)
{
    uint8_t *a = d;
    while (n--)
        *a++ = (uint8_t)c;
    return d;
}
