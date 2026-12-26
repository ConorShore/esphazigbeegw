// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * spinel_hdlc.h - HDLC-lite framing (RFC 1662 style) as used by Spinel over UART or TCP.
 *
 *   wire frame = 0x7E, escaped(payload, FCS low, FCS high), 0x7E
 *   FCS   = CRC-16/X.25 over the unescaped payload (zb_crc16_update, init and final XOR 0xFFFF)
 *   escape: 0x7E 0x7D 0x11 0x13 0xF8 are sent as 0x7D, octet ^ 0x20. The FCS is escaped too.
 *
 * Both directions work on caller-owned buffers. Nothing here allocates or blocks.
 */
#ifndef SPINEL_HDLC_H
#define SPINEL_HDLC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define HDLC_FLAG 0x7Eu
#define HDLC_ESCAPE 0x7Du
#define HDLC_XON 0x11u
#define HDLC_XOFF 0x13u
#define HDLC_SPECIAL 0xF8u
#define HDLC_XOR 0x20u
#define HDLC_FCS_INIT 0xFFFFu
#define HDLC_FCS_GOOD 0xF0B8u

/** Worst-case encoded size of an n-octet payload. */
#define HDLC_ENCODED_MAX(n) (2u * (n) + 6u)

/**
 * Encode one frame with a flag at both ends.
 * @return encoded length, or 0 if cap is too small (then dst content is undefined)
 */
size_t hdlc_encode(uint8_t *dst, size_t cap, const uint8_t *payload, size_t len);

typedef enum {
    HDLC_NONE = 0,   /**< Nothing complete yet. */
    HDLC_FRAME,      /**< buf[0..frame_len-1] is a payload with a good FCS (FCS removed). */
    HDLC_ERR_FCS,    /**< Frame of at least 3 octets with a bad FCS; dropped. */
    HDLC_ERR_SHORT,  /**< 1 or 2 octets between flags; dropped. */
    HDLC_ERR_ABORT,  /**< Escape followed by a flag; dropped. */
    HDLC_ERR_TOO_LONG /**< Payload + FCS exceeded cap; reported at the closing flag. */
} hdlc_result_t;

/** Decoder state. buf is caller-owned and holds payload + 2 FCS octets. */
typedef struct {
    uint8_t *buf;
    size_t cap;
    size_t len;       /**< Private. */
    size_t frame_len; /**< Valid after HDLC_FRAME, until the next push. */
    uint16_t fcs;     /**< Private. */
    bool synced;      /**< Private: a flag has been seen since init or the last drop. */
    bool escaped;     /**< Private. */
    bool overflow;    /**< Private. */
} hdlc_decoder_t;

/** @param cap size of buf; frames with payload + 2 > cap are dropped */
void hdlc_decoder_init(hdlc_decoder_t *d, uint8_t *buf, size_t cap);

/**
 * Feed one octet. O(1), no calls out, so it may run in an ISR (put it in IRAM if so). One
 * context at a time per decoder. Rules:
 *   - octets before the first flag are ignored
 *   - a flag both ends a frame and starts the next; empty frames (7E 7E) give HDLC_NONE
 *   - unescaped 0x11 and 0x13 are DROPPED everywhere, even between 0x7D and the octet it
 *     escapes: a tty driver with XON/XOFF may insert them at any point
 *   - an unescaped 0xF8 is accepted as data; any octet may follow an escape
 */
hdlc_result_t hdlc_decoder_push(hdlc_decoder_t *d, uint8_t octet);

#endif /* SPINEL_HDLC_H */
