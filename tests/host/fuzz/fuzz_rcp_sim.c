// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * A byte stream from the host and frames from the air into the whole simulated board: spinel, the transmit state
 * machine and queue, receive path and source match of zb_mac, and rcp_sim's radio between them. It reaches what
 * lies between the parsers: commands while a frame is on air, scans over transmissions, resets in the middle.
 *
 * Input: operations, by the first octet:
 *   00..7F  a command frame with that many payload octets (framing and FCS are added)
 *   80..FF  by the low three bits: raw host octets, time passing or the last command again up to 20 times, a frame
 *           from a device, a poll or a source-match table around its limit, a device that joins or a transmit of
 *           any length around the limits, noise
 *
 * Checks: the sanitizers; abort() in the simulator, where a ring overflows or a wait has no end; every write is a
 * well-formed frame; the radio gets no frame longer than the longest; changes of the
 * source-match tables end as a simple model of them says. Simulated time and work per input are limited.
 */
#include "fuzz.h"
#include "fuzz_host.h"
#include "sim.h"
#include "spinel_hdlc.h"
#include "spinel_rcp.h"

#define TIME_MAX_US 3000000u
#define STEPS_MAX 20000u

static spinel_rcp_t *rcp;
static unsigned steps;

/* What goes from spinel to the simulated radio, checked on the way. */
static const rcp_radio_ops_t *radio_ops;
static match_model_t shorts, exts;
static uint8_t again[FUZZ_COMMAND_MAX];
static size_t again_len;

static rcp_err_t checked_submit_tx(void *p, const rcp_tx_request_t *q)
{
    FUZZ_CHECK(q->len >= ZB_PSDU_MIN && q->len <= ZB_PSDU_MAX);
    return radio_ops->submit_tx(p, q);
}
static rcp_err_t checked_reset(void *p)
{
    const rcp_err_t e = radio_ops->reset(p);
    if (e == RCP_OK)
        shorts.count = exts.count = 0;
    return e;
}
static rcp_err_t checked_match_short(void *p, rcp_src_match_op_t op, const uint16_t *list, size_t n)
{
    const rcp_err_t e = radio_ops->src_match_short(p, op, list, n);
    FUZZ_CHECK(e == match_model_update(&shorts, op, list, NULL, n));
    return e;
}
static rcp_err_t checked_match_ext(void *p, rcp_src_match_op_t op, const uint64_t *list, size_t n)
{
    const rcp_err_t e = radio_ops->src_match_ext(p, op, list, n);
    FUZZ_CHECK(e == match_model_update(&exts, op, NULL, list, n));
    return e;
}

/* script.c watches for expectations; there are none here. */
void script_saw_ack(int from, int to, bool fp) { (void)from; (void)to; (void)fp; }
void script_saw_tx(const uint8_t *psdu, size_t len) { FUZZ_CHECK(zb_fcs16(psdu, len) == 0); }
void script_saw_peer(int peer, const char *what) { (void)peer; (void)what; }

static bool sink(void *ctx, const uint8_t *d, size_t len, bool solicited)
{
    (void)ctx;
    (void)solicited;
    uint8_t buf[SPINEL_TX_FRAME_MAX + 2];
    hdlc_decoder_t dec;
    hdlc_decoder_init(&dec, buf, sizeof buf);
    for (size_t i = 0; len != 2 && i < len; i++)
        FUZZ_CHECK(hdlc_decoder_push(&dec, d[i]) == (i + 1 == len ? HDLC_FRAME : HDLC_NONE));
    return true;
}

/* As the main loop of rcp_sim --fast: spinel runs between any two events. */
static void run_until(uint64_t until)
{
    uint64_t next;
    while (sim_next(&next) && next <= until && steps++ < STEPS_MAX) {
        (void)sim_step();
        spinel_rcp_poll(rcp);
    }
    if (sim_now < until)
        sim_now = until;
    spinel_rcp_poll(rcp);
}

static void host(const uint8_t *d, size_t n)
{
    for (size_t i = 0; i < n; i++)
        spinel_rcp_rx(rcp, &d[i], 1);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    fuzz_in_t in = {data, size};
    sim_reset();
    air_reset();
    peers_reset();
    steps = 0;
    const peer_cfg_t child = {.name = "child", .short_addr = 0x1234, .ext_addr = UINT64_C(0x00124B0001020304),
                              .rssi = -60, .channel = 15, .ack = true, .ack_delay = ZB_TURNAROUND_US, .pan = 0x1062};
    peer_cfg_t router = child;
    memcpy(router.name, "router", sizeof "router");
    router.short_addr = 0x5678;
    router.ext_addr++;
    router.beacon = true;
    (void)peer_add(&child);
    (void)peer_add(&router);
    rcp_radio_t radio;
    radio_init(&radio);
    radio_ops = radio.ops;
    rcp_radio_ops_t checked = *radio_ops;
    checked.submit_tx = checked_submit_tx;
    checked.reset = checked_reset;
    checked.src_match_short = checked_match_short;
    checked.src_match_ext = checked_match_ext;
    radio.ops = &checked;
    shorts.count = exts.count = 0;
    rcp = fuzz_alloc(sizeof *rcp);
    spinel_rcp_init(rcp, &radio, sink, NULL, "FUZZ/1.0");

    again_len = 0;
    while (in.left && sim_now < TIME_MAX_US && steps < STEPS_MAX) {
        const uint8_t op = fuzz_u8(&in);
        uint8_t buf[127];
        static uint8_t wire[HDLC_ENCODED_MAX(FUZZ_COMMAND_MAX)];
        if (!(op & 0x80u)) {
            again_len = op;
            fuzz_bytes(&in, again, again_len);
            host(wire, hdlc_encode(wire, sizeof wire, again, again_len));
        } else {
            const int peer = op >> 3 & 1;
            switch (op & 7u) {
            case 0: {
                size_t n = fuzz_u8(&in) % sizeof buf;
                n = n < in.left ? n : in.left;
                fuzz_bytes(&in, buf, n);
                host(buf, n);
                break;
            }
            case 1:
                if (op & 0x40u) {
                    const size_t len = hdlc_encode(wire, sizeof wire, again, again_len);
                    for (unsigned i = 0, n = 1u + fuzz_u8(&in) % 20u; i < n; i++)
                        host(wire, len);
                } else {
                    run_until(sim_now + fuzz_u8(&in));
                }
                break;
            case 2: run_until(sim_now + 64u * fuzz_u8(&in)); break;
            case 3: run_until(sim_now + 2000u * fuzz_u8(&in)); break;
            case 4: { /* any octets; the device adds the FCS */
                const uint8_t n = fuzz_u8(&in) % 126u;
                fuzz_bytes(&in, buf, n);
                peer_send(peer, buf, n, op >> 4 & 3u);
                break;
            }
            case 5:
                if (op & 0x40u) {
                    again_len = fuzz_match_command(&in, again);
                    host(wire, hdlc_encode(wire, sizeof wire, again, again_len));
                } else {
                    peer_poll(peer, 0x1062, op & 16u, 0);
                }
                break;
            case 6:
                if (op & 0x40u) {
                    again_len = fuzz_transmit(&in, again);
                    host(wire, hdlc_encode(wire, sizeof wire, again, again_len));
                } else {
                    peer_join(peer, 0x80);
                }
                break;
            default: { /* not read inside the call: compilers differ in the order of the arguments */
                const uint8_t rssi = fuzz_u8(&in) | 0x80u, duration = fuzz_u8(&in);
                (void)air_send(SRC_NOISE, 15, (int8_t)rssi, NULL, 0, 64u * duration);
                break;
            }
            }
        }
        spinel_rcp_poll(rcp);
        FUZZ_CHECK(rcp->tx_count <= RCP_TX_QUEUE_LEN);
    }
    run_until(sim_now + 100000u);
    FUZZ_CHECK(rcp->stats.replies_lost == 0);
    free(rcp);
    sim_reset();
    air_reset();
    return 0;
}
