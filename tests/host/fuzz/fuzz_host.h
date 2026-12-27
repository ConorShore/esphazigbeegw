// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * fuzz_host.h - for the targets that play the host (spinel, rcp_sim): commands that are too long, or have too many
 * parts that must agree, to come out of single octets; and what the source-match tables must contain after them.
 */
#ifndef ZB_FUZZ_HOST_H
#define ZB_FUZZ_HOST_H

#include "fuzz.h"
#include "rcp_radio.h"
#include "spinel_codec.h"
#include "spinel_proto.h"
#include "zb_phy.h"

#define FUZZ_COMMAND_MAX 1200u

/**
 * A complete STREAM_RAW transmit of 0 to 130 octets, so both sides of the longest frame (127). Takes: length; TID;
 * channel (low four bits) and number of octets of the optional metadata (high four); how many PSDU octets are
 * chosen (0..16); the value of the others; the chosen octets; the metadata. Returns the length of the command.
 */
static inline size_t fuzz_transmit(fuzz_in_t *in, uint8_t *out)
{
    uint8_t psdu[130], more[15];
    const uint8_t len = fuzz_u8(in) % (sizeof psdu + 1u), tid = fuzz_u8(in) & 15u;
    const uint8_t mixed = fuzz_u8(in), chosen = fuzz_u8(in) % 17u;
    memset(psdu, fuzz_u8(in), sizeof psdu);
    fuzz_bytes(in, psdu, chosen);
    fuzz_bytes(in, more, mixed >> 4);
    spinel_writer_t w;
    spinel_writer_init(&w, out, FUZZ_COMMAND_MAX);
    spinel_put_u8(&w, SPINEL_HEADER_FLAG | tid);
    spinel_put_uint(&w, SPINEL_CMD_PROP_VALUE_SET);
    spinel_put_uint(&w, SPINEL_PROP_STREAM_RAW);
    spinel_put_data_len(&w, psdu, len);
    spinel_put_u8(&w, (uint8_t)(ZB_CHANNEL_MIN + (mixed & 15u)));
    spinel_put_data(&w, more, mixed >> 4);
    FUZZ_CHECK(w.ok);
    return w.len;
}

/**
 * A change of a source-match table with 0 to 129 addresses in a row. Takes: kind (bit 0: extended), operation (bits
 * 1 and 2) and distance of the addresses (bits 3 to 5; 0: all the same); number; first address, low octet.
 */
static inline size_t fuzz_match_command(fuzz_in_t *in, uint8_t *out)
{
    const uint8_t how = fuzz_u8(in), n = fuzz_u8(in) % 130u, first = fuzz_u8(in);
    static const uint32_t cmds[4] = {SPINEL_CMD_PROP_VALUE_SET, SPINEL_CMD_PROP_VALUE_INSERT,
                                     SPINEL_CMD_PROP_VALUE_REMOVE, SPINEL_CMD_PROP_VALUE_INSERT};
    spinel_writer_t w;
    spinel_writer_init(&w, out, FUZZ_COMMAND_MAX);
    spinel_put_u8(&w, SPINEL_HEADER_FLAG | 1u);
    spinel_put_uint(&w, cmds[how >> 1 & 3u]);
    spinel_put_uint(&w, how & 1u ? SPINEL_PROP_MAC_SRC_MATCH_EXT : SPINEL_PROP_MAC_SRC_MATCH_SHORT);
    for (unsigned i = 0; i < n; i++) {
        const unsigned address = first + i * (how >> 3 & 7u);
        if (how & 1u)
            spinel_put_eui64(&w, address);
        else
            spinel_put_u16(&w, (uint16_t)address);
    }
    FUZZ_CHECK(w.ok);
    return w.len;
}

/* ---- source-match tables as sets, after the rules of rcp_radio.h and zb_srcmatch.h --------------------------- */

typedef struct {
    size_t count;
    uint64_t addr[RCP_SRC_MATCH_MAX];
} match_model_t;

static inline bool match_model_has(const match_model_t *m, uint64_t x)
{
    for (size_t i = 0; i < m->count; i++)
        if (m->addr[i] == x)
            return true;
    return false;
}

/** Address i of the list that is there. */
static inline uint64_t match_listed(const uint16_t *shorts, const uint64_t *exts, size_t i)
{
    if (shorts)
        return shorts[i];
    FUZZ_CHECK(exts);
    return exts[i];
}

/** What the update has to return. shorts or exts is the list, the other one NULL. */
static inline rcp_err_t match_model_update(match_model_t *m, rcp_src_match_op_t op, const uint16_t *shorts,
                                           const uint64_t *exts, size_t n)
{
    match_model_t new = *m;
    if (op == RCP_SRC_MATCH_REPLACE)
        new.count = 0;
    for (size_t i = 0; i < n; i++) {
        if (op == RCP_SRC_MATCH_REMOVE) {
            if (!match_model_has(m, match_listed(shorts, exts, i)))
                return RCP_ERR_NOT_FOUND;
            for (size_t k = 0; k < new.count; k++)
                if (new.addr[k] == match_listed(shorts, exts, i))
                    new.addr[k] = new.addr[--new.count];
        } else if (!match_model_has(&new, match_listed(shorts, exts, i))) {
            if (new.count == RCP_SRC_MATCH_MAX)
                return RCP_ERR_NO_MEM;
            new.addr[new.count++] = match_listed(shorts, exts, i);
        }
    }
    *m = new;
    return RCP_OK;
}

#endif /* ZB_FUZZ_HOST_H */
