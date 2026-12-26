// SPDX-License-Identifier: AGPL-3.0-or-later
/* HDLC-lite framing. Contract: spinel_hdlc.h. */
#include "spinel_hdlc.h"

#include "zb_phy.h"

static bool must_escape(uint8_t b)
{
    return b == HDLC_FLAG || b == HDLC_ESCAPE || b == HDLC_XON || b == HDLC_XOFF ||
           b == HDLC_SPECIAL;
}

/* Append one octet, escaped if necessary. Returns the new length, or 0 if it does not fit (a
 * frame always starts with a flag, so 0 is never a valid position here). */
static size_t put(uint8_t *dst, size_t cap, size_t pos, uint8_t b)
{
    const bool esc = must_escape(b);
    if (pos == 0 || cap - pos < (esc ? 2u : 1u))
        return 0;
    if (esc) {
        dst[pos++] = HDLC_ESCAPE;
        b ^= HDLC_XOR;
    }
    dst[pos++] = b;
    return pos;
}

size_t hdlc_encode(uint8_t *dst, size_t cap, const uint8_t *payload, size_t len)
{
    if (cap == 0)
        return 0;
    dst[0] = HDLC_FLAG;
    size_t pos = 1;
    uint16_t fcs = HDLC_FCS_INIT;
    for (size_t i = 0; i < len && pos != 0; i++) {
        fcs = zb_crc16_update(fcs, payload[i]);
        pos = put(dst, cap, pos, payload[i]);
    }
    fcs ^= 0xFFFFu;
    pos = put(dst, cap, pos, (uint8_t)fcs);
    pos = put(dst, cap, pos, (uint8_t)(fcs >> 8));
    if (pos == 0 || pos >= cap)
        return 0;
    dst[pos++] = HDLC_FLAG;
    return pos;
}

static void begin_frame(hdlc_decoder_t *d)
{
    d->len = 0;
    d->fcs = HDLC_FCS_INIT;
    d->escaped = false;
    d->overflow = false;
}

void hdlc_decoder_init(hdlc_decoder_t *d, uint8_t *buf, size_t cap)
{
    *d = (hdlc_decoder_t){.buf = buf, .cap = cap, .fcs = HDLC_FCS_INIT};
}

hdlc_result_t hdlc_decoder_push(hdlc_decoder_t *d, uint8_t octet)
{
    if (octet == HDLC_XON || octet == HDLC_XOFF)
        return HDLC_NONE;

    if (octet == HDLC_FLAG) {
        hdlc_result_t res = HDLC_NONE;
        if (d->synced) {
            if (d->overflow) {
                res = HDLC_ERR_TOO_LONG;
            } else if (d->escaped) {
                res = HDLC_ERR_ABORT;
            } else if (d->len >= 3u) {
                res = d->fcs == HDLC_FCS_GOOD ? HDLC_FRAME : HDLC_ERR_FCS;
                d->frame_len = d->len - 2u;
            } else if (d->len > 0) {
                res = HDLC_ERR_SHORT;
            }
        }
        d->synced = true;
        begin_frame(d);
        return res;
    }

    if (!d->synced)
        return HDLC_NONE;
    if (d->escaped) {
        d->escaped = false;
        octet ^= HDLC_XOR;
    } else if (octet == HDLC_ESCAPE) {
        d->escaped = true;
        return HDLC_NONE;
    }
    if (d->len >= d->cap) {
        d->overflow = true;
        return HDLC_NONE;
    }
    d->buf[d->len++] = octet;
    d->fcs = zb_crc16_update(d->fcs, octet);
    return HDLC_NONE;
}
