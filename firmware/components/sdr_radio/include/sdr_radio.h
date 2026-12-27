/*
 * sdr_radio.h - the 802.15.4 radio of the ESP32-S3: rcp_radio_ops_t on top of esp_sdr.
 * SPDX-License-Identifier: AGPL-3.0-or-later
 * Links the GPL radio driver esp_sdr.
 *
 * Core 1 runs one task with interrupts masked (src/sdr_rt.c); core 0 runs the host task (the only
 * caller of the ops) and a high-priority task that renders transmit waveforms (src/sdr_render.c).
 * Contract: docs/INTERFACES.md sections 3 and 4. As built: docs/RCP-FIRMWARE.md.
 */
#ifndef SDR_RADIO_H
#define SDR_RADIO_H

#include <stdbool.h>
#include <stdint.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#include "rcp_radio.h"

/** ACK slack bins, margin before the 192 us target in us, measured when the DAC could have been
 *  armed: [0] more than 100 late (suppressed), [1] 100..10 late, [2] 10..0 late, then on time by
 *  [3] 0..10, [4] 10..20, ... [12] 90 and more. */
#define SDR_SLACK_BINS 13u

/** Counters beyond rcp_radio_stats_t. Free-running, written by core 1 without a lock. */
typedef struct {
    uint32_t windows;          /**< Times the capture engine was (re)started. */
    uint32_t blocks;
    uint32_t late_blocks;      /**< Full blocks whose bank was switched over 48 samples (3 us) late. */
    uint32_t lag_max;          /**< Largest such delay, samples. */
    uint32_t seam_bad;         /**< Bank-switch sentinel disagreed with the write index. */
    uint32_t capture_stalls;   /**< Write index stood still; capture restarted. */
    uint32_t gain_lost;        /**< Samples carried another gain index; gain forced again. */
    uint32_t sfd;
    uint32_t aborted;          /**< Frames broken off after their SFD. */
    uint32_t ack_not_staged;   /**< Part of ack_suppressed: waveform not ready. */
    uint32_t ack_fault;        /**< Part of ack_suppressed: front end or DAC. */
    uint32_t ack_slack[SDR_SLACK_BINS];
    uint32_t tx_dac_fault;     /**< DAC did not finish, or the front end refused. */
    uint32_t tx_render_late;   /**< A DAC bank was not rendered when its predecessor ended; frame given up. */
    uint32_t tx_render_max;    /**< Longest rendering of one bank, cycles. */
    uint32_t front_end_max;    /**< Longest switch to transmit, cycles. */
    uint32_t rx_back_max;      /**< Longest time from the end of our frame to a running receiver, cycles. */
    uint32_t tune_slow;        /**< Retunes that took too long (PLL calibration timed out) and were repeated. */
    uint32_t tune_us_max;      /**< Longest retune, us. */
    uint32_t job_overflow;     /**< Waveform job ring full. */
    uint32_t tune_errors;      /**< esp_sdr_set_freq failed, -ERANGE included. Tried 3 times, then the op fails. */
    uint32_t result_overflow;  /**< Must stay 0. */
    uint32_t samples16;        /**< Samples processed, / 16. With the next two: cycles per sample. */
    uint32_t block_cycles16;   /**< Cycles from bank switch to the end of the block's work, / 16. */
    uint32_t feed_cycles16;    /**< Part of it in the demodulator, MAC callbacks and ACK, / 16. */
    uint32_t end_delay_n;      /**< Frames whose END reached the MAC, and the time since ... */
    uint32_t end_delay_sum;    /**< ... the frame ended on air, us. */
    uint32_t end_delay_max;
    uint32_t cmd_timeouts;     /**< Written by the host task: core 1 did not answer an op. */
} sdr_radio_diag_t;

/**
 * Start the radio driver, the radio task (core 1) and the renderer (core 0). Blocks until the
 * driver is up (tens of ms). Call once, from core 0, before any other task needs core 1.
 * @param host_task notified (xTaskNotifyGive) whenever ops->process() has work
 */
bool sdr_radio_start(rcp_radio_t *out, TaskHandle_t host_task);

/**
 * Pause handshake: when this returns true, core 1 has stopped the radio, has interrupts enabled and
 * is blocked, so flash may be erased or written. Waits for a transmission in progress. Host task
 * only. Frames arriving meanwhile are lost.
 */
bool sdr_radio_pause(void);
void sdr_radio_resume(void);

/** Increases at least every few ms while core 1 is healthy (also when paused or disabled); for up
 *  to 5 ms during a retune it does not. */
uint32_t sdr_radio_heartbeat(void);

void sdr_radio_get_diag(sdr_radio_diag_t *out);

/** Called by ops->platform_reset before esp_restart(). Optional; host task. */
void sdr_radio_on_platform_reset(void (*fn)(void));

#ifdef CONFIG_SDR_RADIO_LINK_EXP
/** Link experiment. ver (no spaces, must stay valid) identifies the image in the XP lines. */
void sdr_exp_start(const char *ver);
/** Next record as text, if there is one. The first line and one every 30 s is XP. Host task only. */
bool sdr_exp_line(char *dst, size_t cap);
#endif

#endif /* SDR_RADIO_H */
