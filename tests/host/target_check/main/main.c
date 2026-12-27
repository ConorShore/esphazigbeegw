// SPDX-License-Identifier: AGPL-3.0-or-later
/* References every part of the three components so that they are compiled and linked. */
#include <stdio.h>

#include "spinel_codec.h"
#include "spinel_rcp.h"
#include "zb_demod.h"
#include "zb_energy.h"
#include "zb_mac_rx.h"
#include "zb_mac_tx.h"
#include "zb_mod.h"
#include "zb_srcmatch.h"

_Static_assert(ATOMIC_INT_LOCK_FREE == 2, "zb_spsc needs lock-free 32-bit atomics");

void app_main(void); /* ESP-IDF declares it only where it calls it */

/* Something the compiler cannot see through, so that the table below stays in the image. */
static void (*volatile sink)(void);

void app_main(void)
{
    /* One table of functions with different types: ISO C has no common object pointer for them, only the
     * rule that any function pointer survives a cast to another function pointer type. Nothing is called. */
#define KEEP(f) ((void (*)(void))(f))
    static void (*const keep[])(void) = {
        KEEP(zb_mod_wave_init), KEEP(zb_mod_init), KEEP(zb_mod_samples), KEEP(zb_mod_render),
        KEEP(zb_mod_patch), KEEP(zb_mod_bank_count), KEEP(zb_mod_bank), KEEP(zb_demod_init),
        KEEP(zb_demod_reset), KEEP(zb_demod_feed), KEEP(zb_demod_in_frame), KEEP(zb_demod_frame_end),
        KEEP(zb_energy_add), KEEP(zb_energy_merge), KEEP(zb_energy_dbm), KEEP(zb_srcmatch_init),
        KEEP(zb_srcmatch_update_short), KEEP(zb_srcmatch_update_ext), KEEP(zb_srcmatch_pending_short),
        KEEP(zb_srcmatch_pending_ext), KEEP(zb_mac_rx_begin), KEEP(zb_mac_rx_byte), KEEP(zb_mac_rx_end),
        KEEP(zb_mac_build_ack), KEEP(zb_txq_push), KEEP(zb_txq_peek), KEEP(zb_txq_pop),
        KEEP(zb_mac_tx_init), KEEP(zb_mac_tx_start), KEEP(zb_mac_tx_event), KEEP(spinel_put_uint),
        KEEP(spinel_rcp_init), KEEP(spinel_rcp_rx), KEEP(spinel_rcp_poll),
    };
#undef KEEP
    for (size_t i = 0; i < sizeof keep / sizeof keep[0]; i++)
        sink = keep[i];
    printf("%u functions\n", (unsigned)(sizeof keep / sizeof keep[0]));
    printf("demod %u lut %u srcmatch %u txq %u rcp %u rx_frame %u\n", (unsigned)sizeof(zb_demod_t),
           (unsigned)sizeof(zb_mod_lut_t), (unsigned)sizeof(zb_srcmatch_t),
           (unsigned)sizeof(zb_txq_t), (unsigned)sizeof(spinel_rcp_t),
           (unsigned)sizeof(rcp_rx_frame_t));
}
