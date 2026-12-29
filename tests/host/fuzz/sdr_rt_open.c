// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * The radio loop of the firmware as it is, plus the few looks into its private state that the sdr_radio target needs.
 * On the chip that state is cleared by a restart, and there is no other way to clear it.
 */
#include "../../../firmware/components/sdr_radio/src/sdr_rt.c"

#include "sdr_rt_open.h"

void sdr_rt_forget(void) { memset(&g, 0, sizeof g); }
const zb_mac_rx_cfg_t *sdr_rt_cfg(void) { return &g.cfg; }
/* Not by the state of the transmission: an ACK may be sent while a frame of the host waits for its first bank. */
bool sdr_rt_sends_data(void) { return g.job == JOB_DATA; }
bool sdr_rt_frame_ended(void) { return g.ended; }

sdr_rt_frame_t sdr_rt_frame(void)
{
    return (sdr_rt_frame_t){.psdu = g.psdu, .len = g.len, .end_cycle = cycle_of(g.end_sample)};
}
