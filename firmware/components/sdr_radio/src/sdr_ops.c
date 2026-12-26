/*
 * sdr_ops.c - rcp_radio_ops_t, host task side (core 0, in flash).
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Configuration goes through the one-command mailbox and waits; transmit requests, results, received
 * frames, source match, power, CCA threshold and RSSI never wait for core 1.
 */
#include <string.h>

#include "esp_log.h"
#include "esp_mac.h"
#include "esp_rom_sys.h"
#include "esp_system.h"
#include "esp_timer.h"

#include "sdr_os.h"

#include "sdr_priv.h"

#define CMD_TIMEOUT_US 1000000 /* a transmission may take 0.43 s, a retune 4 ms */
#define CCA_DEFAULT_DBM (-75)
#define SENSITIVITY_DBM (-92) /* estimate: 4 dB SNR in 2 MHz at the assumed noise floor */

sdr_shared_t sdr;

static const char TAG[] = "sdr_radio";
static const rcp_radio_callbacks_t *callbacks;
static void *callbacks_ctx;
static bool enabled;
static void (*on_platform_reset)(void);

/* ---- mailbox --------------------------------------------------------------------------------- */

static bool cmd_wait(uint32_t n)
{
    const int64_t begin = esp_timer_get_time();
    for (;;) {
        if (atomic_load_explicit(&sdr.cmd.done, memory_order_acquire) == n)
            return true;
        const int64_t t = esp_timer_get_time() - begin;
        if (t > CMD_TIMEOUT_US)
            return false;
        if (t > 200) /* most commands are taken at the next 64 us block */
            vTaskDelay(1);
        else
            esp_rom_delay_us(5);
    }
}

static rcp_err_t cmd(sdr_cmd_kind_t kind, uint64_t arg)
{
    uint32_t n = atomic_load_explicit(&sdr.cmd.posted, memory_order_relaxed);
    if (cmd_wait(n)) { /* one that timed out earlier may still be there */
        sdr.cmd.kind = kind;
        sdr.cmd.arg = arg;
        atomic_store_explicit(&sdr.cmd.posted, ++n, memory_order_release);
        xTaskNotifyGive(sdr.radio_task);
        if (cmd_wait(n))
            return sdr.cmd.result;
    }
    sdr.diag.cmd_timeouts++;
    ESP_LOGE(TAG, "core 1 did not answer command %d", (int)kind);
    return RCP_ERR_TIMEOUT;
}

/* ---- ops ---------------------------------------------------------------------------------------- */

static uint64_t factory_eui64(void)
{
    uint8_t m[6];
    if (esp_efuse_mac_get_default(m) != ESP_OK)
        return 0x024553503353494Du;
    /* EUI-64 from the 48-bit base MAC with FF:FE in the middle. */
    return (uint64_t)m[0] << 56 | (uint64_t)m[1] << 48 | (uint64_t)m[2] << 40 | 0xFFFEull << 24 |
           (uint64_t)m[3] << 16 | (uint64_t)m[4] << 8 | m[5];
}

static int8_t power_max(void) { return (int8_t)sdr_tx_step_dbm(CONFIG_SDR_RADIO_TX_STEP_MAX); }

static void op_attach(void *p, const rcp_radio_callbacks_t *cb, void *ctx)
{
    (void)p;
    callbacks = cb;
    callbacks_ctx = ctx;
}

static rcp_err_t op_reset(void *p)
{
    (void)p;
    enabled = false;
    rcp_err_t r = cmd(SDR_CMD_RESET, 0);
    if (r == RCP_OK)
        r = cmd(SDR_CMD_EXT, factory_eui64());
    uint32_t i;
    while (zb_spsc_can_pop(&sdr.result_ring, &i))
        zb_spsc_pop(&sdr.result_ring);
    while (zb_spsc_can_pop(&sdr.rx_ring, &i))
        zb_spsc_pop(&sdr.rx_ring);
    atomic_fetch_add_explicit(&sdr.epoch, 1u, memory_order_release);
    atomic_store_explicit(&sdr.tx_dbm, power_max(), memory_order_relaxed);
    sdr.tx.cca_threshold_dbm = CCA_DEFAULT_DBM;
    zb_srcmatch_clear(&sdr.match);
    return r;
}

static void op_get_info(void *p, rcp_radio_info_t *out)
{
    (void)p;
    *out = (rcp_radio_info_t){.hwaddr = factory_eui64(), .rx_sensitivity_dbm = SENSITIVITY_DBM,
                              .tx_power_min_dbm = (int8_t)sdr_tx_step_dbm(0),
                              .tx_power_max_dbm = power_max(), .tx_power_default_dbm = power_max(),
                              .cca_threshold_default_dbm = CCA_DEFAULT_DBM};
}

static void op_get_stats(void *p, rcp_radio_stats_t *out)
{
    (void)p;
    *out = sdr.stats; /* each word is consistent in itself */
}

static rcp_err_t op_set_enabled(void *p, bool on)
{
    (void)p;
    if (!on)
        enabled = false;
    const rcp_err_t r = cmd(SDR_CMD_ENABLE, on);
    if (on && r == RCP_OK)
        enabled = true;
    return r;
}

static rcp_err_t op_set_channel(void *p, uint8_t channel)
{
    (void)p;
    if (channel < ZB_CHANNEL_MIN || channel > ZB_CHANNEL_MAX)
        return RCP_ERR_INVALID_ARG;
    const uint32_t s = atomic_load_explicit(&sdr.scan.state, memory_order_acquire);
    if (s == SDR_SCAN_WANTED || s == SDR_SCAN_RUNNING)
        return RCP_ERR_INVALID_STATE;
    atomic_fetch_add_explicit(&sdr.epoch, 1u, memory_order_release);
    return cmd(SDR_CMD_CHANNEL, channel);
}

static rcp_err_t op_set_rx_on(void *p, bool on) { (void)p; return cmd(SDR_CMD_RX_ON, on); }
static rcp_err_t op_set_pan_id(void *p, uint16_t v) { (void)p; return cmd(SDR_CMD_PAN, v); }
static rcp_err_t op_set_short(void *p, uint16_t v) { (void)p; return cmd(SDR_CMD_SHORT, v); }
static rcp_err_t op_set_ext(void *p, uint64_t v) { (void)p; return cmd(SDR_CMD_EXT, v); }
static rcp_err_t op_set_promisc(void *p, rcp_promisc_t m) { (void)p; return cmd(SDR_CMD_PROMISC, m); }

static rcp_err_t op_set_tx_power(void *p, int8_t dbm, int8_t *actual)
{
    (void)p;
    *actual = (int8_t)sdr_tx_step_dbm(sdr_tx_step(dbm));
    atomic_store_explicit(&sdr.tx_dbm, *actual, memory_order_relaxed);
    return RCP_OK;
}

static rcp_err_t op_set_cca(void *p, int8_t dbm)
{
    (void)p;
    sdr.tx.cca_threshold_dbm = dbm; /* one octet, documented as changeable at any time */
    return RCP_OK;
}

static rcp_err_t op_match_enable(void *p, bool on)
{
    (void)p;
    zb_srcmatch_enable(&sdr.match, on);
    return RCP_OK;
}

static rcp_err_t op_match_short(void *p, rcp_src_match_op_t op, const uint16_t *list, size_t n)
{
    (void)p;
    return zb_srcmatch_update_short(&sdr.match, op, list, n);
}

static rcp_err_t op_match_ext(void *p, rcp_src_match_op_t op, const uint64_t *list, size_t n)
{
    (void)p;
    return zb_srcmatch_update_ext(&sdr.match, op, list, n);
}

static rcp_err_t op_submit_tx(void *p, const rcp_tx_request_t *req)
{
    (void)p;
    if (!enabled)
        return RCP_ERR_INVALID_STATE;
    rcp_tx_request_t q = *req;
    q.channel_epoch = (uint8_t)atomic_load_explicit(&sdr.epoch, memory_order_relaxed);
    const rcp_err_t r = zb_txq_push(&sdr.txq, &q);
    if (r == RCP_OK)
        xTaskNotifyGive(sdr.radio_task); /* matters only while the receiver is off */
    return r;
}

static rcp_err_t op_energy_scan(void *p, uint8_t channel, uint16_t ms)
{
    (void)p;
    if (!enabled || atomic_load_explicit(&sdr.scan.state, memory_order_acquire) != SDR_SCAN_IDLE)
        return RCP_ERR_INVALID_STATE;
    if (channel < ZB_CHANNEL_MIN || channel > ZB_CHANNEL_MAX || ms == 0)
        return RCP_ERR_INVALID_ARG;
    sdr.scan.channel = channel;
    sdr.scan.ms = ms;
    atomic_store_explicit(&sdr.scan.state, SDR_SCAN_WANTED, memory_order_release);
    xTaskNotifyGive(sdr.radio_task);
    return RCP_OK;
}

static rcp_err_t op_get_rssi(void *p, int8_t *dbm)
{
    (void)p;
    *dbm = ZB_DBM_INVALID;
    for (int tries = 0; tries < 100; tries++) {
        if (!atomic_load_explicit(&sdr.rssi.valid, memory_order_acquire))
            return RCP_ERR_INVALID_STATE;
        const uint32_t q = atomic_load_explicit(&sdr.rssi.seq, memory_order_acquire);
        zb_energy_t a = sdr.rssi.e[0], b = sdr.rssi.e[1];
        atomic_thread_fence(memory_order_acquire);
        if (!(q & 1u) && atomic_load_explicit(&sdr.rssi.seq, memory_order_relaxed) == q) {
            zb_energy_merge(&a, &b);
            *dbm = zb_energy_dbm(&a, &sdr_cal);
            return *dbm == ZB_DBM_INVALID ? RCP_ERR_INVALID_STATE : RCP_OK;
        }
    }
    return RCP_ERR_BUSY;
}

static void op_process(void *p)
{
    (void)p;
    uint32_t i;
    for (unsigned k = 0; k < RCP_RX_QUEUE_LEN && zb_spsc_can_pop(&sdr.rx_ring, &i); k++) {
        const rcp_rx_frame_t f = sdr.rx_slot[i];
        zb_spsc_pop(&sdr.rx_ring);
        callbacks->rx_frame(callbacks_ctx, &f);
    }
    for (unsigned k = 0; k < RCP_TX_QUEUE_LEN && zb_spsc_can_pop(&sdr.result_ring, &i); k++) {
        const rcp_tx_result_t r = sdr.result_slot[i];
        zb_spsc_pop(&sdr.result_ring);
        callbacks->tx_done(callbacks_ctx, &r);
    }
    if (atomic_load_explicit(&sdr.scan.state, memory_order_acquire) == SDR_SCAN_READY) {
        const uint8_t channel = sdr.scan.channel;
        const int8_t dbm = sdr.scan.dbm;
        atomic_store_explicit(&sdr.scan.state, SDR_SCAN_IDLE, memory_order_release);
        callbacks->energy_scan_done(callbacks_ctx, channel, dbm);
    }
}

static void op_platform_reset(void *p)
{
    (void)p;
    if (on_platform_reset)
        on_platform_reset();
    (void)sdr_radio_pause(); /* let core 1 run its interrupts while the chip shuts down */
    esp_restart();
}

static const rcp_radio_ops_t ops = {
    .attach = op_attach,
    .reset = op_reset,
    .get_info = op_get_info,
    .get_stats = op_get_stats,
    .set_enabled = op_set_enabled,
    .set_rx_on = op_set_rx_on,
    .set_channel = op_set_channel,
    .set_pan_id = op_set_pan_id,
    .set_short_addr = op_set_short,
    .set_ext_addr = op_set_ext,
    .set_promiscuous = op_set_promisc,
    .set_tx_power = op_set_tx_power,
    .set_cca_threshold = op_set_cca,
    .src_match_enable = op_match_enable,
    .src_match_short = op_match_short,
    .src_match_ext = op_match_ext,
    .submit_tx = op_submit_tx,
    .energy_scan = op_energy_scan,
    .get_rssi = op_get_rssi,
    .process = op_process,
    .platform_reset = op_platform_reset,
};

/* ---- public ------------------------------------------------------------------------------------ */

bool sdr_radio_start(rcp_radio_t *out, TaskHandle_t host_task)
{
    sdr.host_task = host_task;
    sdr.stats.ack_slack_min_us = INT32_MAX;
    atomic_store(&sdr.tx_dbm, power_max());
    sdr.tx.cca_threshold_dbm = CCA_DEFAULT_DBM;
    zb_srcmatch_init(&sdr.match);
    zb_txq_init(&sdr.txq);
    zb_spsc_init(&sdr.rx_ring, RCP_RX_QUEUE_LEN);
    zb_spsc_init(&sdr.result_ring, SDR_RESULT_SLOTS);
    zb_spsc_init(&sdr.jobs, SDR_JOB_SLOTS);
    sdr_os_init();

    /* The renderer has a 100 us deadline: above everything but the IPC task (24). */
    if (xTaskCreatePinnedToCore(sdr_render_task, "render", 2560, NULL, configMAX_PRIORITIES - 2,
                                &sdr.render_task, 0) != pdPASS ||
        xTaskCreatePinnedToCore(sdr_radio_task, "radio", 6144, xTaskGetCurrentTaskHandle(),
                                configMAX_PRIORITIES - 2, &sdr.radio_task, 1) != pdPASS)
        return false;
    uint32_t result = 0;
    if (xTaskNotifyWait(0, UINT32_MAX, &result, pdMS_TO_TICKS(5000)) != pdTRUE || result != 1u) {
        ESP_LOGE(TAG, "radio driver did not start (%u)", (unsigned)result);
        return false;
    }
    *out = (rcp_radio_t){.ops = &ops, .ctx = NULL};
    return true;
}

bool sdr_radio_pause(void)
{
    return cmd(SDR_CMD_PAUSE, 0) == RCP_OK;
}

void sdr_radio_resume(void)
{
    atomic_store_explicit(&sdr.resume, atomic_load(&sdr.cmd.posted), memory_order_release);
    xTaskNotifyGive(sdr.radio_task);
}

uint32_t sdr_radio_heartbeat(void) { return atomic_load_explicit(&sdr.heartbeat, memory_order_relaxed); }

void sdr_radio_get_diag(sdr_radio_diag_t *out) { *out = sdr.diag; }

void sdr_radio_on_platform_reset(void (*fn)(void)) { on_platform_reset = fn; }
