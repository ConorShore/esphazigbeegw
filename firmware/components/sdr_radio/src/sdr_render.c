/*
 * sdr_render.c - keeps DAC bank 0 filled with what core 1 asked for (ACK, or first bank of a frame).
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Core 0, priority above everything of ours, code in IRAM. Works in steps of one symbol (about 9 us)
 * and looks for a newer job after each one. A symbol already in the bank with the same value is kept,
 * so going from one ACK to the next costs only the sequence number, frame-pending and FCS symbols,
 * and going from a staged data frame back to an ACK reuses preamble and SFD.
 */
#include "sdr_exp.h"
#include "sdr_priv.h"

static zb_mod_t mod;      /* what bank 0 is to hold */
static uint32_t valid;    /* bit s: symbol s of mod is in the bank */
static uint32_t wanted;   /* job id of mod */

static inline unsigned symbol(const zb_mod_t *m, unsigned s)
{
    return (unsigned)(m->ppdu[s / 2u] >> ((s & 1u) * 4u)) & 15u;
}

static inline unsigned in_bank(const zb_mod_t *m)
{
    return m->symbols < SDR_SYMS_PER_BANK ? m->symbols : SDR_SYMS_PER_BANK;
}

/* Take the newest job; older ones are void. */
static bool fetch(void)
{
    uint32_t i;
    bool any = false;
    while (zb_spsc_can_pop(&sdr.jobs, &i)) {
        const sdr_job_t *j = &sdr.job_slot[i];
        const unsigned was = in_bank(&mod), is = in_bank(&j->mod);
        if (j->fresh)
            valid = 0;
        for (unsigned s = 0; s < SDR_SYMS_PER_BANK; s++)
            if (s >= was || s >= is || symbol(&mod, s) != symbol(&j->mod, s))
                valid &= ~(1u << s);
        /* The last symbol is followed by the Q tail instead of another symbol. */
        if (mod.symbols != j->mod.symbols && is)
            valid &= ~(1u << (is - 1u));
        mod = j->mod;
        wanted = j->id;
        zb_spsc_pop(&sdr.jobs);
        any = true;
    }
    return any;
}

void sdr_render_task(void *arg)
{
    (void)arg;
    uint32_t *const bank = sdr_bank(0);
    for (;;) {
        (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        if (!fetch())
            continue;
        for (;;) {
            const unsigned n = in_bank(&mod);
            const uint32_t missing = ~valid & ((1u << n) - 1u);
            if (missing) {
                const unsigned s = (unsigned)__builtin_ctz(missing);
                zb_mod_patch(&mod, s, 1, bank);
                valid |= 1u << s;
            } else {
                if (mod.symbols <= SDR_SYMS_PER_BANK) /* zb_mod_bank plays 20 words past the tail */
                    for (unsigned k = 0; k < ZB_MOD_TAIL + XP_TAIL_PAD; k++)
                        bank[n * ZB_TX_SPS + ZB_MOD_TAIL + k] = 0;
                atomic_store_explicit(&sdr.job_done, wanted, memory_order_release);
                if (!fetch())
                    break;
                continue;
            }
            (void)fetch();
        }
    }
}
