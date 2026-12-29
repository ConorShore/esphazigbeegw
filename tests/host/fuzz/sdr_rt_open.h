// SPDX-License-Identifier: AGPL-3.0-or-later
/* What sdr_rt_open.c shows of the radio loop, which otherwise keeps it to itself. */
#ifndef ZB_SDR_RT_OPEN_H
#define ZB_SDR_RT_OPEN_H

#include "sdr_priv.h"

/** The frame that the demodulator finished last. */
typedef struct {
    const uint8_t *psdu;
    uint8_t len;
    uint32_t end_cycle; /**< CPU cycle at which it ended on air, as the loop reckons. */
} sdr_rt_frame_t;

void sdr_rt_forget(void);                  /**< As after a restart of the chip. */
const zb_mac_rx_cfg_t *sdr_rt_cfg(void);   /**< The configuration in use on core 1. */
bool sdr_rt_sends_data(void);              /**< The DAC plays a frame of the host, not an ACK. */
bool sdr_rt_frame_ended(void);             /**< A frame has ended and is not handled yet. */
sdr_rt_frame_t sdr_rt_frame(void);

#endif /* ZB_SDR_RT_OPEN_H */
