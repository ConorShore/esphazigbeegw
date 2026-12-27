// SPDX-License-Identifier: AGPL-3.0-or-later
/* The RCP personality. Contract: spinel_rcp.h, property table: docs/INTERFACES.md section 5. */
#include "spinel_rcp.h"

#include <string.h>

#include "spinel_codec.h"

/* PROP_VENDOR_STATS sends both structs as arrays of u32. */
_Static_assert(sizeof(rcp_radio_stats_t) == 15u * 4u, "rcp_radio_stats_t must be all 32-bit");
_Static_assert(sizeof(spinel_rcp_stats_t) == 8u * 4u, "spinel_rcp_stats_t must be all 32-bit");

#define TX_FLAGS 16u /* slots of tx_header_updated, a power of two above RCP_TX_QUEUE_LEN */
_Static_assert(sizeof((spinel_rcp_t *)0)->tx_header_updated / sizeof(bool) == TX_FLAGS, "ring");
_Static_assert(RCP_TX_QUEUE_LEN <= TX_FLAGS, "ring too small");

#define UNSOLICITED SPINEL_HEADER_FLAG /* IID 0, TID 0 */
#define NOISE_FLOOR_UNKNOWN (-128)
#define DEFAULT_CHANNEL ZB_CHANNEL_MIN
#define DEFAULT_SCAN_PERIOD_MS 100u
#define DEFAULT_BACKOFFS 4u
#define DEFAULT_RETRIES 3u

static const uint32_t caps[] = {
    SPINEL_CAP_802_15_4_2450MHZ_OQPSK, SPINEL_CAP_CONFIG_RADIO, SPINEL_CAP_RCP_API_VERSION,
    SPINEL_CAP_RCP_MIN_HOST_API_VERSION, SPINEL_CAP_MAC_RAW,
};

/* ---- output ----------------------------------------------------------------------------- */

/* Start an IS(prop, ...) frame in tx_frame. Only one frame is under construction at a time. */
static spinel_writer_t frame_begin(spinel_rcp_t *rcp, uint8_t header, uint32_t prop)
{
    spinel_writer_t w;
    spinel_writer_init(&w, rcp->tx_frame, sizeof rcp->tx_frame);
    spinel_put_u8(&w, header);
    spinel_put_uint(&w, SPINEL_CMD_PROP_VALUE_IS);
    spinel_put_uint(&w, prop);
    return w;
}

static bool frame_send(spinel_rcp_t *rcp, const spinel_writer_t *w, bool solicited)
{
    size_t n = 0;
    if (w->ok)
        n = hdlc_encode(rcp->tx_wire, sizeof rcp->tx_wire, w->buf, w->len);
    const bool sent = n != 0 && rcp->write(rcp->write_ctx, rcp->tx_wire, n, solicited);
    if (!sent && solicited)
        rcp->stats.replies_lost++;
    return sent;
}

/* header is that of the command; a command with TID 0 gets no reply. */
static bool wants_reply(uint8_t header) { return SPINEL_HEADER_TID(header) != 0; }

static void send_status(spinel_rcp_t *rcp, uint8_t header, uint32_t status)
{
    rcp->last_status = status;
    spinel_writer_t w = frame_begin(rcp, header, SPINEL_PROP_LAST_STATUS);
    spinel_put_uint(&w, status);
    (void)frame_send(rcp, &w, true);
}

static void reply_status(spinel_rcp_t *rcp, uint8_t header, uint32_t status)
{
    if (wants_reply(header))
        send_status(rcp, header, status);
}

static uint32_t status_of(rcp_err_t err)
{
    switch (err) {
    case RCP_OK: return SPINEL_STATUS_OK;
    case RCP_ERR_INVALID_ARG: return SPINEL_STATUS_INVALID_ARGUMENT;
    case RCP_ERR_INVALID_STATE: return SPINEL_STATUS_INVALID_STATE;
    case RCP_ERR_NO_MEM: return SPINEL_STATUS_NOMEM;
    case RCP_ERR_BUSY: return SPINEL_STATUS_BUSY;
    case RCP_ERR_NOT_FOUND: return SPINEL_STATUS_ITEM_NOT_FOUND;
    case RCP_ERR_UNSUPPORTED: return SPINEL_STATUS_UNIMPLEMENTED;
    case RCP_ERR_TIMEOUT:
    case RCP_ERR_FAILED:
    default: break;
    }
    return SPINEL_STATUS_FAILURE;
}

static uint32_t status_of_tx(rcp_tx_status_t s)
{
    switch (s) {
    case RCP_TX_OK: return SPINEL_STATUS_OK;
    case RCP_TX_NO_ACK: return SPINEL_STATUS_NO_ACK;
    case RCP_TX_CCA_FAILURE: return SPINEL_STATUS_CCA_FAILURE;
    case RCP_TX_ABORTED: return SPINEL_STATUS_DROPPED;
    case RCP_TX_FAILED:
    default: break;
    }
    return SPINEL_STATUS_FAILURE;
}

/* The record OpenThread's NcpBase::PackRadioFrame writes, for received frames and for ACKs. */
static void put_radio_frame(spinel_writer_t *w, const uint8_t *psdu, size_t len, int8_t rssi,
                            uint16_t flags, uint8_t channel, uint8_t lqi, uint64_t timestamp_us)
{
    spinel_put_data_len(w, psdu, len);
    spinel_put_i8(w, rssi);
    spinel_put_i8(w, NOISE_FLOOR_UNKNOWN);
    spinel_put_u16(w, flags);
    size_t mark = spinel_struct_open(w); /* PHY data */
    spinel_put_u8(w, channel);
    spinel_put_u8(w, lqi);
    spinel_put_u64(w, timestamp_us);
    spinel_struct_close(w, mark);
    mark = spinel_struct_open(w); /* vendor data: receive error */
    spinel_put_uint(w, 0);
    spinel_struct_close(w, mark);
    mark = spinel_struct_open(w); /* MAC data: ACK key id and frame counter */
    spinel_put_u8(w, 0);
    spinel_put_u32(w, 0);
    spinel_struct_close(w, mark);
}

/* ---- configuration ---------------------------------------------------------------------- */

static bool rx_wanted(const spinel_rcp_config_t *c)
{
    return c->phy_enabled && c->raw_stream && c->rx_on_when_idle;
}

/* Everything the host can see goes back to its default. The radio side is ops->reset(). */
static void set_defaults(spinel_rcp_t *rcp)
{
    rcp->cfg = (spinel_rcp_config_t){
        .rx_on_when_idle = true,
        .promiscuous = RCP_PROMISC_OFF,
        .channel = DEFAULT_CHANNEL,
        .tx_power_dbm = rcp->info.tx_power_default_dbm,
        .cca_threshold_dbm = rcp->info.cca_threshold_default_dbm,
        .pan_id = 0xFFFFu,
        .short_addr = 0xFFFEu,
        .ext_addr = rcp->info.hwaddr,
    };
    rcp->src_match_enabled = false;
    rcp->scan_mask = 0;
    rcp->scan_todo = 0;
    rcp->scan_channel = 0;
    rcp->scan_period_ms = DEFAULT_SCAN_PERIOD_MS;
    rcp->tx_head = 0;
    rcp->tx_count = 0;
}

/* Bring a radio that is at its defaults to rcp->cfg. Reception is switched on last, so that no
 * frame is judged by a half-written filter. */
static rcp_err_t apply_config(spinel_rcp_t *rcp)
{
    const rcp_radio_ops_t *ops = rcp->radio.ops;
    void *ctx = rcp->radio.ctx;
    spinel_rcp_config_t *c = &rcp->cfg;
    rcp_err_t e = ops->set_channel(ctx, c->channel);
    if (e == RCP_OK)
        e = ops->set_pan_id(ctx, c->pan_id);
    if (e == RCP_OK)
        e = ops->set_short_addr(ctx, c->short_addr);
    if (e == RCP_OK)
        e = ops->set_ext_addr(ctx, c->ext_addr);
    if (e == RCP_OK)
        e = ops->set_promiscuous(ctx, (rcp_promisc_t)c->promiscuous);
    if (e == RCP_OK)
        e = ops->set_tx_power(ctx, c->tx_power_dbm, &c->tx_power_dbm);
    if (e == RCP_OK)
        e = ops->set_cca_threshold(ctx, c->cca_threshold_dbm);
    if (e == RCP_OK)
        e = ops->set_enabled(ctx, c->phy_enabled);
    if (e == RCP_OK)
        e = ops->set_rx_on(ctx, rx_wanted(c));
    return e;
}

/* ---- radio callbacks (inside ops->process) ----------------------------------------------- */

static void on_rx_frame(void *ctx, const rcp_rx_frame_t *f)
{
    spinel_rcp_t *rcp = ctx;
    if (!rcp->cfg.phy_enabled || !rcp->cfg.raw_stream)
        return;
    spinel_writer_t w = frame_begin(rcp, UNSOLICITED, SPINEL_PROP_STREAM_RAW);
    put_radio_frame(&w, f->psdu, f->len, f->rssi_dbm, f->flags, f->channel, f->lqi,
                    f->timestamp_us);
    if (frame_send(rcp, &w, false))
        rcp->stats.rx_sent++;
    else
        rcp->stats.rx_dropped++;
}

static void on_tx_done(void *ctx, const rcp_tx_result_t *r)
{
    spinel_rcp_t *rcp = ctx;
    if (rcp->tx_count == 0)
        return; /* belongs to something a reset has discarded */
    const bool header_updated = rcp->tx_header_updated[rcp->tx_head];
    rcp->tx_head = (uint8_t)((rcp->tx_head + 1u) % TX_FLAGS);
    rcp->tx_count--;
    if (r->tid == 0)
        return;

    rcp->last_status = status_of_tx(r->status);
    spinel_writer_t w = frame_begin(rcp, SPINEL_HEADER_FLAG | (r->tid & 0x0Fu),
                                    SPINEL_PROP_LAST_STATUS);
    spinel_put_uint(&w, rcp->last_status);
    spinel_put_bool(&w, r->acked && r->ack_fp);
    spinel_put_bool(&w, header_updated);
    if (r->status == RCP_TX_OK && r->acked) {
        uint8_t ack[5] = {(uint8_t)(0x02u | (r->ack_fp ? 0x10u : 0u)), 0x00, r->ack_seq};
        zb_psdu_set_fcs(ack, sizeof ack);
        put_radio_frame(&w, ack, sizeof ack, r->ack_rssi_dbm, 0, r->channel, r->ack_lqi,
                        r->timestamp_us);
    } else if (r->status == RCP_TX_OK) {
        put_radio_frame(&w, NULL, 0, 0, 0, 0, 0, 0);
    }
    (void)frame_send(rcp, &w, true);
}

/* Start the lowest channel of scan_todo. On failure the scan is over. */
static rcp_err_t scan_next(spinel_rcp_t *rcp)
{
    uint8_t ch = ZB_CHANNEL_MIN;
    while (!(rcp->scan_todo & (1u << ch)))
        ch++;
    rcp->scan_todo &= ~(1u << ch);
    rcp->scan_channel = ch;
    const rcp_err_t e = rcp->radio.ops->energy_scan(rcp->radio.ctx, ch, rcp->scan_period_ms);
    if (e != RCP_OK) {
        rcp->scan_channel = 0;
        rcp->scan_todo = 0;
    }
    return e;
}

static void on_energy_scan_done(void *ctx, uint8_t channel, int8_t max_rssi_dbm)
{
    spinel_rcp_t *rcp = ctx;
    if (rcp->scan_channel == 0)
        return;
    if (rcp->scan_todo == 0)
        rcp->scan_channel = 0; /* finished before the host can react to the result */

    spinel_writer_t w = frame_begin(rcp, UNSOLICITED, SPINEL_PROP_MAC_ENERGY_SCAN_RESULT);
    spinel_put_u8(&w, channel);
    spinel_put_i8(&w, max_rssi_dbm);
    (void)frame_send(rcp, &w, true);

    if (rcp->scan_channel != 0 && scan_next(rcp) == RCP_OK)
        return;
    w = frame_begin(rcp, UNSOLICITED, SPINEL_PROP_MAC_SCAN_STATE);
    spinel_put_u8(&w, SPINEL_SCAN_IDLE);
    (void)frame_send(rcp, &w, true);
}

static void on_radio_reset(void *ctx, rcp_reset_reason_t reason)
{
    spinel_rcp_t *rcp = ctx;
    rcp->scan_todo = 0;
    rcp->scan_channel = 0;
    rcp->tx_count = 0;
    rcp->src_match_enabled = false;
    /* If this fails there is nobody to tell but the host, and it learns of the reset anyway. */
    (void)apply_config(rcp);
    send_status(rcp, UNSOLICITED, reason);
}

static const rcp_radio_callbacks_t callbacks = {
    .rx_frame = on_rx_frame,
    .tx_done = on_tx_done,
    .energy_scan_done = on_energy_scan_done,
    .radio_reset = on_radio_reset,
};

/* ---- properties: get --------------------------------------------------------------------- */

static void put_vendor_stats(spinel_rcp_t *rcp, spinel_writer_t *w)
{
    union {
        rcp_radio_stats_t radio;
        uint32_t word[RCP_RADIO_STATS_WORDS];
    } r = {0};
    union {
        spinel_rcp_stats_t rcp;
        uint32_t word[SPINEL_RCP_STATS_WORDS];
    } s = {.rcp = rcp->stats};
    rcp->radio.ops->get_stats(rcp->radio.ctx, &r.radio);
    spinel_put_u8(w, RCP_RADIO_STATS_WORDS);
    spinel_put_u8(w, SPINEL_RCP_STATS_WORDS);
    for (size_t i = 0; i < RCP_RADIO_STATS_WORDS; i++)
        spinel_put_u32(w, r.word[i]);
    for (size_t i = 0; i < SPINEL_RCP_STATS_WORDS; i++)
        spinel_put_u32(w, s.word[i]);
}

/* Write the value of a readable property. Returns false if it has no GET. */
static bool put_value(spinel_rcp_t *rcp, spinel_writer_t *w, uint32_t prop)
{
    const spinel_rcp_config_t *c = &rcp->cfg;
    switch (prop) {
    case SPINEL_PROP_LAST_STATUS: spinel_put_uint(w, rcp->last_status); return true;
    case SPINEL_PROP_PROTOCOL_VERSION:
        spinel_put_uint(w, SPINEL_PROTOCOL_MAJOR);
        spinel_put_uint(w, SPINEL_PROTOCOL_MINOR);
        return true;
    case SPINEL_PROP_NCP_VERSION: spinel_put_utf8(w, rcp->version); return true;
    case SPINEL_PROP_INTERFACE_TYPE: spinel_put_uint(w, SPINEL_INTERFACE_TYPE); return true;
    case SPINEL_PROP_CAPS:
        for (size_t i = 0; i < sizeof caps / sizeof caps[0]; i++)
            spinel_put_uint(w, caps[i]);
        return true;
    case SPINEL_PROP_HWADDR: spinel_put_eui64(w, rcp->info.hwaddr); return true;
    case SPINEL_PROP_PHY_ENABLED: spinel_put_bool(w, c->phy_enabled); return true;
    case SPINEL_PROP_PHY_CHAN: spinel_put_u8(w, c->channel); return true;
    case SPINEL_PROP_PHY_CCA_THRESHOLD: spinel_put_i8(w, c->cca_threshold_dbm); return true;
    case SPINEL_PROP_PHY_TX_POWER: spinel_put_i8(w, c->tx_power_dbm); return true;
    case SPINEL_PROP_PHY_RSSI: {
        int8_t dbm = -128;
        if (rcp->radio.ops->get_rssi(rcp->radio.ctx, &dbm) != RCP_OK)
            dbm = -128;
        spinel_put_i8(w, dbm);
        return true;
    }
    case SPINEL_PROP_PHY_RX_SENSITIVITY: spinel_put_i8(w, rcp->info.rx_sensitivity_dbm); return true;
    case SPINEL_PROP_MAC_SCAN_STATE:
        spinel_put_u8(w, rcp->scan_channel ? SPINEL_SCAN_ENERGY : SPINEL_SCAN_IDLE);
        return true;
    case SPINEL_PROP_MAC_SCAN_MASK:
        for (uint8_t ch = ZB_CHANNEL_MIN; ch <= ZB_CHANNEL_MAX; ch++)
            if (rcp->scan_mask & (1u << ch))
                spinel_put_u8(w, ch);
        return true;
    case SPINEL_PROP_MAC_SCAN_PERIOD: spinel_put_u16(w, rcp->scan_period_ms); return true;
    case SPINEL_PROP_MAC_15_4_LADDR: spinel_put_eui64(w, c->ext_addr); return true;
    case SPINEL_PROP_MAC_15_4_SADDR: spinel_put_u16(w, c->short_addr); return true;
    case SPINEL_PROP_MAC_15_4_PANID: spinel_put_u16(w, c->pan_id); return true;
    case SPINEL_PROP_MAC_RAW_STREAM_ENABLED: spinel_put_bool(w, c->raw_stream); return true;
    case SPINEL_PROP_MAC_PROMISCUOUS_MODE: spinel_put_u8(w, c->promiscuous); return true;
    case SPINEL_PROP_MAC_RX_ON_WHEN_IDLE_MODE: spinel_put_bool(w, c->rx_on_when_idle); return true;
    case SPINEL_PROP_RCP_API_VERSION: spinel_put_uint(w, SPINEL_RCP_API); return true;
    case SPINEL_PROP_RCP_MIN_HOST_API_VERSION: spinel_put_uint(w, SPINEL_RCP_MIN_HOST_API); return true;
    case SPINEL_PROP_MAC_SRC_MATCH_ENABLED: spinel_put_bool(w, rcp->src_match_enabled); return true;
    case SPINEL_PROP_VENDOR_STATS: put_vendor_stats(rcp, w); return true;
    default: return false;
    }
}

static void reply_value(spinel_rcp_t *rcp, uint8_t header, uint32_t prop)
{
    spinel_writer_t w = frame_begin(rcp, header, prop);
    if (!put_value(rcp, &w, prop))
        reply_status(rcp, header, SPINEL_STATUS_PROP_NOT_FOUND);
    else if (wants_reply(header))
        (void)frame_send(rcp, &w, true);
}

/* ---- properties: set --------------------------------------------------------------------- */

static uint32_t set_enabled(spinel_rcp_t *rcp, bool on)
{
    const rcp_radio_ops_t *ops = rcp->radio.ops;
    const bool before = rcp->cfg.phy_enabled;
    rcp_err_t e = ops->set_enabled(rcp->radio.ctx, on);
    if (e != RCP_OK)
        return status_of(e);
    if (!on) {
        rcp->scan_channel = 0;
        rcp->scan_todo = 0;
    }
    rcp->cfg.phy_enabled = on;
    e = ops->set_rx_on(rcp->radio.ctx, rx_wanted(&rcp->cfg));
    if (e != RCP_OK) {
        rcp->cfg.phy_enabled = before;
        (void)ops->set_enabled(rcp->radio.ctx, before);
    }
    return status_of(e);
}

/* Change one of the two other inputs of the set_rx_on rule. */
static uint32_t set_rx_input(spinel_rcp_t *rcp, bool *input, bool on)
{
    const bool before = *input;
    *input = on;
    const rcp_err_t e = rcp->radio.ops->set_rx_on(rcp->radio.ctx, rx_wanted(&rcp->cfg));
    if (e != RCP_OK)
        *input = before;
    return status_of(e);
}

static uint32_t set_scan_mask(spinel_rcp_t *rcp, spinel_reader_t *r)
{
    uint32_t mask = 0;
    while (spinel_remaining(r)) {
        const uint8_t ch = spinel_get_u8(r);
        if (ch < ZB_CHANNEL_MIN || ch > ZB_CHANNEL_MAX)
            return SPINEL_STATUS_INVALID_ARGUMENT;
        mask |= 1u << ch;
    }
    rcp->scan_mask = mask;
    return SPINEL_STATUS_OK;
}

static uint32_t set_scan_state(spinel_rcp_t *rcp, uint8_t state)
{
    if (state == SPINEL_SCAN_IDLE) {
        rcp->scan_todo = 0; /* the channel in progress still reports */
        return SPINEL_STATUS_OK;
    }
    if (state != SPINEL_SCAN_ENERGY)
        return SPINEL_STATUS_INVALID_ARGUMENT;
    if (!rcp->cfg.phy_enabled || rcp->scan_channel != 0)
        return SPINEL_STATUS_INVALID_STATE;
    if (rcp->scan_mask == 0)
        return SPINEL_STATUS_INVALID_ARGUMENT;
    rcp->scan_todo = rcp->scan_mask;
    return status_of(scan_next(rcp));
}

/* SET of the simple properties. The value is parsed completely before anything changes. */
static uint32_t set_value(spinel_rcp_t *rcp, uint32_t prop, spinel_reader_t *r)
{
    const rcp_radio_ops_t *ops = rcp->radio.ops;
    void *ctx = rcp->radio.ctx;
    spinel_rcp_config_t *c = &rcp->cfg;
    uint8_t octet = 0;
    uint16_t half = 0;
    uint64_t eui64 = 0;

    switch (prop) {
    case SPINEL_PROP_PHY_ENABLED:
    case SPINEL_PROP_PHY_CHAN:
    case SPINEL_PROP_PHY_CCA_THRESHOLD:
    case SPINEL_PROP_PHY_TX_POWER:
    case SPINEL_PROP_MAC_SCAN_STATE:
    case SPINEL_PROP_MAC_RAW_STREAM_ENABLED:
    case SPINEL_PROP_MAC_PROMISCUOUS_MODE:
    case SPINEL_PROP_MAC_RX_ON_WHEN_IDLE_MODE:
    case SPINEL_PROP_MAC_SRC_MATCH_ENABLED: octet = spinel_get_u8(r); break;
    case SPINEL_PROP_MAC_SCAN_PERIOD:
    case SPINEL_PROP_MAC_15_4_SADDR:
    case SPINEL_PROP_MAC_15_4_PANID: half = spinel_get_u16(r); break;
    case SPINEL_PROP_MAC_15_4_LADDR: eui64 = spinel_get_eui64(r); break;
    case SPINEL_PROP_MAC_SCAN_MASK: return set_scan_mask(rcp, r);
    default: return SPINEL_STATUS_PROP_NOT_FOUND;
    }
    if (!r->ok)
        return SPINEL_STATUS_PARSE_ERROR;

    rcp_err_t e = RCP_OK;
    switch (prop) {
    case SPINEL_PROP_PHY_ENABLED: return set_enabled(rcp, octet != 0);
    case SPINEL_PROP_MAC_RAW_STREAM_ENABLED: return set_rx_input(rcp, &c->raw_stream, octet != 0);
    case SPINEL_PROP_MAC_RX_ON_WHEN_IDLE_MODE:
        return set_rx_input(rcp, &c->rx_on_when_idle, octet != 0);
    case SPINEL_PROP_MAC_SCAN_STATE: return set_scan_state(rcp, octet);
    case SPINEL_PROP_PHY_CHAN:
        if (octet < ZB_CHANNEL_MIN || octet > ZB_CHANNEL_MAX)
            return SPINEL_STATUS_INVALID_ARGUMENT;
        if (rcp->scan_channel != 0)
            return SPINEL_STATUS_INVALID_STATE;
        if ((e = ops->set_channel(ctx, octet)) == RCP_OK)
            c->channel = octet;
        break;
    case SPINEL_PROP_PHY_CCA_THRESHOLD:
        if ((e = ops->set_cca_threshold(ctx, (int8_t)octet)) == RCP_OK)
            c->cca_threshold_dbm = (int8_t)octet;
        break;
    case SPINEL_PROP_PHY_TX_POWER: {
        int8_t actual = (int8_t)octet;
        if ((e = ops->set_tx_power(ctx, (int8_t)octet, &actual)) == RCP_OK)
            c->tx_power_dbm = actual;
        break;
    }
    case SPINEL_PROP_MAC_SCAN_PERIOD:
        if (half == 0)
            return SPINEL_STATUS_INVALID_ARGUMENT;
        rcp->scan_period_ms = half;
        break;
    case SPINEL_PROP_MAC_15_4_LADDR:
        if ((e = ops->set_ext_addr(ctx, eui64)) == RCP_OK)
            c->ext_addr = eui64;
        break;
    case SPINEL_PROP_MAC_15_4_SADDR:
        if ((e = ops->set_short_addr(ctx, half)) == RCP_OK)
            c->short_addr = half;
        break;
    case SPINEL_PROP_MAC_15_4_PANID:
        if ((e = ops->set_pan_id(ctx, half)) == RCP_OK)
            c->pan_id = half;
        break;
    case SPINEL_PROP_MAC_PROMISCUOUS_MODE:
        if (octet > RCP_PROMISC_FULL)
            return SPINEL_STATUS_INVALID_ARGUMENT;
        if ((e = ops->set_promiscuous(ctx, (rcp_promisc_t)octet)) == RCP_OK)
            c->promiscuous = octet;
        break;
    case SPINEL_PROP_MAC_SRC_MATCH_ENABLED:
        if ((e = ops->src_match_enable(ctx, octet != 0)) == RCP_OK)
            rcp->src_match_enabled = octet != 0;
        break;
    default: break;
    }
    return status_of(e);
}

/* Address tables: one atomic op per command, so that no poll sees a half-written table. */
static uint32_t change_src_match(spinel_rcp_t *rcp, uint32_t prop, rcp_src_match_op_t op,
                                 spinel_reader_t *r)
{
    union {
        uint16_t shorts[512];
        uint64_t exts[128];
    } list;
    const bool ext = prop == SPINEL_PROP_MAC_SRC_MATCH_EXT;
    const size_t entry = ext ? 8u : 2u;
    const size_t max = ext ? 128u : 512u;
    const size_t bytes = spinel_remaining(r);
    const size_t n = bytes / entry;
    if (bytes % entry != 0 || (n == 0 && op != RCP_SRC_MATCH_REPLACE))
        return SPINEL_STATUS_PARSE_ERROR;
    if (n > max)
        return SPINEL_STATUS_NOMEM;
    for (size_t i = 0; i < n; i++) {
        if (ext)
            list.exts[i] = spinel_get_eui64(r);
        else
            list.shorts[i] = spinel_get_u16(r);
    }
    const rcp_radio_ops_t *ops = rcp->radio.ops;
    return status_of(ext ? ops->src_match_ext(rcp->radio.ctx, op, list.exts, n)
                         : ops->src_match_short(rcp->radio.ctx, op, list.shorts, n));
}

static bool is_src_match_table(uint32_t prop)
{
    return prop == SPINEL_PROP_MAC_SRC_MATCH_SHORT || prop == SPINEL_PROP_MAC_SRC_MATCH_EXT;
}

/* ---- STREAM_RAW set ---------------------------------------------------------------------- */

static uint8_t clamp(uint8_t v, uint8_t max) { return v < max ? v : max; }

/* The optional, positional part of the transmit metadata. A field that is not completely there
 * leaves its default, and the reader's sticky error makes all later ones missing too. */
static void read_tx_metadata(spinel_reader_t *r, rcp_tx_request_t *req, bool *header_updated)
{
    uint8_t v = spinel_get_u8(r);
    if (r->ok)
        req->max_backoffs = clamp(v, RCP_TX_MAX_BACKOFFS);
    v = spinel_get_u8(r);
    if (r->ok)
        req->max_retries = clamp(v, RCP_TX_MAX_RETRIES);
    bool b = spinel_get_bool(r);
    if (r->ok)
        req->csma = b;
    *header_updated = spinel_get_bool(r); /* false if missing */
    (void)spinel_get_bool(r);             /* is a retransmission */
    (void)spinel_get_bool(r);             /* security processed */
    const uint32_t delay = spinel_get_u32(r);
    const uint32_t base = spinel_get_u32(r);
    if (delay != 0) {
        req->timed = true;
        req->sfd_at_us = base + delay;
    }
    v = spinel_get_u8(r);
    if (r->ok)
        req->rx_channel_after = v;
    const int8_t power = spinel_get_i8(r);
    if (r->ok)
        req->tx_power_dbm = power;
}

static bool valid_channel(uint8_t ch) { return ch >= ZB_CHANNEL_MIN && ch <= ZB_CHANNEL_MAX; }

/* Returns OK if the frame was accepted; then the reply follows from on_tx_done. */
static uint32_t submit_stream_raw(spinel_rcp_t *rcp, uint8_t tid, spinel_reader_t *r)
{
    if (!rcp->cfg.phy_enabled)
        return SPINEL_STATUS_INVALID_STATE;
    if (rcp->tx_count >= RCP_TX_QUEUE_LEN)
        return SPINEL_STATUS_NOMEM;
    size_t len = 0;
    const uint8_t *psdu = spinel_get_data_len(r, &len);
    const uint8_t channel = spinel_get_u8(r);
    if (!r->ok)
        return SPINEL_STATUS_PARSE_ERROR;
    if (len < ZB_PSDU_MIN || len > ZB_PSDU_MAX || !valid_channel(channel))
        return SPINEL_STATUS_INVALID_ARGUMENT;

    rcp_tx_request_t req = {
        .len = (uint8_t)len,
        .tid = tid,
        .channel = channel,
        .rx_channel_after = channel,
        .csma = true,
        .max_backoffs = DEFAULT_BACKOFFS,
        .max_retries = DEFAULT_RETRIES,
        .tx_power_dbm = RCP_TX_POWER_DEFAULT,
    };
    memcpy(req.psdu, psdu, len);
    bool header_updated = false;
    read_tx_metadata(r, &req, &header_updated);
    if (!valid_channel(req.rx_channel_after))
        return SPINEL_STATUS_INVALID_ARGUMENT;

    const rcp_err_t e = rcp->radio.ops->submit_tx(rcp->radio.ctx, &req);
    if (e != RCP_OK)
        return status_of(e);
    /* With MAC security OpenThread's host expects a key index and frame counter after a true
     * "header updated". We never write those, so say false (FCF bit 3 = security enabled). */
    rcp->tx_header_updated[((unsigned)rcp->tx_head + rcp->tx_count) % TX_FLAGS] =
        header_updated && !(req.psdu[0] & 0x08u);
    rcp->tx_count++;
    return SPINEL_STATUS_OK;
}

static void set_stream_raw(spinel_rcp_t *rcp, uint8_t header, spinel_reader_t *r)
{
    const uint32_t status = submit_stream_raw(rcp, SPINEL_HEADER_TID(header), r);
    if (status == SPINEL_STATUS_OK) {
        rcp->stats.tx_accepted++;
        return;
    }
    rcp->stats.tx_rejected++;
    reply_status(rcp, header, status);
}

/* ---- commands ---------------------------------------------------------------------------- */

static void handle_reset(spinel_rcp_t *rcp, uint8_t header, spinel_reader_t *r)
{
    const uint8_t type = spinel_remaining(r) ? spinel_get_u8(r) : SPINEL_RESET_STACK;
    if (type != SPINEL_RESET_STACK && type != SPINEL_RESET_PLATFORM) {
        reply_status(rcp, header, SPINEL_STATUS_INVALID_ARGUMENT);
        return;
    }
    uint32_t announce = RCP_RESET_POWER_ON; /* as OpenThread reports a stack reset */
    if (type == SPINEL_RESET_PLATFORM) {
        rcp->radio.ops->platform_reset(rcp->radio.ctx); /* does not return on the target */
        announce = RCP_RESET_SOFTWARE;
    }
    const rcp_err_t e = rcp->radio.ops->reset(rcp->radio.ctx);
    set_defaults(rcp);
    if (e == RCP_OK)
        send_status(rcp, UNSOLICITED, announce);
    else
        reply_status(rcp, header, status_of(e)); /* no reset happened: do not announce one */
}

static void handle_property(spinel_rcp_t *rcp, uint8_t header, uint32_t cmd, spinel_reader_t *r)
{
    const uint32_t prop = spinel_get_uint(r);
    if (!r->ok) {
        reply_status(rcp, header, SPINEL_STATUS_PARSE_ERROR);
        return;
    }
    if (cmd == SPINEL_CMD_PROP_VALUE_GET) {
        reply_value(rcp, header, prop);
    } else if (is_src_match_table(prop)) {
        const rcp_src_match_op_t op = cmd == SPINEL_CMD_PROP_VALUE_SET      ? RCP_SRC_MATCH_REPLACE
                                      : cmd == SPINEL_CMD_PROP_VALUE_INSERT ? RCP_SRC_MATCH_ADD
                                                                            : RCP_SRC_MATCH_REMOVE;
        reply_status(rcp, header, change_src_match(rcp, prop, op, r));
    } else if (cmd != SPINEL_CMD_PROP_VALUE_SET) {
        reply_status(rcp, header, SPINEL_STATUS_PROP_NOT_FOUND);
    } else if (prop == SPINEL_PROP_STREAM_RAW) {
        set_stream_raw(rcp, header, r);
    } else {
        const uint32_t status = set_value(rcp, prop, r);
        if (status != SPINEL_STATUS_OK) {
            reply_status(rcp, header, status);
        } else if (prop == SPINEL_PROP_MAC_SCAN_STATE && wants_reply(header)) {
            /* Echo the value given: after "idle" the current channel is still being measured. */
            spinel_writer_t w = frame_begin(rcp, header, prop);
            spinel_put_u8(&w, r->buf[r->pos - 1u]);
            (void)frame_send(rcp, &w, true);
        } else {
            reply_value(rcp, header, prop);
        }
    }
}

static void handle_frame(spinel_rcp_t *rcp, const uint8_t *frame, size_t len)
{
    spinel_reader_t r;
    spinel_reader_init(&r, frame, len);
    const uint8_t header = spinel_get_u8(&r);
    if (!r.ok || (header & SPINEL_HEADER_FLAG_MASK) != SPINEL_HEADER_FLAG)
        return;
    rcp->stats.commands++;
    if (SPINEL_HEADER_IID(header) != 0) {
        reply_status(rcp, header, SPINEL_STATUS_INVALID_INTERFACE);
        return;
    }
    const uint32_t cmd = spinel_get_uint(&r);
    if (!r.ok) {
        reply_status(rcp, header, SPINEL_STATUS_PARSE_ERROR);
        return;
    }
    switch (cmd) {
    case SPINEL_CMD_NOOP: reply_status(rcp, header, SPINEL_STATUS_OK); break;
    case SPINEL_CMD_RESET: handle_reset(rcp, header, &r); break;
    case SPINEL_CMD_PROP_VALUE_GET:
    case SPINEL_CMD_PROP_VALUE_SET:
    case SPINEL_CMD_PROP_VALUE_INSERT:
    case SPINEL_CMD_PROP_VALUE_REMOVE: handle_property(rcp, header, cmd, &r); break;
    default: reply_status(rcp, header, SPINEL_STATUS_INVALID_COMMAND); break;
    }
}

/* ---- public ------------------------------------------------------------------------------ */

void spinel_rcp_init(spinel_rcp_t *rcp, const rcp_radio_t *radio, spinel_write_t write,
                     void *write_ctx, const char *version)
{
    memset(rcp, 0, sizeof *rcp);
    rcp->radio = *radio;
    rcp->write = write;
    rcp->write_ctx = write_ctx;
    strncpy(rcp->version, version, sizeof rcp->version - 1u);
    rcp->last_status = RCP_RESET_POWER_ON;
    hdlc_decoder_init(&rcp->decoder, rcp->rx_buf, sizeof rcp->rx_buf);
    radio->ops->attach(radio->ctx, &callbacks, rcp);
    (void)radio->ops->reset(radio->ctx);
    radio->ops->get_info(radio->ctx, &rcp->info);
    set_defaults(rcp);
}

void spinel_rcp_start(spinel_rcp_t *rcp, rcp_reset_reason_t reason)
{
    static const uint8_t wake[2] = {HDLC_XON, HDLC_FLAG};
    if (!rcp->write(rcp->write_ctx, wake, sizeof wake, true))
        rcp->stats.replies_lost++;
    send_status(rcp, UNSOLICITED, reason);
}

void spinel_rcp_rx(spinel_rcp_t *rcp, const uint8_t *data, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        const hdlc_result_t res = hdlc_decoder_push(&rcp->decoder, data[i]);
        if (res == HDLC_FRAME) {
            rcp->stats.hdlc_frames++;
            handle_frame(rcp, rcp->rx_buf, rcp->decoder.frame_len);
        } else if (res != HDLC_NONE) {
            rcp->stats.hdlc_errors++;
        }
    }
}

void spinel_rcp_poll(spinel_rcp_t *rcp) { rcp->radio.ops->process(rcp->radio.ctx); }

void spinel_rcp_get_config(const spinel_rcp_t *rcp, spinel_rcp_config_t *out) { *out = rcp->cfg; }

bool spinel_rcp_restore(spinel_rcp_t *rcp, const spinel_rcp_config_t *cfg)
{
    if (!valid_channel(cfg->channel) || cfg->promiscuous > RCP_PROMISC_FULL)
        return false;
    rcp->cfg = *cfg;
    if (apply_config(rcp) == RCP_OK)
        return true;
    (void)rcp->radio.ops->reset(rcp->radio.ctx);
    set_defaults(rcp);
    return false;
}

void spinel_rcp_debug(spinel_rcp_t *rcp, const char *text)
{
    spinel_writer_t w = frame_begin(rcp, UNSOLICITED, SPINEL_PROP_STREAM_DEBUG);
    size_t n = strlen(text);
    if (n > w.cap - w.len - 1u)
        n = w.cap - w.len - 1u;
    spinel_put_data(&w, (const uint8_t *)text, n);
    spinel_put_u8(&w, 0);
    (void)frame_send(rcp, &w, false);
}

void spinel_rcp_get_stats(const spinel_rcp_t *rcp, spinel_rcp_stats_t *out) { *out = rcp->stats; }
