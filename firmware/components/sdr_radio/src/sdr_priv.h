/* sdr_priv.h - state shared by the three parts of sdr_radio. SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef SDR_PRIV_H
#define SDR_PRIV_H

#include <stdatomic.h>

#include "sdkconfig.h"

#include "sdr_radio.h"
#include "zb_energy.h"
#include "zb_mac_rx.h"
#include "zb_mac_tx.h"
#include "zb_mod.h"
#include "zb_spsc.h"
#include "zb_srcmatch.h"

#define SDR_SYMS_PER_BANK 24u
#define SDR_DAC_SEAM 14u /* ESP_SDR_SEAM_CYCLES / 6, checked in sdr_rt.c */
#define SDR_RESULT_SLOTS 16u
#define SDR_JOB_SLOTS 8u

/* The three 64 KiB radio banks. Bank 0 is only ever transmitted from; capture alternates 1 and 2. */
#ifndef SDR_BANKS /* host_test puts them elsewhere */
#define SDR_BANKS ((uint32_t *)0x3fcb0000u)
#endif
static inline uint32_t *sdr_bank(unsigned n) { return SDR_BANKS + n * 16384u; }

/* ---- host -> core 1: one command at a time ------------------------------------------------- */

typedef enum {
    SDR_CMD_ENABLE, /* arg */
    SDR_CMD_RX_ON,
    SDR_CMD_CHANNEL,
    SDR_CMD_PAN,
    SDR_CMD_SHORT,
    SDR_CMD_EXT,
    SDR_CMD_PROMISC,
    SDR_CMD_RESET,
    SDR_CMD_PAUSE
} sdr_cmd_kind_t;

typedef enum { SDR_SCAN_IDLE = 0, SDR_SCAN_WANTED, SDR_SCAN_RUNNING, SDR_SCAN_READY } sdr_scan_state_t;

/* ---- core 1 -> renderer -------------------------------------------------------------------- */

typedef struct {
    uint32_t id;
    bool fresh; /* bank 0 holds something the renderer does not know about */
    zb_mod_t mod;
} sdr_job_t;

typedef struct {
    TaskHandle_t radio_task, render_task, host_task;

    struct {
        sdr_cmd_kind_t kind;
        uint64_t arg;
        rcp_err_t result;
        _Atomic uint32_t posted, done;
    } cmd;
    _Atomic uint32_t resume; /* pause ends */
    _Atomic uint32_t heartbeat;

    /* written by the host at any time, read by core 1 */
    _Atomic int32_t tx_dbm;
    _Atomic uint32_t epoch;

    struct {
        uint8_t channel; /* host, before WANTED */
        uint16_t ms;
        int8_t dbm; /* core 1, before READY */
        _Atomic uint32_t state;
    } scan;

    zb_srcmatch_t match;
    zb_txq_t txq;
    zb_mac_tx_t tx;
    zb_spsc_t rx_ring;
    rcp_rx_frame_t rx_slot[RCP_RX_QUEUE_LEN];
    zb_spsc_t result_ring;
    rcp_tx_result_t result_slot[SDR_RESULT_SLOTS];

    /* newest 128 us of energy: seq is odd while core 1 writes; valid is 0 when not receiving */
    struct {
        _Atomic uint32_t seq;
        _Atomic uint32_t valid;
        zb_energy_t e[2];
    } rssi;

    zb_mod_wave_t wave;
    zb_spsc_t jobs;
    sdr_job_t job_slot[SDR_JOB_SLOTS];
    _Atomic uint32_t job_done; /* id of the job that bank 0 now satisfies */

    rcp_radio_stats_t stats;
    sdr_radio_diag_t diag;
} sdr_shared_t;

extern sdr_shared_t sdr;
extern const zb_energy_cal_t sdr_cal;

void sdr_radio_task(void *arg);  /* core 1 */
void sdr_render_task(void *arg); /* core 0 */

/* Highest ladder step whose nominal power is not above dbm, else 0. IRAM. */
int sdr_tx_step(int dbm);
int sdr_tx_step_dbm(int step);

#endif /* SDR_PRIV_H */
