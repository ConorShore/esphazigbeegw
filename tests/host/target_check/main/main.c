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

void app_main(void)
{
    const void *const keep[] = {
        zb_mod_wave_init, zb_mod_init, zb_mod_samples, zb_mod_render, zb_mod_patch,
        zb_mod_bank_count, zb_mod_bank, zb_demod_init, zb_demod_reset, zb_demod_feed,
        zb_demod_in_frame, zb_demod_frame_end, zb_energy_add, zb_energy_merge, zb_energy_dbm,
        zb_srcmatch_init, zb_srcmatch_update_short, zb_srcmatch_update_ext,
        zb_srcmatch_pending_short, zb_srcmatch_pending_ext, zb_mac_rx_begin, zb_mac_rx_byte,
        zb_mac_rx_end, zb_mac_build_ack, zb_txq_push, zb_txq_peek, zb_txq_pop, zb_mac_tx_init,
        zb_mac_tx_start, zb_mac_tx_event, spinel_put_uint, spinel_rcp_init, spinel_rcp_rx,
        spinel_rcp_poll,
    };
    for (size_t i = 0; i < sizeof keep / sizeof keep[0]; i++)
        printf("%p\n", keep[i]);
    printf("demod %u lut %u srcmatch %u txq %u rcp %u rx_frame %u\n", (unsigned)sizeof(zb_demod_t),
           (unsigned)sizeof(zb_mod_lut_t), (unsigned)sizeof(zb_srcmatch_t),
           (unsigned)sizeof(zb_txq_t), (unsigned)sizeof(spinel_rcp_t),
           (unsigned)sizeof(rcp_rx_frame_t));
}
