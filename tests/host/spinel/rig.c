// SPDX-License-Identifier: AGPL-3.0-or-later
#include "rig.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "spinel_hdlc.h"

unsigned rig_failures;

__attribute__((format(printf, 3, 4)))
static rcp_err_t called(rig_t *r, const char *op, const char *fmt, ...)
{
    size_t n = strlen(r->calls);
    if (n)
        n += (size_t)snprintf(r->calls + n, sizeof r->calls - n, " ");
    n += (size_t)snprintf(r->calls + n, sizeof r->calls - n, "%s(", op);
    va_list ap;
    va_start(ap, fmt);
    n += (size_t)vsnprintf(r->calls + n, sizeof r->calls - n, fmt, ap);
    va_end(ap);
    snprintf(r->calls + n, sizeof r->calls - n, ")");
    if (r->fail != RCP_OK && (!r->fail_op || strcmp(r->fail_op, op) == 0))
        return r->fail;
    return RCP_OK;
}

static void op_attach(void *p, const rcp_radio_callbacks_t *cb, void *ctx)
{
    rig_t *r = p;
    r->cb = *cb;
    r->cb_ctx = ctx;
    called(r, "attach", "%s", "");
}
static rcp_err_t op_reset(void *p) { return called(p, "reset", "%s", ""); }
static void op_get_info(void *p, rcp_radio_info_t *out)
{
    (void)p;
    *out = (rcp_radio_info_t){.hwaddr = 0x0102030405060708u,
                              .rx_sensitivity_dbm = -95,
                              .tx_power_min_dbm = -10,
                              .tx_power_max_dbm = 8,
                              .tx_power_default_dbm = 5,
                              .cca_threshold_default_dbm = -75};
}
static void op_get_stats(void *p, rcp_radio_stats_t *out)
{
    (void)p;
    uint32_t w[RCP_RADIO_STATS_WORDS];
    for (unsigned i = 0; i < RCP_RADIO_STATS_WORDS; i++)
        w[i] = 0x100u + i;
    /* cppcheck-suppress uninitvar ; the loop fills every word */
    memcpy(out, w, sizeof w);
}
static rcp_err_t op_set_enabled(void *p, bool on) { return called(p, "set_enabled", "%d", on); }
static rcp_err_t op_set_rx_on(void *p, bool on) { return called(p, "set_rx_on", "%d", on); }
static rcp_err_t op_set_channel(void *p, uint8_t c) { return called(p, "set_channel", "%d", c); }
static rcp_err_t op_set_pan_id(void *p, uint16_t v) { return called(p, "set_pan_id", "%04x", v); }
static rcp_err_t op_set_short(void *p, uint16_t v) { return called(p, "set_short_addr", "%04x", v); }
static rcp_err_t op_set_ext(void *p, uint64_t v)
{
    return called(p, "set_ext_addr", "%016llx", (unsigned long long)v);
}
static rcp_err_t op_set_promisc(void *p, rcp_promisc_t m)
{
    return called(p, "set_promiscuous", "%d", (int)m);
}
static rcp_err_t op_set_tx_power(void *p, int8_t dbm, int8_t *actual)
{
    rig_t *r = p;
    const rcp_err_t e = called(r, "set_tx_power", "%d", dbm);
    if (e == RCP_OK)
        *actual = dbm > r->tx_power_max ? r->tx_power_max : dbm;
    return e;
}
static rcp_err_t op_set_cca(void *p, int8_t dbm) { return called(p, "set_cca_threshold", "%d", dbm); }
static rcp_err_t op_match_enable(void *p, bool on) { return called(p, "src_match_enable", "%d", on); }

static const char *const match_op[] = {"replace", "add", "remove"};

static rcp_err_t op_match_short(void *p, rcp_src_match_op_t op, const uint16_t *list, size_t n)
{
    char text[600] = "";
    for (size_t i = 0; i < n && i < 100; i++)
        snprintf(text + 5 * i, sizeof text - 5 * i, ",%04x", list[i]);
    const rcp_err_t e = called(p, "src_match_short", "%s%s", match_op[op], text);
    return e == RCP_OK && n > RCP_SRC_MATCH_MAX ? RCP_ERR_NO_MEM : e;
}
static rcp_err_t op_match_ext(void *p, rcp_src_match_op_t op, const uint64_t *list, size_t n)
{
    char text[2300] = "";
    for (size_t i = 0; i < n && i < 130; i++)
        snprintf(text + 17 * i, sizeof text - 17 * i, ",%016llx", (unsigned long long)list[i]);
    const rcp_err_t e = called(p, "src_match_ext", "%s%s", match_op[op], text);
    return e == RCP_OK && n > RCP_SRC_MATCH_MAX ? RCP_ERR_NO_MEM : e;
}
static rcp_err_t op_submit_tx(void *p, const rcp_tx_request_t *req)
{
    rig_t *r = p;
    const rcp_err_t e = called(r, "submit_tx", "%d", req->tid);
    if (e == RCP_OK && r->tx_count < 32)
        r->tx[r->tx_count++] = *req;
    return e;
}
static rcp_err_t op_energy_scan(void *p, uint8_t ch, uint16_t ms)
{
    return called(p, "energy_scan", "%d,%d", ch, ms);
}
static rcp_err_t op_get_rssi(void *p, int8_t *dbm)
{
    rig_t *r = p;
    *dbm = r->rssi;
    return called(r, "get_rssi", "%s", "");
}
static void op_process(void *p)
{
    rig_t *r = p;
    void (*f)(void *) = r->on_process;
    r->on_process = NULL;
    if (f)
        f(r);
}
static void op_platform_reset(void *p) { called(p, "platform_reset", "%s", ""); }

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

/* Decode with an independent, deliberately naive unstuffer, so that the encoder is not only
 * checked against its own decoder. */
static bool sink(void *p, const uint8_t *d, size_t len, bool solicited)
{
    rig_t *r = p;
    if (r->refuse_all || (r->refuse_unsolicited && !solicited))
        return false;
    if (len == 2) {
        memcpy(r->raw, d, 2);
        r->raw_count++;
        return true;
    }
    if (len < 6 || d[0] != 0x7E || d[len - 1] != 0x7E || r->out_count >= 64) {
        printf("bad write of %zu octets\n", len);
        rig_failures++;
        return true;
    }
    uint8_t *o = r->out[r->out_count].data;
    size_t n = 0;
    uint32_t crc = 0xFFFF;
    for (size_t i = 1; i + 1 < len; i++) {
        uint8_t b = d[i];
        if (b == 0x7D)
            b = d[++i] ^ 0x20;
        for (int k = 0; k < 8; k++) {
            const uint32_t bit = (crc ^ (uint32_t)(b >> k)) & 1u;
            crc = (crc >> 1) ^ (bit ? 0x8408u : 0u);
        }
        if (n < sizeof r->out[0].data)
            o[n] = b;
        n++;
    }
    if (crc != 0xF0B8 || n > SPINEL_TX_FRAME_MAX + 2) {
        printf("bad FCS or length in output\n");
        rig_failures++;
    }
    r->out[r->out_count].len = n - 2;
    r->out[r->out_count++].solicited = solicited;
    return true;
}

void rig_init(rig_t *r)
{
    memset(r, 0, sizeof *r);
    r->rssi = -91;
    r->tx_power_max = 8;
    const rcp_radio_t radio = {.ops = &ops, .ctx = r};
    spinel_rcp_init(&r->rcp, &radio, sink, r, "TEST/1.0");
    rig_expect_calls(r, "attach() reset()", __FILE__, __LINE__);
}

size_t rig_hex(uint8_t *out, size_t cap, const char *hex)
{
    size_t n = 0;
    while (*hex) {
        if (*hex == ' ') {
            hex++;
            continue;
        }
        const char pair[3] = {hex[0], hex[1], 0};
        if (n == cap || !hex[1])
            abort();
        out[n++] = (uint8_t)strtoul(pair, NULL, 16);
        hex += 2;
    }
    return n;
}

void rig_feed(rig_t *r, const uint8_t *data, size_t len, size_t piece)
{
    for (size_t i = 0; i < len; i += piece)
        spinel_rcp_rx(&r->rcp, data + i, len - i < piece ? len - i : piece);
}

void rig_send(rig_t *r, const char *hex)
{
    uint8_t payload[1200], wire[2500];
    const size_t n = rig_hex(payload, sizeof payload, hex);
    rig_feed(r, wire, hdlc_encode(wire, sizeof wire, payload, n), 1);
}

void rig_expect(rig_t *r, const char *hex, const char *file, int line)
{
    uint8_t want[256];
    const size_t n = rig_hex(want, sizeof want, hex);
    if (r->out_head == r->out_count) {
        printf("%s:%d: no output, expected %s\n", file, line, hex);
        rig_failures++;
        return;
    }
    const uint8_t *got = r->out[r->out_head].data;
    const size_t len = r->out[r->out_head].len;
    if (len != n || memcmp(got, want, n) != 0) {
        printf("%s:%d: expected %s\n    got", file, line, hex);
        for (size_t i = 0; i < len; i++)
            printf(" %02X", got[i]);
        printf("\n");
        rig_failures++;
    }
    if (++r->out_head == r->out_count)
        r->out_head = r->out_count = 0;
}

void rig_expect_calls(rig_t *r, const char *calls, const char *file, int line)
{
    if (strcmp(r->calls, calls) != 0) {
        printf("%s:%d: expected calls \"%s\"\n    got \"%s\"\n", file, line, calls, r->calls);
        rig_failures++;
    }
    r->calls[0] = 0;
}

void rig_process(rig_t *r, void (*events)(void *))
{
    r->on_process = events;
    spinel_rcp_poll(&r->rcp);
}

static rcp_tx_result_t done;
static void deliver_done(void *p)
{
    rig_t *r = p;
    r->cb.tx_done(r->cb_ctx, &done);
}

void rig_tx_done(rig_t *r, unsigned k, rcp_tx_status_t status)
{
    done = (rcp_tx_result_t){.tid = r->tx[k].tid, .status = status, .attempts = 1,
                             .channel = r->tx[k].channel, .timestamp_us = 0x112233};
    rig_process(r, deliver_done);
}
