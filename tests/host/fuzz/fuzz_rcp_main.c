// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * The program of the firmware, firmware/rcp/main/main.c, with board and spinel as they are and a radio that only
 * answers: octets of the host through the UART, resets of every kind at any moment, and the configuration in RTC
 * memory, which has to survive some of them and must not be believed when it is damaged.
 *
 * Input: operations, one for each pass of the main loop, see operation().
 *
 * Checks: the sanitizers; all octets that leave the pin after a start are two wake-up octets and then good frames,
 * the first of which gives the right reason for the reset; after an unexpected reset the configuration is the one
 * from before it, but not more than three times in a row, and after any other reset or with damaged memory it is
 * the default; a radio core that stands still leads to a restart. At the end the firmware must still tell its
 * version.
 */
#include <setjmp.h>

#include "../../../firmware/rcp/main/main.c"

#include "fuzz.h"
#include "fuzz_host.h"
#include "idf_sim.h"
#include "spinel_hdlc.h"

#define RESETS_MAX 12u
#define DRAIN 100u /* passes: longer than a full ring needs */

static jmp_buf leave; /* out of app_main(), which does not return */

/* One input, over all resets in it. */
static struct {
    fuzz_in_t *in;
    unsigned resets, after; /* passes since the end of the input */
    bool done;
    uint8_t radio_fails;    /* so many starts */
    esp_reset_reason_t why;
    uint8_t told;           /* the reason that the host has to hear */
    bool rtc_good, restored;
    unsigned restores;
    spinel_rcp_config_t before, usual;
    uint8_t again[FUZZ_COMMAND_MAX];
    size_t again_len;
} f;

/* From one start to the next. */
static struct {
    bool up;            /* the main loop has been reached */
    bool stuck, platform;
    int64_t stuck_at;
    uint32_t beats;
    unsigned sent;      /* octets out of the pin */
    unsigned frames;
    bool version;
    hdlc_decoder_t dec;
    uint8_t buf[SPINEL_TX_FRAME_MAX + 2];
    void (*on_platform_reset)(void);
    /* radio */
    const rcp_radio_callbacks_t *cb;
    void *cb_ctx;
    bool enabled, scanning, tx_done, rx, scan_done;
    uint8_t scan_channel, tid[RCP_TX_QUEUE_LEN];
    unsigned under_way;
} c;

/* ---- radio ------------------------------------------------------------------------------------------ */

static void op_attach(void *p, const rcp_radio_callbacks_t *cb, void *ctx) { (void)p; c.cb = cb; c.cb_ctx = ctx; }
static rcp_err_t op_reset(void *p)
{
    (void)p;
    c.enabled = c.scanning = false;
    c.under_way = 0;
    return RCP_OK;
}
static void op_get_info(void *p, rcp_radio_info_t *info)
{
    (void)p;
    *info = (rcp_radio_info_t){.hwaddr = 0x0102030405060708u, .rx_sensitivity_dbm = -92, .tx_power_min_dbm = -37,
                               .tx_power_max_dbm = 5, .tx_power_default_dbm = 5, .cca_threshold_default_dbm = -75};
}
static void op_get_stats(void *p, rcp_radio_stats_t *stats) { (void)p; memset(stats, 0x7E, sizeof *stats); }
static rcp_err_t op_set_enabled(void *p, bool on)
{
    (void)p;
    c.enabled = on;
    c.scanning = c.scanning && on;
    return RCP_OK;
}
static rcp_err_t op_bool(void *p, bool on) { (void)p, (void)on; return RCP_OK; }
static rcp_err_t op_channel(void *p, uint8_t v) { (void)p, (void)v; return c.scanning ? RCP_ERR_INVALID_STATE : RCP_OK; }
static rcp_err_t op_16(void *p, uint16_t v) { (void)p, (void)v; return RCP_OK; }
static rcp_err_t op_64(void *p, uint64_t v) { (void)p, (void)v; return RCP_OK; }
static rcp_err_t op_promisc(void *p, rcp_promisc_t v) { (void)p, (void)v; return RCP_OK; }
static rcp_err_t op_cca(void *p, int8_t v) { (void)p, (void)v; return RCP_OK; }
static rcp_err_t op_power(void *p, int8_t dbm, int8_t *actual)
{
    (void)p;
    *actual = (int8_t)(dbm > 5 ? 5 : dbm < -37 ? -37 : dbm);
    return RCP_OK;
}
static rcp_err_t op_match_short(void *p, rcp_src_match_op_t op, const uint16_t *list, size_t n)
{
    (void)p, (void)op, (void)list;
    return n > RCP_SRC_MATCH_MAX ? RCP_ERR_NO_MEM : RCP_OK;
}
static rcp_err_t op_match_ext(void *p, rcp_src_match_op_t op, const uint64_t *list, size_t n)
{
    (void)p, (void)op, (void)list;
    return n > RCP_SRC_MATCH_MAX ? RCP_ERR_NO_MEM : RCP_OK;
}
static rcp_err_t op_submit_tx(void *p, const rcp_tx_request_t *q)
{
    (void)p;
    if (!c.enabled)
        return RCP_ERR_INVALID_STATE;
    FUZZ_CHECK(c.under_way < RCP_TX_QUEUE_LEN);
    c.tid[c.under_way++] = q->tid;
    return RCP_OK;
}
static rcp_err_t op_scan(void *p, uint8_t channel, uint16_t ms)
{
    (void)p, (void)ms;
    if (!c.enabled || c.scanning)
        return RCP_ERR_INVALID_STATE;
    c.scanning = true;
    c.scan_channel = channel;
    return RCP_OK;
}
static rcp_err_t op_rssi(void *p, int8_t *dbm) { (void)p; *dbm = -91; return RCP_OK; }
static void op_process(void *p)
{
    (void)p;
    while (c.under_way && (c.tx_done || !c.enabled)) {
        const rcp_tx_result_t r = {.tid = c.tid[0], .status = c.enabled ? RCP_TX_OK : RCP_TX_ABORTED, .channel = 11};
        memmove(c.tid, c.tid + 1, --c.under_way);
        c.cb->tx_done(c.cb_ctx, &r);
    }
    c.tx_done = false;
    if (c.rx) {
        rcp_rx_frame_t r = {.channel = 15, .rssi_dbm = -60, .lqi = 255};
        c.rx = false;
        r.len = (uint8_t)(ZB_PSDU_MIN + fuzz_u8(f.in) % (ZB_PSDU_MAX - ZB_PSDU_MIN + 1u));
        memset(r.psdu, fuzz_u8(f.in), sizeof r.psdu);
        c.cb->rx_frame(c.cb_ctx, &r);
    }
    if (c.scan_done && c.scanning) {
        c.scanning = false;
        c.cb->energy_scan_done(c.cb_ctx, c.scan_channel, -80);
    }
    c.scan_done = false;
}
static void op_platform_reset(void *p)
{
    (void)p;
    c.platform = true;
    FUZZ_CHECK(c.on_platform_reset);
    c.on_platform_reset();
    esp_restart();
}
static const rcp_radio_ops_t radio_ops = {
    .attach = op_attach,
    .reset = op_reset,
    .get_info = op_get_info,
    .get_stats = op_get_stats,
    .set_enabled = op_set_enabled,
    .set_rx_on = op_bool,
    .set_channel = op_channel,
    .set_pan_id = op_16,
    .set_short_addr = op_16,
    .set_ext_addr = op_64,
    .set_promiscuous = op_promisc,
    .set_tx_power = op_power,
    .set_cca_threshold = op_cca,
    .src_match_enable = op_bool,
    .src_match_short = op_match_short,
    .src_match_ext = op_match_ext,
    .submit_tx = op_submit_tx,
    .energy_scan = op_scan,
    .get_rssi = op_rssi,
    .process = op_process,
    .platform_reset = op_platform_reset,
};

bool sdr_radio_start(rcp_radio_t *radio, TaskHandle_t host_task)
{
    FUZZ_CHECK(host_task == xTaskGetCurrentTaskHandle());
    *radio = (rcp_radio_t){.ops = &radio_ops};
    if (!f.radio_fails)
        return true;
    f.radio_fails--;
    return false;
}
uint32_t sdr_radio_heartbeat(void) { return c.stuck ? c.beats : ++c.beats; }
void sdr_radio_get_diag(sdr_radio_diag_t *diag) { memset(diag, 0, sizeof *diag); }
void sdr_radio_on_platform_reset(void (*fn)(void)) { c.on_platform_reset = fn; }

/* ---- resets ------------------------------------------------------------------------------------------- */

esp_reset_reason_t esp_reset_reason(void) { return f.why; }

/* Then the restarts before do not count any more. */
static bool ran_long_enough(void) { return c.up && sim_time_us > 60000000; }

/* The chip starts again. told: what the host has to hear then; unexpected: the configuration is to be restored. */
__attribute__((noreturn)) static void start_again(esp_reset_reason_t why, rcp_reset_reason_t told, bool unexpected)
{
    f.why = why;
    f.told = (uint8_t)told;
    if (ran_long_enough())
        f.restores = 0;
    f.restored = unexpected && f.rtc_good && f.restores < 3u;
    f.restores = f.restored ? f.restores + 1u : 0u;
    f.done = f.done || ++f.resets > RESETS_MAX;
    longjmp(leave, 1);
}
void esp_restart(void)
{
    if (c.up && !c.platform) { /* only the watch over core 1 does that */
        FUZZ_CHECK(c.stuck);
        spinel_rcp_get_config(&rcp, &f.before); /* a command in this very pass counts */
        start_again(ESP_RST_SW, RCP_RESET_WATCHDOG, true);
    }
    f.rtc_good = false;
    start_again(ESP_RST_SW, RCP_RESET_SOFTWARE, false);
}

static void chip_reset(uint8_t kind, bool damage)
{
    static const struct {
        esp_reset_reason_t why;
        rcp_reset_reason_t told;
        bool unexpected;
    } kinds[] = {
        {ESP_RST_PANIC, RCP_RESET_CRASH, true},          {ESP_RST_INT_WDT, RCP_RESET_WATCHDOG, true},
        {ESP_RST_TASK_WDT, RCP_RESET_WATCHDOG, true},    {ESP_RST_WDT, RCP_RESET_WATCHDOG, true},
        {ESP_RST_BROWNOUT, RCP_RESET_FAULT, true},       {ESP_RST_PWR_GLITCH, RCP_RESET_FAULT, true},
        {ESP_RST_CPU_LOCKUP, RCP_RESET_FAULT, true},     {ESP_RST_EXT, RCP_RESET_EXTERNAL, false},
        {ESP_RST_USB, RCP_RESET_EXTERNAL, false},        {ESP_RST_JTAG, RCP_RESET_EXTERNAL, false},
        {ESP_RST_DEEPSLEEP, RCP_RESET_UNKNOWN, false},   {ESP_RST_UNKNOWN, RCP_RESET_UNKNOWN, false},
        {ESP_RST_POWERON, RCP_RESET_POWER_ON, false},
    };
    const unsigned k = kind % (sizeof kinds / sizeof kinds[0]);
    if (damage) { /* one bit, which the checksum has to notice */
        const size_t bit = fuzz_u16(f.in) % ((offsetof(saved_t, crc) + sizeof saved.crc) * 8u);
        ((uint8_t *)&saved)[bit / 8u] ^= (uint8_t)(1u << bit % 8u);
        f.rtc_good = false;
    }
    if (kinds[k].why == ESP_RST_POWERON) {
        memset(&saved, fuzz_u8(f.in), sizeof saved);
        f.rtc_good = false;
    }
    start_again(kinds[k].why, kinds[k].told, kinds[k].unexpected);
}

/* ---- the host ------------------------------------------------------------------------------------------- */

void sim_on_taken(const uint8_t *d, uint32_t n) { (void)d, (void)n; }

void sim_on_sent(uint8_t octet)
{
    if (c.sent < 2) { /* spinel_rcp_start() */
        FUZZ_CHECK(octet == (c.sent == 0 ? 0x11 : 0x7E));
        c.sent++;
        return;
    }
    const hdlc_result_t r = hdlc_decoder_push(&c.dec, octet);
    FUZZ_CHECK(r == HDLC_NONE || r == HDLC_FRAME);
    if (r != HDLC_FRAME)
        return;
    const uint8_t start[4] = {0x80, SPINEL_CMD_PROP_VALUE_IS, SPINEL_PROP_LAST_STATUS, f.told};
    if (c.frames++ == 0)
        FUZZ_CHECK(c.dec.frame_len == sizeof start && memcmp(c.buf, start, sizeof start) == 0);
    static const char version[] = "\x8F\x06\x02" "ESPHAZIGBEEGW/9.8.7; ESP32S3; Jan  1 2026";
    c.version = c.version || (c.dec.frame_len == sizeof version && memcmp(c.buf, version, sizeof version) == 0);
}

static void to_board(const uint8_t *d, size_t n)
{
    for (size_t at = 0; at < n; at += 48u) {
        sim_uart_arrive(d + at, (uint32_t)(n - at < 48u ? n - at : 48u));
        sim_uart_interrupts();
    }
}
static void command(const uint8_t *payload, size_t n)
{
    static uint8_t wire[HDLC_ENCODED_MAX(FUZZ_COMMAND_MAX)];
    const size_t len = hdlc_encode(wire, sizeof wire, payload, n);
    FUZZ_CHECK(len);
    to_board(wire, len);
}

static void operation(fuzz_in_t *in)
{
    const uint8_t op = fuzz_u8(in);
    if (!(op & 0x80u)) { /* a command of that many octets, framing and FCS added */
        f.again_len = op;
        fuzz_bytes(in, f.again, op);
        command(f.again, f.again_len);
        return;
    }
    switch (op & 15u) {
    case 0: { /* octets as they are */
        uint8_t raw[255];
        size_t n = fuzz_u8(in);
        n = n < in->left ? n : in->left;
        fuzz_bytes(in, raw, n);
        to_board(raw, n);
        break;
    }
    case 1: sim_time_us += fuzz_u8(in) * INT64_C(250000); break; /* up to 64 s */
    case 2: chip_reset(fuzz_u8(in), false); break;
    case 3: chip_reset(fuzz_u8(in), true); break;
    case 4:
        if (!c.stuck)
            c.stuck_at = sim_time_us;
        c.stuck = true;
        break;
    case 5: sim_tx_blocked = op & 16u; break; /* the host's adapter takes nothing */
    case 6: c.rx = true; break;
    case 7: c.tx_done = true; break;
    case 8: c.scan_done = true; break;
    case 9: {
        char text[256];
        const size_t n = fuzz_u8(in);
        fuzz_bytes(in, (uint8_t *)text, n);
        text[n] = 0;
        sim_log(text, op & 16u);
        break;
    }
    case 10:
        f.again_len = fuzz_transmit(in, f.again);
        command(f.again, f.again_len);
        break;
    case 11:
        f.again_len = fuzz_match_command(in, f.again);
        command(f.again, f.again_len);
        break;
    case 12:
        for (unsigned k = 0, n = 1u + fuzz_u8(in) % 20u; k < n; k++)
            command(f.again, f.again_len);
        break;
    case 13: f.radio_fails = op >> 4 & 3u; break;
    case 14: sim_uart_error(UART_INTR_FRAM_ERR); break;
    default: break;
    }
}

/* Once the input is used up. */
static void still_works(void)
{
    static const uint8_t flag = 0x7E, get_version[] = {0x8F, SPINEL_CMD_PROP_VALUE_GET, SPINEL_PROP_NCP_VERSION};
    f.radio_fails = 0;
    c.stuck = false;
    sim_tx_blocked = false;
    f.after++;
    if (f.after == DRAIN) {
        to_board(&flag, 1);
        c.version = false;
        command(get_version, sizeof get_version);
    } else if (f.after == 2u * DRAIN) {
        FUZZ_CHECK(c.version && c.frames);
        f.done = true;
        longjmp(leave, 1);
    }
}

/* Not with same() of main.c, which decides what is saved: a field that it forgets would not be missed here either. */
static void check_equal(const spinel_rcp_config_t *a, const spinel_rcp_config_t *b)
{
    FUZZ_CHECK(a->phy_enabled == b->phy_enabled && a->raw_stream == b->raw_stream);
    FUZZ_CHECK(a->rx_on_when_idle == b->rx_on_when_idle && a->promiscuous == b->promiscuous);
    FUZZ_CHECK(a->channel == b->channel && a->tx_power_dbm == b->tx_power_dbm);
    FUZZ_CHECK(a->cca_threshold_dbm == b->cca_threshold_dbm && a->pan_id == b->pan_id);
    FUZZ_CHECK(a->short_addr == b->short_addr && a->ext_addr == b->ext_addr);
}

/* The main loop comes by here once in every pass. */
uint32_t ulTaskNotifyTake(int clear, TickType_t ticks)
{
    (void)clear;
    spinel_rcp_config_t now;
    spinel_rcp_get_config(&rcp, &now);
    if (!c.up) {
        c.up = true;
        if (f.resets == 0)
            f.usual = now;
        check_equal(&now, f.restored ? &f.before : &f.usual);
    }
    FUZZ_CHECK(!c.stuck || sim_time_us - c.stuck_at <= 2000000);
    f.before = now; /* saved by now */
    f.rtc_good = true;
    vTaskDelay(ticks);
    if (f.in->left)
        operation(f.in);
    else
        still_works();
    return 1;
}

static void one_life(void)
{
    sim_idf_reset();
    board_parts_forget();
    memset(&rcp, 0, sizeof rcp);
    memset(&c, 0, sizeof c);
    restores = 0;
    hdlc_decoder_init(&c.dec, c.buf, sizeof c.buf);
    if (setjmp(leave) == 0)
        app_main();
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    fuzz_in_t in = {data, size};
    memset(&f, 0, sizeof f);
    memset(&saved, 0xA5, sizeof saved);
    f.in = &in;
    f.why = ESP_RST_POWERON;
    f.told = RCP_RESET_POWER_ON;
    while (!f.done)
        one_life();
    return 0;
}
