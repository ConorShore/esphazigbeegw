// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * The two codecs under the Spinel link, with buffers of exact size: HDLC framing and Spinel values. The decoder's
 * buffer is part of a larger struct in the product, where the address sanitizer cannot see an overrun; here it can.
 *
 * Input: a mode octet, a capacity octet, then the data.
 *   mode 0: octets into the decoder, compared with a second decoder that works on whole frames
 *   mode 1: encode the data, decode it again
 *   mode 2: operations on a Spinel reader; every value read is written again and must give the same octets
 */
#include "fuzz.h"
#include "spinel_codec.h"
#include "spinel_hdlc.h"

static uint16_t crc_bits(const uint8_t *p, size_t n)
{
    uint16_t crc = 0xFFFF;
    for (size_t i = 0; i < n; i++)
        for (int k = 0; k < 8; k++) {
            const unsigned bit = (crc ^ (unsigned)(p[i] >> k)) & 1u;
            crc = (uint16_t)((crc >> 1) ^ (bit ? 0x8408u : 0u));
        }
    return crc;
}

/* What lies between two flags, raw. Written from the rules in spinel_hdlc.h. */
static hdlc_result_t whole_frame(const uint8_t *raw, size_t n, size_t cap, uint8_t *out, size_t *len)
{
    bool escaped = false;
    size_t at = 0;
    for (size_t i = 0; i < n; i++) {
        if (raw[i] == HDLC_XON || raw[i] == HDLC_XOFF)
            continue;
        if (!escaped && raw[i] == HDLC_ESCAPE) {
            escaped = true;
            continue;
        }
        out[at++] = escaped ? raw[i] ^ HDLC_XOR : raw[i];
        escaped = false;
    }
    *len = at >= 2 ? at - 2 : 0;
    if (at > cap)
        return HDLC_ERR_TOO_LONG;
    if (escaped)
        return HDLC_ERR_ABORT;
    if (at < 3)
        return at ? HDLC_ERR_SHORT : HDLC_NONE;
    return crc_bits(out, at) == 0xF0B8 ? HDLC_FRAME : HDLC_ERR_FCS;
}

static void decode(const uint8_t *data, size_t size, size_t cap)
{
    uint8_t *buf = fuzz_alloc(cap), *want = fuzz_alloc(size);
    hdlc_decoder_t d;
    hdlc_decoder_init(&d, buf, cap);
    size_t start = 0;
    bool synced = false;
    for (size_t i = 0; i < size; i++) {
        const hdlc_result_t got = hdlc_decoder_push(&d, data[i]);
        hdlc_result_t expected = HDLC_NONE;
        size_t len = 0;
        if (data[i] == HDLC_FLAG) {
            if (synced)
                expected = whole_frame(data + start, i - start, cap, want, &len);
            synced = true;
            start = i + 1;
        }
        FUZZ_CHECK(got == expected);
        if (got == HDLC_FRAME)
            FUZZ_CHECK(d.frame_len == len && d.frame_len + 2 <= cap && memcmp(buf, want, len) == 0);
    }
    free(buf);
    free(want);
}

static void round_trip(const uint8_t *data, size_t size, size_t cap)
{
    const size_t max = HDLC_ENCODED_MAX(size);
    uint8_t *wire = fuzz_alloc(max), *small = fuzz_alloc(cap), *buf = fuzz_alloc(size + 2);
    const size_t n = hdlc_encode(wire, max, data, size);
    FUZZ_CHECK(n >= size + 4 && n <= max);
    const size_t m = hdlc_encode(small, cap, data, size);
    FUZZ_CHECK(m == (cap >= n ? n : 0) && (m == 0 || memcmp(small, wire, m) == 0));
    hdlc_decoder_t d;
    hdlc_decoder_init(&d, buf, size + 2);
    for (size_t i = 0; i < n; i++) {
        const hdlc_result_t got = hdlc_decoder_push(&d, wire[i]);
        const hdlc_result_t end = size ? HDLC_FRAME : HDLC_ERR_SHORT; /* no payload is no frame */
        FUZZ_CHECK(got == (i + 1 == n ? end : HDLC_NONE));
    }
    FUZZ_CHECK(size == 0 || (d.frame_len == size && memcmp(buf, data, size) == 0));
    free(wire);
    free(small);
    free(buf);
}

static void values(fuzz_in_t in, size_t cap)
{
    const size_t count = fuzz_u8(&in) % 32u;
    uint8_t ops[32];
    fuzz_bytes(&in, ops, count);
    const size_t size = in.left;
    uint8_t *exact = fuzz_alloc(size), *again = fuzz_alloc(size), *small = fuzz_alloc(cap);
    if (size)
        memcpy(exact, in.p, size);
    spinel_reader_t r;
    spinel_writer_t w, s;
    spinel_reader_init(&r, exact, size);
    spinel_writer_init(&w, again, size);
    spinel_writer_init(&s, small, cap);
    for (size_t i = 0; i < count; i++) {
        const size_t before = r.pos;
        bool canonical = true;
        spinel_writer_t *const both[2] = {&w, &s};
        const uint8_t op = ops[i] % 9u;
        uint64_t v = 0;
        size_t n = 0;
        const uint8_t *p = NULL;
        switch (op) {
        case 0: v = spinel_get_bool(&r); break;
        case 1: v = spinel_get_u8(&r); break;
        case 2: v = (uint8_t)spinel_get_i8(&r); break;
        case 3: v = spinel_get_u16(&r); break;
        case 4: v = spinel_get_u32(&r); break;
        case 5: v = spinel_get_u64(&r); break;
        case 6: v = spinel_get_uint(&r); break;
        case 7: v = spinel_get_eui64(&r); break;
        default: p = spinel_get_data_len(&r, &n); break;
        }
        FUZZ_CHECK(r.pos <= size && spinel_remaining(&r) == (r.ok ? size - r.pos : 0));
        if (!r.ok) {
            FUZZ_CHECK(v == 0 && p == NULL && n == 0);
            break;
        }
        for (int k = 0; k < 2; k++) {
            switch (op) {
            case 0: spinel_put_bool(both[k], v); break;
            case 1: spinel_put_u8(both[k], (uint8_t)v); break;
            case 2: spinel_put_i8(both[k], (int8_t)(uint8_t)v); break;
            case 3: spinel_put_u16(both[k], (uint16_t)v); break;
            case 4: spinel_put_u32(both[k], (uint32_t)v); break;
            case 5: spinel_put_u64(both[k], v); break;
            case 6: spinel_put_uint(both[k], (uint32_t)v); break;
            case 7: spinel_put_eui64(both[k], v); break;
            default: spinel_put_data_len(both[k], p, n); break;
            }
        }
        /* "true" has 255 encodings and packed integers may be padded; all others have one. */
        if (op == 0)
            canonical = exact[before] <= 1;
        else if (op == 6)
            canonical = r.pos - before == 1 || exact[r.pos - 1] != 0;
        FUZZ_CHECK(w.ok && w.len <= r.pos && s.len <= cap);
        const size_t written = r.pos - before;
        if (canonical)
            FUZZ_CHECK(w.len >= written && memcmp(again + w.len - written, exact + before, written) == 0);
    }
    free(exact);
    free(again);
    free(small);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    fuzz_in_t in = {data, size};
    const uint8_t mode = fuzz_u8(&in);
    const size_t cap = fuzz_u8(&in);
    switch (mode % 3u) {
    case 0: decode(in.p, in.left, cap); break;
    case 1: round_trip(in.p, in.left, cap); break;
    default: values(in, cap); break;
    }
    return 0;
}
