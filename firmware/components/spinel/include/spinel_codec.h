// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * spinel_codec.h - bounds-checked cursors for Spinel values.
 *
 * Errors are sticky: after the first failure ok is false, writes do nothing and reads return 0,
 * so a sequence of calls needs one check at the end. No allocation; buffers are the caller's.
 * Packed uint: 7 bits per octet, least significant group first, top bit = more follows. Used
 * range 0..2097151 (3 octets); 0xB0 is B0 01, 0x1303 is 83 26.
 */
#ifndef SPINEL_CODEC_H
#define SPINEL_CODEC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SPINEL_PACKED_UINT_MAX 2097151u

typedef struct {
    uint8_t *buf;
    size_t cap;
    size_t len; /**< Octets written so far. */
    bool ok;
} spinel_writer_t;

void spinel_writer_init(spinel_writer_t *w, uint8_t *buf, size_t cap);
void spinel_put_bool(spinel_writer_t *w, bool v); /**< One octet, 0 or 1. */
void spinel_put_u8(spinel_writer_t *w, uint8_t v);
void spinel_put_i8(spinel_writer_t *w, int8_t v);
void spinel_put_u16(spinel_writer_t *w, uint16_t v);
void spinel_put_u32(spinel_writer_t *w, uint32_t v);
void spinel_put_u64(spinel_writer_t *w, uint64_t v);
void spinel_put_uint(spinel_writer_t *w, uint32_t v);  /**< Packed; error above the maximum. */
void spinel_put_eui64(spinel_writer_t *w, uint64_t v); /**< Most significant octet first. */
void spinel_put_data(spinel_writer_t *w, const uint8_t *data, size_t n); /**< No length. */
void spinel_put_data_len(spinel_writer_t *w, const uint8_t *data, size_t n); /**< u16 + data. */
void spinel_put_utf8(spinel_writer_t *w, const char *s); /**< Including the NUL. */

/** Begin a u16-length-prefixed struct; pass the returned mark to spinel_struct_close, which
 *  fills in the length. May nest. */
size_t spinel_struct_open(spinel_writer_t *w);
void spinel_struct_close(spinel_writer_t *w, size_t mark);

typedef struct {
    const uint8_t *buf;
    size_t len;
    size_t pos;
    bool ok;
} spinel_reader_t;

void spinel_reader_init(spinel_reader_t *r, const uint8_t *buf, size_t len);
size_t spinel_remaining(const spinel_reader_t *r); /**< 0 after an error. */
bool spinel_get_bool(spinel_reader_t *r);          /**< Any non-zero octet is true. */
uint8_t spinel_get_u8(spinel_reader_t *r);
int8_t spinel_get_i8(spinel_reader_t *r);
uint16_t spinel_get_u16(spinel_reader_t *r);
uint32_t spinel_get_u32(spinel_reader_t *r);
uint64_t spinel_get_u64(spinel_reader_t *r);
uint32_t spinel_get_uint(spinel_reader_t *r);  /**< Packed; error if longer than 3 octets. */
uint64_t spinel_get_eui64(spinel_reader_t *r); /**< Most significant octet first. */
/** u16 length + data: returns a pointer into the buffer and *n, or NULL with *n = 0. */
const uint8_t *spinel_get_data_len(spinel_reader_t *r, size_t *n);

#endif /* SPINEL_CODEC_H */
