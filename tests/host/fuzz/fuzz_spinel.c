// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * Streams of host commands into spinel_rcp, with radio events between them and a radio that may refuse.
 *
 * Input: one octet of start options (bit 0: restore the configuration that follows), then operations:
 *   00..7F  a command frame with that many payload octets; framing and FCS are added here, because a fuzzer that
 *           has to find a CRC first spends its time in the decoder. The payload begins with the Spinel header.
 *   80..FF  by the low four bits, see event() below: raw octets without framing, long frames, radio events, a
 *           failing radio operation, a full transport, the last command again up to 20 times, a transmit of any
 *           length around the limits, a source-match table of any length around its limit
 *
 * Checks: the sanitizers; every write is one well-formed frame; every command with a transaction ID is answered
 * exactly once, one without never; the arguments given to the radio are within the limits of rcp_radio.h; the
 * count of transmits under way agrees with the radio's; a frame reaches the radio as it was sent; the source-match
 * tables hold what a simple model of them holds.
 */
#include "fuzz.h"
#include "fuzz_host.h"
#include "spinel_rcp.h"
#include "zb_srcmatch.h"

typedef enum { EV_NONE, EV_RX, EV_TX_DONE, EV_SCAN_DONE, EV_RADIO_RESET } event_t;

static struct {
    spinel_rcp_t *rcp;
    /* radio */
    const rcp_radio_callbacks_t *cb;
    void *cb_ctx;
    zb_srcmatch_t match;
    match_model_t shorts, exts; /* what has to be in it */
    bool enabled, scanning;
    uint8_t scan_channel;
    uint8_t tid[RCP_TX_QUEUE_LEN];
    unsigned sent, aborted; /* frames without a report; how many of them are only waiting for "aborted" */
    unsigned fail_in;       /* the n-th operation from now fails */
    rcp_err_t fail;
    bool desync;            /* a reset failed: the two sides may disagree about what is under way */
    event_t event;
    fuzz_in_t *in;
    /* transport */
    uint8_t refuse;         /* bit 0 unsolicited, bit 1 solicited */
    unsigned replies, announcements;
    uint8_t last_tid;
    /* host */
    uint8_t again[FUZZ_COMMAND_MAX];
    size_t again_len;
    bool exact;             /* the frame that spinel handles now is this one */
} f;

/* ---- radio ---------------------------------------------------------------------------------- */

static bool failing(rcp_err_t *e)
{
    if (f.fail_in == 0)
        return false;
    f.fail_in--;
    if (f.fail_in != 0)
        return false;
    *e = f.fail;
    return true;
}
#define MAY_FAIL()                                                                                 \
    do {                                                                                           \
        rcp_err_t e_;                                                                              \
        (void)p;                                                                                   \
        if (failing(&e_))                                                                          \
            return e_;                                                                             \
    } while (0)

static void clear_match(void)
{
    zb_srcmatch_clear(&f.match);
    f.shorts.count = f.exts.count = 0;
}

static bool channel_ok(uint8_t c) { return c >= ZB_CHANNEL_MIN && c <= ZB_CHANNEL_MAX; }

static void op_attach(void *p, const rcp_radio_callbacks_t *cb, void *ctx)
{
    (void)p;
    f.cb = cb;
    f.cb_ctx = ctx;
}
static rcp_err_t op_reset(void *p)
{
    rcp_err_t e;
    (void)p;
    if (failing(&e)) {
        f.desync = true;
        return e;
    }
    f.enabled = f.scanning = false;
    f.sent = f.aborted = 0;
    clear_match();
    return RCP_OK;
}
static void op_get_info(void *p, rcp_radio_info_t *out)
{
    (void)p;
    *out = (rcp_radio_info_t){.hwaddr = 0x0102030405060708u, .rx_sensitivity_dbm = -95,
                              .tx_power_min_dbm = -10, .tx_power_max_dbm = 8,
                              .tx_power_default_dbm = 5, .cca_threshold_default_dbm = -75};
}
static void op_get_stats(void *p, rcp_radio_stats_t *out)
{
    (void)p;
    memset(out, 0x7E, sizeof *out); /* every octet has to be escaped: the longest reply there is */
}
static rcp_err_t op_set_enabled(void *p, bool on)
{
    MAY_FAIL();
    if (!on) {
        f.scanning = false;
        f.aborted = f.sent;
    }
    f.enabled = on;
    return RCP_OK;
}
static rcp_err_t op_set_rx_on(void *p, bool on)
{
    (void)on;
    MAY_FAIL();
    return RCP_OK;
}
static rcp_err_t op_set_channel(void *p, uint8_t c)
{
    FUZZ_CHECK(channel_ok(c));
    MAY_FAIL();
    return f.scanning ? RCP_ERR_INVALID_STATE : RCP_OK;
}
static rcp_err_t op_set_16(void *p, uint16_t v)
{
    (void)v;
    MAY_FAIL();
    return RCP_OK;
}
static rcp_err_t op_set_ext(void *p, uint64_t v)
{
    (void)v;
    MAY_FAIL();
    return RCP_OK;
}
static rcp_err_t op_set_promisc(void *p, rcp_promisc_t m)
{
    FUZZ_CHECK((unsigned)m <= RCP_PROMISC_FULL);
    MAY_FAIL();
    return RCP_OK;
}
static rcp_err_t op_set_tx_power(void *p, int8_t dbm, int8_t *actual)
{
    MAY_FAIL();
    *actual = (int8_t)(dbm > 8 ? 8 : dbm < -10 ? -10 : dbm);
    return RCP_OK;
}
static rcp_err_t op_set_cca(void *p, int8_t dbm)
{
    (void)dbm;
    MAY_FAIL();
    return RCP_OK;
}
static rcp_err_t op_match_enable(void *p, bool on)
{
    MAY_FAIL();
    zb_srcmatch_enable(&f.match, on);
    return RCP_OK;
}
static rcp_err_t op_match_short(void *p, rcp_src_match_op_t op, const uint16_t *list, size_t n)
{
    MAY_FAIL();
    const rcp_err_t e = zb_srcmatch_update_short(&f.match, op, list, n);
    FUZZ_CHECK(e == match_model_update(&f.shorts, op, list, NULL, n));
    return e;
}
static rcp_err_t op_match_ext(void *p, rcp_src_match_op_t op, const uint64_t *list, size_t n)
{
    MAY_FAIL();
    const rcp_err_t e = zb_srcmatch_update_ext(&f.match, op, list, n);
    FUZZ_CHECK(e == match_model_update(&f.exts, op, NULL, list, n));
    return e;
}
static rcp_err_t op_submit_tx(void *p, const rcp_tx_request_t *q)
{
    FUZZ_CHECK(q->len >= ZB_PSDU_MIN && q->len <= ZB_PSDU_MAX && q->tid < 16);
    FUZZ_CHECK(channel_ok(q->channel) && channel_ok(q->rx_channel_after));
    if (f.exact && f.again[1] == SPINEL_CMD_PROP_VALUE_SET && f.again[2] == SPINEL_PROP_STREAM_RAW)
        FUZZ_CHECK(q->len == (f.again[3] | f.again[4] << 8) && memcmp(q->psdu, f.again + 5, q->len) == 0);
    FUZZ_CHECK(q->max_backoffs <= RCP_TX_MAX_BACKOFFS && q->max_retries <= RCP_TX_MAX_RETRIES);
    MAY_FAIL();
    if (!f.enabled)
        return RCP_ERR_INVALID_STATE;
    if (f.sent == RCP_TX_QUEUE_LEN) {
        FUZZ_CHECK(f.desync); /* the limit is spinel's to keep */
        return RCP_ERR_NO_MEM;
    }
    f.tid[f.sent++] = q->tid;
    return RCP_OK;
}
static rcp_err_t op_energy_scan(void *p, uint8_t channel, uint16_t ms)
{
    FUZZ_CHECK(channel_ok(channel) && ms != 0);
    MAY_FAIL();
    if (!f.enabled || f.scanning)
        return RCP_ERR_INVALID_STATE;
    f.scanning = true;
    f.scan_channel = channel;
    return RCP_OK;
}
static rcp_err_t op_get_rssi(void *p, int8_t *dbm)
{
    *dbm = -128;
    MAY_FAIL();
    *dbm = -91;
    return RCP_OK;
}

static void report_tx(rcp_tx_status_t status)
{
    rcp_tx_result_t r = {.tid = f.tid[0], .status = status, .attempts = 1, .channel = 11};
    if (status == RCP_TX_OK) {
        const uint8_t more = fuzz_u8(f.in);
        r.acked = more & 1u;
        r.ack_fp = more & 2u;
        r.ack_seq = fuzz_u8(f.in);
        r.timestamp_us = UINT64_C(0x7E7D1113F87E7D11);
    }
    memmove(f.tid, f.tid + 1, --f.sent);
    if (f.aborted)
        f.aborted--;
    f.cb->tx_done(f.cb_ctx, &r);
}

static void op_process(void *p)
{
    (void)p;
    const event_t event = f.event;
    f.event = EV_NONE;
    while (f.aborted)
        report_tx(RCP_TX_ABORTED);
    switch (event) {
    case EV_NONE: break;
    case EV_RX: {
        rcp_rx_frame_t *r = fuzz_alloc(sizeof *r);
        memset(r, 0, sizeof *r);
        r->len = (uint8_t)(ZB_PSDU_MIN + fuzz_u8(f.in) % (ZB_PSDU_MAX - ZB_PSDU_MIN + 1u));
        r->channel = (uint8_t)(ZB_CHANNEL_MIN + fuzz_u8(f.in) % 16u);
        r->rssi_dbm = (int8_t)fuzz_u8(f.in);
        r->lqi = fuzz_u8(f.in);
        r->timestamp_us = fuzz_u64(f.in);
        fuzz_bytes(f.in, r->psdu, r->len);
        f.cb->rx_frame(f.cb_ctx, r);
        free(r);
        break;
    }
    case EV_TX_DONE:
        if (f.sent)
            report_tx((rcp_tx_status_t)(fuzz_u8(f.in) % 5u));
        break;
    case EV_SCAN_DONE:
        if (f.scanning) {
            f.scanning = false;
            f.cb->energy_scan_done(f.cb_ctx, f.scan_channel, (int8_t)fuzz_u8(f.in));
        }
        break;
    case EV_RADIO_RESET:
        while (f.sent)
            report_tx(RCP_TX_FAILED);
        f.enabled = f.scanning = false;
        clear_match();
        f.cb->radio_reset(f.cb_ctx, (rcp_reset_reason_t)(RCP_RESET_POWER_ON + fuzz_u8(f.in) % 9u));
        break;
    default: break;
    }
}
static void op_platform_reset(void *p) { (void)p; }

static const rcp_radio_ops_t ops = {
    .attach = op_attach,
    .reset = op_reset,
    .get_info = op_get_info,
    .get_stats = op_get_stats,
    .set_enabled = op_set_enabled,
    .set_rx_on = op_set_rx_on,
    .set_channel = op_set_channel,
    .set_pan_id = op_set_16,
    .set_short_addr = op_set_16,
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

/* ---- transport ------------------------------------------------------------------------------- */

static bool sink(void *ctx, const uint8_t *d, size_t len, bool solicited)
{
    (void)ctx;
    if (len != 2) { /* 2: the wake-up octets of spinel_rcp_start */
        uint8_t buf[SPINEL_TX_FRAME_MAX + 2];
        hdlc_decoder_t dec;
        hdlc_decoder_init(&dec, buf, sizeof buf);
        for (size_t i = 0; i < len; i++)
            FUZZ_CHECK(hdlc_decoder_push(&dec, d[i]) == (i + 1 == len ? HDLC_FRAME : HDLC_NONE));
        spinel_reader_t r;
        spinel_reader_init(&r, buf, dec.frame_len);
        const uint8_t header = spinel_get_u8(&r);
        const uint32_t cmd = spinel_get_uint(&r);
        (void)spinel_get_uint(&r);
        FUZZ_CHECK(r.ok && (header & SPINEL_HEADER_FLAG_MASK) == SPINEL_HEADER_FLAG);
        FUZZ_CHECK(cmd == SPINEL_CMD_PROP_VALUE_IS);
        if (SPINEL_HEADER_TID(header)) {
            FUZZ_CHECK(solicited);
            f.replies++;
            f.last_tid = SPINEL_HEADER_TID(header);
        } else {
            f.announcements++;
        }
    }
    return !(f.refuse & (solicited ? 2u : 1u));
}

/* ---- the host --------------------------------------------------------------------------------- */

static void feed(const uint8_t *d, size_t n)
{
    uint8_t *exact = fuzz_alloc(n);
    if (n)
        memcpy(exact, d, n);
    spinel_rcp_rx(f.rcp, exact, n);
    free(exact);
}

/* The table that a lookup uses now holds exactly the addresses of the model. */
#define CHECK_TABLE(table, model, pending, type)                                                   \
    do {                                                                                           \
        const uint32_t now_ = atomic_load(&(table).active);                                        \
        FUZZ_CHECK(now_ < 3 && (table).count[now_] == (model).count);                              \
        for (size_t i_ = 0; i_ < (model).count; i_++) {                                            \
            FUZZ_CHECK(match_model_has(&(model), (table).addr[now_][i_]));                         \
            FUZZ_CHECK(pending(&f.match, (type)(model).addr[i_]));                                 \
        }                                                                                          \
    } while (0)

/* One command between two flags. between: the decoder was between frames before. */
static void command(const uint8_t *payload, size_t n, bool between)
{
    static uint8_t wire[HDLC_ENCODED_MAX(1200)];
    const size_t len = hdlc_encode(wire, sizeof wire, payload, n);
    FUZZ_CHECK(len != 0);
    const uint32_t accepted = f.rcp->stats.tx_accepted;
    f.replies = f.announcements = 0;
    feed(wire, len);
    if (!between)
        return; /* the opening flag may have ended another frame */
    const bool ours = n > 0 && n <= SPINEL_RX_FRAME_MAX && (payload[0] & 0xC0u) == 0x80u;
    const uint8_t tid = ours ? SPINEL_HEADER_TID(payload[0]) : 0;
    if (f.announcements) { /* RESET: announced to everybody instead of answered */
        FUZZ_CHECK(ours && n >= 2 && f.announcements == 1 && f.replies == 0);
    } else if (tid == 0 || f.rcp->stats.tx_accepted != accepted) {
        FUZZ_CHECK(f.replies == 0);
    } else {
        FUZZ_CHECK(f.replies == 1 && f.last_tid == tid);
    }
}

/* The command in f.again. A flag first ends whatever was open, so the answer and the frame must be this one's. */
static void repeat(void)
{
    static const uint8_t flag = 0x7E;
    feed(&flag, 1);
    f.exact = true;
    command(f.again, f.again_len, true);
    f.exact = false;
}

static void check_state(void)
{
    spinel_rcp_config_t c;
    spinel_rcp_get_config(f.rcp, &c);
    FUZZ_CHECK(channel_ok(c.channel) && c.promiscuous <= RCP_PROMISC_FULL);
    FUZZ_CHECK(f.rcp->tx_count <= RCP_TX_QUEUE_LEN);
    FUZZ_CHECK(f.desync || f.rcp->tx_count == f.sent);
    FUZZ_CHECK(f.match.shorts.count[atomic_load(&f.match.shorts.active)] == f.shorts.count);
    FUZZ_CHECK(f.match.exts.count[atomic_load(&f.match.exts.active)] == f.exts.count);
    FUZZ_CHECK(f.rcp->scan_channel == 0 || channel_ok(f.rcp->scan_channel));
}

/* Returns whether the decoder is still between two frames. */
static bool event(uint8_t op, fuzz_in_t *in)
{
    static uint8_t big[1200];
    switch (op & 15u) {
    case 0: f.event = EV_RX; break;
    case 1: f.event = EV_TX_DONE; break;
    case 2: f.event = EV_SCAN_DONE; break;
    case 3: f.event = EV_RADIO_RESET; break;
    case 4: { /* octets as they are */
        size_t n = fuzz_u8(in);
        n = n < in->left ? n : in->left;
        feed(in->p, n);
        in->p += n;
        in->left -= n;
        return false;
    }
    case 5:
        f.fail = (rcp_err_t)(1u + fuzz_u8(in) % RCP_ERR_FAILED);
        f.fail_in = 1u + (op >> 4 & 7u);
        return true;
    case 6: f.refuse = fuzz_u8(in) & 3u; return true;
    case 7: { /* a long frame: up to 16 octets, the rest filled with a pattern */
        const size_t n = fuzz_u16(in) % sizeof big, head = fuzz_u8(in) % 17u;
        const uint8_t fill = fuzz_u8(in);
        for (size_t i = 0; i < sizeof big; i++)
            big[i] = (uint8_t)(fill + i * (op >> 4 & 7u));
        fuzz_bytes(in, big, head);
        command(big, n, false);
        return true;
    }
    case 8: {
        char text[300] = {0};
        const size_t n = fuzz_u16(in) % sizeof text;
        memset(text, 'x', n ? n - 1 : 0);
        spinel_rcp_debug(f.rcp, text);
        return true;
    }
    case 9: /* reaches limits, such as that of the transmit queue, that single commands rarely add up to */
        for (unsigned i = 0, n = 1u + fuzz_u8(in) % 20u; i < n; i++)
            repeat();
        return true;
    case 10:
        if (op & 16u) { /* without the receiver every transmit is refused */
            static const uint8_t on[] = {0x81, SPINEL_CMD_PROP_VALUE_SET, SPINEL_PROP_PHY_ENABLED, 1};
            command(on, sizeof on, false);
        }
        f.again_len = fuzz_transmit(in, f.again);
        repeat();
        return true;
    case 11:
        f.again_len = fuzz_match_command(in, f.again);
        repeat();
        CHECK_TABLE(f.match.shorts, f.shorts, zb_srcmatch_pending_short, uint16_t);
        CHECK_TABLE(f.match.exts, f.exts, zb_srcmatch_pending_ext, uint64_t);
        return true;
    default: break; /* only poll */
    }
    spinel_rcp_poll(f.rcp);
    return true;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    fuzz_in_t in = {data, size};
    memset(&f, 0, sizeof f);
    f.in = &in;
    f.rcp = fuzz_alloc(sizeof *f.rcp);
    zb_srcmatch_init(&f.match);
    const rcp_radio_t radio = {.ops = &ops, .ctx = &f};
    spinel_rcp_init(f.rcp, &radio, sink, NULL, "FUZZ/1.0");
    if (fuzz_u8(&in) & 1u) { /* what the firmware does with the copy in RTC memory, after its CRC was good */
        const uint8_t flags = fuzz_u8(&in);
        const spinel_rcp_config_t c = {
            .phy_enabled = flags & 1u, .raw_stream = flags & 2u, .rx_on_when_idle = flags & 4u,
            .promiscuous = fuzz_u8(&in), .channel = fuzz_u8(&in), .tx_power_dbm = (int8_t)fuzz_u8(&in),
            .cca_threshold_dbm = (int8_t)fuzz_u8(&in), .pan_id = fuzz_u16(&in),
            .short_addr = fuzz_u16(&in), .ext_addr = fuzz_u64(&in)};
        f.fail = RCP_ERR_FAILED;
        f.fail_in = flags >> 3; /* 0: none */
        const bool good = channel_ok(c.channel) && c.promiscuous <= RCP_PROMISC_FULL;
        FUZZ_CHECK(!spinel_rcp_restore(f.rcp, &c) || good);
        check_state();
    }
    spinel_rcp_start(f.rcp, RCP_RESET_POWER_ON);

    bool between = true;
    while (in.left) {
        const uint8_t op = fuzz_u8(&in);
        if (op & 0x80u) {
            const bool still = event(op, &in);
            between = still && between;
            if ((op & 15u) == 7u || ((op & 15u) >= 9u && (op & 15u) <= 11u)) /* a complete frame ends whatever was open */
                between = true;
        } else {
            f.again_len = op;
            fuzz_bytes(&in, f.again, op);
            repeat();
            between = true;
        }
        check_state();
    }
    free(f.rcp);
    return 0;
}
