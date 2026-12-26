// SPDX-License-Identifier: AGPL-3.0-or-later
/* Bounds-checked cursors for Spinel values. Contract: spinel_codec.h. */
#include "spinel_codec.h"

#include <string.h>

/* ---- writer ----------------------------------------------------------------------------- */

void spinel_writer_init(spinel_writer_t *w, uint8_t *buf, size_t cap)
{
    *w = (spinel_writer_t){.buf = buf, .cap = cap, .ok = true};
}

/* Room for n octets, or NULL and a sticky error. */
static uint8_t *reserve(spinel_writer_t *w, size_t n)
{
    if (!w->ok || w->cap - w->len < n) {
        w->ok = false;
        return NULL;
    }
    uint8_t *p = w->buf + w->len;
    w->len += n;
    return p;
}

static void put_le(spinel_writer_t *w, uint64_t v, size_t n)
{
    uint8_t *p = reserve(w, n);
    for (size_t i = 0; p && i < n; i++)
        p[i] = (uint8_t)(v >> (8u * i));
}

void spinel_put_bool(spinel_writer_t *w, bool v) { put_le(w, v ? 1u : 0u, 1); }
void spinel_put_u8(spinel_writer_t *w, uint8_t v) { put_le(w, v, 1); }
void spinel_put_i8(spinel_writer_t *w, int8_t v) { put_le(w, (uint8_t)v, 1); }
void spinel_put_u16(spinel_writer_t *w, uint16_t v) { put_le(w, v, 2); }
void spinel_put_u32(spinel_writer_t *w, uint32_t v) { put_le(w, v, 4); }
void spinel_put_u64(spinel_writer_t *w, uint64_t v) { put_le(w, v, 8); }

void spinel_put_uint(spinel_writer_t *w, uint32_t v)
{
    if (v > SPINEL_PACKED_UINT_MAX) {
        w->ok = false;
        return;
    }
    while (v >= 0x80u) {
        spinel_put_u8(w, (uint8_t)(v | 0x80u));
        v >>= 7;
    }
    spinel_put_u8(w, (uint8_t)v);
}

void spinel_put_eui64(spinel_writer_t *w, uint64_t v)
{
    uint8_t *p = reserve(w, 8);
    for (size_t i = 0; p && i < 8; i++)
        p[i] = (uint8_t)(v >> (56u - 8u * i));
}

void spinel_put_data(spinel_writer_t *w, const uint8_t *data, size_t n)
{
    uint8_t *p = reserve(w, n);
    if (p && n)
        memcpy(p, data, n);
}

void spinel_put_data_len(spinel_writer_t *w, const uint8_t *data, size_t n)
{
    if (n > 0xFFFFu) {
        w->ok = false;
        return;
    }
    spinel_put_u16(w, (uint16_t)n);
    spinel_put_data(w, data, n);
}

void spinel_put_utf8(spinel_writer_t *w, const char *s)
{
    spinel_put_data(w, (const uint8_t *)s, strlen(s) + 1u);
}

size_t spinel_struct_open(spinel_writer_t *w)
{
    spinel_put_u16(w, 0);
    return w->len;
}

void spinel_struct_close(spinel_writer_t *w, size_t mark)
{
    if (!w->ok)
        return;
    const size_t n = w->len - mark;
    if (n > 0xFFFFu) {
        w->ok = false;
        return;
    }
    w->buf[mark - 2u] = (uint8_t)n;
    w->buf[mark - 1u] = (uint8_t)(n >> 8);
}

/* ---- reader ----------------------------------------------------------------------------- */

void spinel_reader_init(spinel_reader_t *r, const uint8_t *buf, size_t len)
{
    *r = (spinel_reader_t){.buf = buf, .len = len, .ok = true};
}

size_t spinel_remaining(const spinel_reader_t *r) { return r->ok ? r->len - r->pos : 0; }

/* The next n octets, or NULL and a sticky error. */
static const uint8_t *take(spinel_reader_t *r, size_t n)
{
    if (!r->ok || r->len - r->pos < n) {
        r->ok = false;
        return NULL;
    }
    const uint8_t *p = r->buf + r->pos;
    r->pos += n;
    return p;
}

static uint64_t get_le(spinel_reader_t *r, size_t n)
{
    const uint8_t *p = take(r, n);
    uint64_t v = 0;
    for (size_t i = n; p && i-- > 0;)
        v = (v << 8) | p[i];
    return v;
}

bool spinel_get_bool(spinel_reader_t *r) { return get_le(r, 1) != 0; }
uint8_t spinel_get_u8(spinel_reader_t *r) { return (uint8_t)get_le(r, 1); }
int8_t spinel_get_i8(spinel_reader_t *r) { return (int8_t)(uint8_t)get_le(r, 1); }
uint16_t spinel_get_u16(spinel_reader_t *r) { return (uint16_t)get_le(r, 2); }
uint32_t spinel_get_u32(spinel_reader_t *r) { return (uint32_t)get_le(r, 4); }
uint64_t spinel_get_u64(spinel_reader_t *r) { return get_le(r, 8); }

uint32_t spinel_get_uint(spinel_reader_t *r)
{
    uint32_t v = 0;
    for (unsigned shift = 0; shift < 21u; shift += 7u) {
        const uint8_t *p = take(r, 1);
        if (!p)
            return 0;
        v |= (uint32_t)(*p & 0x7Fu) << shift;
        if (!(*p & 0x80u))
            return v;
    }
    r->ok = false;
    return 0;
}

uint64_t spinel_get_eui64(spinel_reader_t *r)
{
    const uint8_t *p = take(r, 8);
    uint64_t v = 0;
    for (size_t i = 0; p && i < 8; i++)
        v = (v << 8) | p[i];
    return v;
}

const uint8_t *spinel_get_data_len(spinel_reader_t *r, size_t *n)
{
    const size_t len = spinel_get_u16(r);
    const uint8_t *p = take(r, len);
    *n = p ? len : 0;
    return p;
}
