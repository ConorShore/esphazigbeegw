/*
 * RCP firmware: Spinel over UART0 on core 0, the radio on core 1. See docs/RCP-FIRMWARE.md.
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_app_desc.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_rom_crc.h"
#include "esp_system.h"
#include "esp_timer.h"

#include "board.h"
#include "sdr_radio.h"
#include "sdkconfig.h"
#include "spinel_rcp.h"

static const char TAG[] = "rcp";
static spinel_rcp_t rcp;

/* ---- configuration that survives an unexpected reset --------------------------------------- */

#define SAVED_MAGIC 0x5A425251u
#define RESTORES_MAX 3u /* then start with defaults: the configuration itself may be what crashes us */
#define STABLE_US 60000000LL
typedef struct {
    uint32_t magic;
    uint32_t planned; /* rcp_reset_reason_t of a restart we asked for ourselves, else 0 */
    uint32_t restores; /* restarts with this configuration, none of which ran for STABLE_US */
    spinel_rcp_config_t cfg;
    uint32_t crc;
} saved_t;
/* Survives panic and watchdog resets (M4b). UNVERIFIED-HW: brownout. */
static RTC_NOINIT_ATTR saved_t saved;
static uint32_t restores;

static uint32_t saved_crc(void)
{
    return esp_rom_crc32_le(0, (const uint8_t *)&saved, offsetof(saved_t, crc));
}

static void save(uint32_t planned, const spinel_rcp_config_t *cfg)
{
    memset(&saved, 0, sizeof saved); /* padding too, it is under the checksum */
    saved.magic = SAVED_MAGIC;
    saved.planned = planned;
    saved.restores = restores;
    if (cfg)
        saved.cfg = *cfg;
    saved.crc = saved_crc();
}

/* RESET(PLATFORM): the host wants a fresh start and will configure us again. */
static void platform_reset(void)
{
    saved.magic = 0;
    board_uart_flush(50);
}

static bool same(const spinel_rcp_config_t *a, const spinel_rcp_config_t *b)
{
    return a->phy_enabled == b->phy_enabled && a->raw_stream == b->raw_stream &&
           a->rx_on_when_idle == b->rx_on_when_idle && a->promiscuous == b->promiscuous &&
           a->channel == b->channel && a->tx_power_dbm == b->tx_power_dbm &&
           a->cca_threshold_dbm == b->cca_threshold_dbm && a->pan_id == b->pan_id &&
           a->short_addr == b->short_addr && a->ext_addr == b->ext_addr;
}

/* Reset reason for the host, and whether the reset was unexpected. */
static rcp_reset_reason_t reason(bool *unexpected)
{
    *unexpected = true;
    switch (esp_reset_reason()) {
    case ESP_RST_PANIC: return RCP_RESET_CRASH;
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT: return RCP_RESET_WATCHDOG;
    case ESP_RST_BROWNOUT:
    case ESP_RST_PWR_GLITCH:
    case ESP_RST_CPU_LOCKUP: return RCP_RESET_FAULT;
    case ESP_RST_SW:
        if (saved.magic == SAVED_MAGIC && saved.crc == saved_crc() && saved.planned)
            return (rcp_reset_reason_t)saved.planned;
        *unexpected = false;
        return RCP_RESET_SOFTWARE;
    case ESP_RST_POWERON: *unexpected = false; return RCP_RESET_POWER_ON;
    case ESP_RST_EXT:
    case ESP_RST_USB:
    case ESP_RST_JTAG: *unexpected = false; return RCP_RESET_EXTERNAL;
    case ESP_RST_UNKNOWN:
    case ESP_RST_DEEPSLEEP:
    case ESP_RST_SDIO:
    case ESP_RST_EFUSE:
    default: *unexpected = false; return RCP_RESET_UNKNOWN;
    }
}

/* ---- diagnosis -------------------------------------------------------------------------------- */

static void diagnose(void)
{
    sdr_radio_diag_t d;
    board_uart_stats_t u;
    sdr_radio_get_diag(&d);
    board_uart_get_stats(&u);
    ESP_LOGI(TAG, "win %" PRIu32 " blk %" PRIu32 " late %" PRIu32 " lag %" PRIu32 " seam %" PRIu32
             " stall %" PRIu32 " gain %" PRIu32 " sfd %" PRIu32 " abort %" PRIu32 " tune %" PRIu32 "/%" PRIu32 " %" PRIu32 " us",
             d.windows, d.blocks, d.late_blocks, d.lag_max, d.seam_bad, d.capture_stalls, d.gain_lost,
             d.sfd, d.aborted, d.tune_errors, d.tune_slow, d.tune_us_max);
    char bins[SDR_SLACK_BINS * 11u + 1u];
    size_t n = 0;
    bins[0] = 0;
    for (unsigned k = 0; k < SDR_SLACK_BINS; k++)
        n += (size_t)snprintf(bins + n, sizeof bins - n, " %" PRIu32, d.ack_slack[k]);
    ESP_LOGI(TAG, "ack slack%s; unstaged %" PRIu32 " fault %" PRIu32 " jobs lost %" PRIu32, bins,
             d.ack_not_staged, d.ack_fault, d.job_overflow);
    ESP_LOGI(TAG, "tx fault %" PRIu32 " late %" PRIu32 " render %" PRIu32 " fe %" PRIu32 " back %" PRIu32 " cyc; res lost %"
             PRIu32 " cmd timeout %" PRIu32, d.tx_dac_fault, d.tx_render_late, d.tx_render_max,
             d.front_end_max, d.rx_back_max, d.result_overflow, d.cmd_timeouts);
    static sdr_radio_diag_t o; /* loads since the last report, not since boot */
    const uint32_t kb = (d.samples16 - o.samples16) / 64u, n_end = d.end_delay_n - o.end_delay_n;
    ESP_LOGI(TAG, "cyc/1024: all %" PRIu32 " demod %" PRIu32 "; end delay n %" PRIu32 " avg %" PRIu32 " max %"
             PRIu32 " us; heap %u/%u", kb ? (d.block_cycles16 - o.block_cycles16) / kb * 16u : 0u,
             kb ? (d.feed_cycles16 - o.feed_cycles16) / kb * 16u : 0u, d.end_delay_n,
             n_end ? (d.end_delay_sum - o.end_delay_sum) / n_end : 0u, d.end_delay_max,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    o = d;
    ESP_LOGI(TAG, "uart rx %" PRIu32 " tx %" PRIu32 " ringfull %" PRIu32 " ovf %" PRIu32 " line %" PRIu32
             " refused %" PRIu32 " log lost %" PRIu32, u.rx_bytes, u.tx_bytes, u.rx_ring_full,
             u.rx_fifo_ovf, u.rx_line_err, u.tx_refused, board_log_dropped());
}

/* ---- deliberate faults (RCP_TEST_FAULT), never in a product build ---------------------------- */

#if defined(CONFIG_RCP_TEST_FAULT_CRASH) || defined(CONFIG_RCP_TEST_FAULT_HANG)
/* volatile: the rest of the firmware must stay in the image, or the update tool refuses the file */
static volatile bool faulty = true;
#endif

#ifdef CONFIG_RCP_TEST_FAULT_RADIO
static rcp_err_t endless_scan(void *radio, uint8_t channel, uint16_t ms)
{
    (void)radio, (void)channel, (void)ms;
    return RCP_OK; /* and energy_scan_done never comes */
}
#endif

/* ---- main ---------------------------------------------------------------------------------------- */

void app_main(void); /* ESP-IDF declares it only where it calls it */

void app_main(void)
{
#ifdef CONFIG_RCP_TEST_FAULT_CRASH
    if (faulty) /* before anything that counts restarts, so it never stops */
        abort();
#endif
    board_log_start();
    bool unexpected;
    const rcp_reset_reason_t why = reason(&unexpected);
    const bool intact = unexpected && saved.magic == SAVED_MAGIC && saved.crc == saved_crc();
    const bool restore = intact && saved.restores < RESTORES_MAX;
    restores = restore ? saved.restores + 1u : 0u;
    const spinel_rcp_config_t old = saved.cfg;
    saved.magic = 0; /* a crash while restoring must not repeat for ever */

#ifdef CONFIG_RCP_TEST_FAULT_HANG
    while (faulty) /* the idle task runs on and feeds the watchdog */
        vTaskDelay(pdMS_TO_TICKS(1000));
#endif

    rcp_radio_t radio;
    if (!sdr_radio_start(&radio, xTaskGetCurrentTaskHandle())) {
        /* Without a radio there is nothing to offer. Try again, slowly. */
        vTaskDelay(pdMS_TO_TICKS(2000));
        esp_restart();
    }
    sdr_radio_on_platform_reset(platform_reset);
#ifdef CONFIG_RCP_TEST_FAULT_RADIO
    static rcp_radio_ops_t ops;
    ops = *radio.ops;
    ops.energy_scan = endless_scan;
    radio.ops = &ops;
#endif

    char version[SPINEL_VERSION_MAX];
    const esp_app_desc_t *app = esp_app_get_description();
    snprintf(version, sizeof version, "ESPHAZIGBEEGW/%.16s; ESP32S3; %.16s", app->version, app->date);
#ifdef CONFIG_RCP_TEST_FAULT_VERSION
    snprintf(version, sizeof version, "ESPHAZIGBEEGW/0.0.0-fault; ESP32S3; %.16s", app->date);
#endif
    spinel_rcp_init(&rcp, &radio, board_uart_write, NULL, version);
    if (!board_uart_start(xTaskGetCurrentTaskHandle()))
        esp_restart();
    if (restore && !spinel_rcp_restore(&rcp, &old))
        ESP_LOGE(TAG, "restoring the configuration failed");
    spinel_rcp_start(&rcp, why);
    ESP_LOGI(TAG, "%s, reset reason %d%s", version, (int)why, restore ? ", configuration restored" : intact ? ", NOT restored: repeated crashes" : "");

    spinel_rcp_config_t cfg, last;
    spinel_rcp_get_config(&rcp, &last);
    save(0, &last);
    uint32_t beat = sdr_radio_heartbeat();
    int64_t beat_at = esp_timer_get_time(), diag_at = beat_at;
    static uint8_t chunk[256];
    static char line[200];
#ifdef CONFIG_SDR_RADIO_LINK_EXP
    static char image[48]; /* one word that tells which image wrote a recording */
    snprintf(image, sizeof image, "%.31s/%.9s", app->version, esp_app_get_elf_sha256_str());
    sdr_exp_start(image);
#endif

    for (;;) {
        (void)ulTaskNotifyTake(pdTRUE, 1);
        size_t n;
        /* Radio events between chunks: a long burst from the host must not hold up received frames. */
        while ((n = board_uart_read(chunk, sizeof chunk)) != 0) {
            spinel_rcp_rx(&rcp, chunk, n);
            spinel_rcp_poll(&rcp);
        }
        spinel_rcp_poll(&rcp);

        spinel_rcp_get_config(&rcp, &cfg);
        if (!same(&cfg, &last)) {
            save(0, &cfg);
            last = cfg;
        }
        if (board_log_line(line, sizeof line) && line[0])
            spinel_rcp_debug(&rcp, line);
#ifdef CONFIG_SDR_RADIO_LINK_EXP
        if (sdr_exp_line(line, sizeof line)) /* one per pass; not through the log, whose ring is small */
            spinel_rcp_debug(&rcp, line);
#endif

        const int64_t t = esp_timer_get_time();
        if (restores && t > STABLE_US) {
            restores = 0;
            save(0, &last);
        }
        const uint32_t b = sdr_radio_heartbeat();
        if (b != beat) {
            beat = b;
            beat_at = t;
        } else if (t - beat_at > 2000000) { /* no watchdog looks at core 1 */
            save(RCP_RESET_WATCHDOG, &last);
            board_uart_flush(50);
            esp_restart();
        }
        if (CONFIG_RCP_DIAG_PERIOD_S && t - diag_at > CONFIG_RCP_DIAG_PERIOD_S * 1000000LL) {
            diag_at = t;
            diagnose();
        }
    }
}
