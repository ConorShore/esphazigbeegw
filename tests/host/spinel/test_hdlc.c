// SPDX-License-Identifier: AGPL-3.0-or-later
/* HDLC-lite codec: vectors, escaping, flow-control octets, error handling, split delivery. */
#include "spinel_hdlc.h"
#include "vectors.h"
#include "zbtest.h"

#define VECTORS (sizeof spinel_vectors / sizeof spinel_vectors[0])

typedef struct {
    uint8_t buf[300];
    hdlc_decoder_t d;
    unsigned count[HDLC_ERR_TOO_LONG + 1]; /* results other than NONE, by kind */
    uint8_t last[300];
    size_t last_len;
} rig_t;

static void rig_init(rig_t *r, size_t cap)
{
    memset(r, 0, sizeof *r);
    hdlc_decoder_init(&r->d, r->buf, cap);
}

static void feed(rig_t *r, const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        const hdlc_result_t res = hdlc_decoder_push(&r->d, p[i]);
        if (res != HDLC_NONE)
            r->count[res]++;
        if (res == HDLC_FRAME) {
            r->last_len = r->d.frame_len;
            memcpy(r->last, r->buf, r->last_len);
        }
    }
}

static unsigned errors(const rig_t *r)
{
    unsigned n = 0;
    for (int k = HDLC_ERR_FCS; k <= HDLC_ERR_TOO_LONG; k++)
        n += r->count[k];
    return n;
}

static void check_last(const rig_t *r, const uint8_t *payload, size_t n)
{
    CHECK_EQ(r->last_len, n);
    if (r->last_len == n)
        CHECK_MEM(r->last, payload, n);
}

TEST(encode_vectors)
{
    for (size_t v = 0; v < VECTORS; v++) {
        const spinel_vector_t *x = &spinel_vectors[v];
        uint8_t wire[200];
        CHECK_EQ(hdlc_encode(wire, sizeof wire, x->payload, x->payload_len), x->wire_len);
        CHECK_MEM(wire, x->wire, x->wire_len);
        /* exactly enough room, and every smaller buffer */
        CHECK_EQ(hdlc_encode(wire, x->wire_len, x->payload, x->payload_len), x->wire_len);
        for (size_t cap = 0; cap < x->wire_len; cap++)
            CHECK_EQ(hdlc_encode(wire, cap, x->payload, x->payload_len), 0);
    }
}

TEST(decode_vectors)
{
    rig_t r;
    rig_init(&r, sizeof r.buf);
    for (size_t v = 0; v < VECTORS; v++) {
        const spinel_vector_t *x = &spinel_vectors[v];
        feed(&r, x->wire, x->wire_len);
        CHECK_EQ(r.count[HDLC_FRAME], v + 1);
        check_last(&r, x->payload, x->payload_len);
    }
    CHECK_EQ(errors(&r), 0);
}

TEST(all_octets_round_trip)
{
    uint8_t in[256], wire[HDLC_ENCODED_MAX(256)];
    for (unsigned i = 0; i < 256; i++)
        in[i] = (uint8_t)i;
    const size_t n = hdlc_encode(wire, sizeof wire, in, sizeof in);
    CHECK(n >= 256 + 4 + 5);
    /* nothing between the flags needs a clean 8-bit line */
    for (size_t i = 1; i + 1 < n; i++)
        CHECK(wire[i] != 0x7E && wire[i] != 0x11 && wire[i] != 0x13 && wire[i] != 0xF8);
    rig_t r;
    rig_init(&r, sizeof r.buf);
    feed(&r, wire, n);
    CHECK_EQ(r.count[HDLC_FRAME], 1);
    check_last(&r, in, sizeof in);
    for (unsigned i = 0; i < 256; i++) {
        const uint8_t one = (uint8_t)i;
        const size_t m = hdlc_encode(wire, sizeof wire, &one, 1);
        feed(&r, wire, m);
        check_last(&r, &one, 1);
    }
    CHECK_EQ(r.count[HDLC_FRAME], 257);
    CHECK_EQ(errors(&r), 0);
}

TEST(worst_case_size)
{
    uint8_t in[64], wire[HDLC_ENCODED_MAX(64)];
    memset(in, 0x7E, sizeof in);
    CHECK(hdlc_encode(wire, sizeof wire, in, sizeof in) >= 2 * 64 + 4);
}

/* A tty driver with IXON/IXOFF may insert these anywhere, even inside an escape pair. */
TEST(xon_xoff_inserted_at_every_position)
{
    for (size_t v = 0; v < VECTORS; v++) {
        const spinel_vector_t *x = &spinel_vectors[v];
        for (size_t at = 0; at <= x->wire_len; at++) {
            for (int k = 0; k < 2; k++) {
                const uint8_t ctl = k ? 0x13 : 0x11;
                rig_t r;
                rig_init(&r, sizeof r.buf);
                feed(&r, x->wire, at);
                feed(&r, &ctl, 1);
                feed(&r, x->wire + at, x->wire_len - at);
                CHECK_EQ(r.count[HDLC_FRAME], 1);
                CHECK_EQ(errors(&r), 0);
                check_last(&r, x->payload, x->payload_len);
            }
        }
    }
}

TEST(shared_and_repeated_flags)
{
    rig_t r;
    rig_init(&r, sizeof r.buf);
    const spinel_vector_t *a = &spinel_vectors[0], *b = &spinel_vectors[1];
    const uint8_t flags[4] = {0x7E, 0x7E, 0x7E, 0x7E};
    feed(&r, flags, 4);
    feed(&r, a->wire, a->wire_len);
    feed(&r, b->wire + 1, b->wire_len - 1u); /* its opening flag is a's closing one */
    check_last(&r, b->payload, b->payload_len);
    feed(&r, flags, 4);
    feed(&r, a->wire, a->wire_len);
    CHECK_EQ(r.count[HDLC_FRAME], 3);
    CHECK_EQ(errors(&r), 0);
}

TEST(garbage_before_first_flag_is_ignored)
{
    rig_t r;
    rig_init(&r, 16);
    uint8_t junk[100];
    memset(junk, 0x7D, sizeof junk);
    feed(&r, junk, sizeof junk);
    feed(&r, spinel_vectors[0].wire, spinel_vectors[0].wire_len);
    CHECK_EQ(r.count[HDLC_FRAME], 1);
    CHECK_EQ(errors(&r), 0);
}

/* Each kind of damage is reported once and the next frame, sharing the flag, is decoded. */
TEST(errors_then_recovery)
{
    static const struct {
        hdlc_result_t want;
        uint8_t n;
        uint8_t wire[12];
    } bad[] = {
        {HDLC_ERR_FCS, 7, {0x7E, 0x81, 0x01, 0x03, 0x36, 0xAA, 0x7E}},
        {HDLC_ERR_FCS, 5, {0x7E, 0x01, 0x02, 0x03, 0x7E}},
        {HDLC_ERR_SHORT, 3, {0x7E, 0x81, 0x7E}},
        {HDLC_ERR_SHORT, 4, {0x7E, 0x81, 0x01, 0x7E}},
        {HDLC_ERR_SHORT, 4, {0x7E, 0x00, 0x00, 0x7E}}, /* FCS of nothing */
        {HDLC_ERR_ABORT, 6, {0x7E, 0x81, 0x01, 0x02, 0x7D, 0x7E}},
        {HDLC_ERR_ABORT, 3, {0x7E, 0x7D, 0x7E}},
        {HDLC_ERR_TOO_LONG, 12, {0x7E, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 0x7E}},
    };
    const spinel_vector_t *ok = &spinel_vectors[0];
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        rig_t r;
        rig_init(&r, 9);
        feed(&r, bad[i].wire, bad[i].n);
        CHECK_EQ(r.count[bad[i].want], 1);
        CHECK_EQ(errors(&r), 1);
        CHECK_EQ(r.count[HDLC_FRAME], 0);
        feed(&r, ok->wire + 1, ok->wire_len - 1u);
        CHECK_EQ(r.count[HDLC_FRAME], 1);
        CHECK_EQ(errors(&r), 1);
        check_last(&r, ok->payload, ok->payload_len);
    }
}

TEST(size_limit_is_exact)
{
    uint8_t in[20], wire[60];
    memset(in, 0x55, sizeof in);
    rig_t r;
    rig_init(&r, 22);
    feed(&r, wire, hdlc_encode(wire, sizeof wire, in, 20));
    CHECK_EQ(r.count[HDLC_FRAME], 1);
    rig_init(&r, 21);
    feed(&r, wire, hdlc_encode(wire, sizeof wire, in, 20));
    CHECK_EQ(r.count[HDLC_ERR_TOO_LONG], 1);
    CHECK_EQ(errors(&r), 1);
}

TEST(every_single_bit_error_is_caught)
{
    const spinel_vector_t *x = &spinel_vectors[13]; /* tx_zoh, no escapes */
    CHECK_EQ(x->wire_len, x->payload_len + 4);
    for (unsigned bit = 8; bit < 8u * (x->wire_len - 1u); bit++) {
        uint8_t w[80];
        memcpy(w, x->wire, x->wire_len);
        w[bit / 8] ^= (uint8_t)(1u << (bit % 8));
        rig_t r;
        rig_init(&r, sizeof r.buf);
        feed(&r, w, x->wire_len);
        CHECK_EQ(r.count[HDLC_FRAME], 0);
        feed(&r, x->wire, x->wire_len);
        CHECK_EQ(r.count[HDLC_FRAME], 1);
    }
}

TEST(unescaped_f8_is_data_and_any_octet_may_be_escaped)
{
    /* payload F8 41, FCS computed by the encoder, then written without/with needless escapes */
    const uint8_t payload[2] = {0xF8, 0x41};
    uint8_t enc[20];
    const size_t n = hdlc_encode(enc, sizeof enc, payload, 2);
    CHECK_EQ(enc[1], 0x7D);
    CHECK_EQ(enc[2], 0xD8);
    uint8_t alt[24] = {0x7E, 0xF8, 0x7D, 0x61};
    memcpy(alt + 4, enc + 4, n - 4);
    rig_t r;
    rig_init(&r, sizeof r.buf);
    feed(&r, alt, n);
    CHECK_EQ(r.count[HDLC_FRAME], 1);
    check_last(&r, payload, 2);
}

TEST(random_frames_round_trip)
{
    uint32_t seed = 7;
    rig_t r;
    rig_init(&r, sizeof r.buf);
    for (unsigned k = 0; k < 2000; k++) {
        uint8_t in[200], wire[HDLC_ENCODED_MAX(200)];
        const size_t n = 1 + zbtest_rand(&seed) % sizeof in;
        for (size_t i = 0; i < n; i++)
            in[i] = (uint8_t)zbtest_rand(&seed);
        feed(&r, wire, hdlc_encode(wire, sizeof wire, in, n));
        CHECK_EQ(r.count[HDLC_FRAME], k + 1);
        check_last(&r, in, n);
    }
}

ZBTEST_MAIN()
