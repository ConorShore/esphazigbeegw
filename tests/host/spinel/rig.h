// SPDX-License-Identifier: AGPL-3.0-or-later
/* A spinel_rcp_t between a scripted host and a fake radio that records its calls. */
#ifndef RIG_H
#define RIG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "spinel_rcp.h"

typedef struct {
    /* fake radio: next results, and what it was told */
    rcp_radio_callbacks_t cb;
    void *cb_ctx;
    rcp_err_t fail;      /* result of the op named fail_op, or of all if fail_op is NULL */
    const char *fail_op; /* e.g. "set_channel" */
    int8_t rssi;
    int8_t tx_power_max;
    char calls[4096]; /* "op(args) op(args) ..." */
    rcp_tx_request_t tx[32];
    unsigned tx_count;
    void (*on_process)(void *rig); /* runs inside process(), where callbacks are allowed */

    /* output of the RCP, decoded */
    struct {
        uint8_t data[SPINEL_TX_FRAME_MAX + 2]; /* the FCS is stored too, but not counted */
        size_t len;
        bool solicited;
    } out[64];
    unsigned out_head, out_count;
    uint8_t raw[2]; /* octets sent outside frames by spinel_rcp_start */
    unsigned raw_count;
    bool refuse_unsolicited, refuse_all;

    spinel_rcp_t rcp;
} rig_t;

/** Fresh RCP; the calls made by init are checked and cleared. */
void rig_init(rig_t *r);
/** Send one Spinel payload given in hexadecimal. */
void rig_send(rig_t *r, const char *hex);
/** Send raw octets, in pieces of the given size. */
void rig_feed(rig_t *r, const uint8_t *data, size_t len, size_t piece);
/** The next output frame must be exactly this one. */
void rig_expect(rig_t *r, const char *hex, const char *file, int line);
void rig_expect_calls(rig_t *r, const char *calls, const char *file, int line);
void rig_process(rig_t *r, void (*events)(void *rig));
/** Finish the k-th transmit accepted so far. */
void rig_tx_done(rig_t *r, unsigned k, rcp_tx_status_t status);
size_t rig_hex(uint8_t *out, size_t cap, const char *hex);

extern unsigned rig_failures;

#define SEND(hex) rig_send(&r, hex)
#define EXPECT(hex) rig_expect(&r, hex, __FILE__, __LINE__)
#define EXPECT_CALLS(s) rig_expect_calls(&r, s, __FILE__, __LINE__)
#define EXPECT_NONE() CHECK_EQ(r.out_count - r.out_head, 0)
/** Command, exact reply, exact radio calls, nothing else. */
#define EXCHANGE(cmd, reply, ops) (SEND(cmd), EXPECT(reply), EXPECT_CALLS(ops))
/** Must be the last statement of every test that uses the rig. */
#define RIG_DONE()                                                                                 \
    do {                                                                                           \
        EXPECT_NONE();                                                                             \
        CHECK_EQ(rig_failures, 0);                                                                 \
        rig_failures = 0;                                                                          \
    } while (0)

#endif /* RIG_H */
