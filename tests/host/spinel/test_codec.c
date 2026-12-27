// SPDX-License-Identifier: AGPL-3.0-or-later
/* Spinel value cursors: encodings, bounds, sticky errors. */
#include "spinel_codec.h"
#include "zbtest.h"

TEST(packed_uint_boundaries)
{
    static const struct {
        uint32_t v;
        uint8_t n;
        uint8_t enc[3];
    } t[] = {
        {0, 1, {0x00}},
        {1, 1, {0x01}},
        {112, 1, {0x70}},
        {127, 1, {0x7F}},
        {128, 2, {0x80, 0x01}},
        {0xB0, 2, {0xB0, 0x01}},
        {0xB1, 2, {0xB1, 0x01}},
        {513, 2, {0x81, 0x04}},
        {0x1303, 2, {0x83, 0x26}},
        {0x1304, 2, {0x84, 0x26}},
        {0x1305, 2, {0x85, 0x26}},
        {0x3CF0, 2, {0xF0, 0x79}},
        {16383, 2, {0xFF, 0x7F}},
        {16384, 3, {0x80, 0x80, 0x01}},
        {2097151, 3, {0xFF, 0xFF, 0x7F}},
    };
    for (size_t i = 0; i < sizeof t / sizeof t[0]; i++) {
        uint8_t buf[4];
        spinel_writer_t w;
        spinel_writer_init(&w, buf, sizeof buf);
        spinel_put_uint(&w, t[i].v);
        CHECK(w.ok);
        CHECK_EQ(w.len, t[i].n);
        CHECK_MEM(buf, t[i].enc, t[i].n);
        spinel_reader_t r;
        spinel_reader_init(&r, buf, w.len);
        CHECK_EQ(spinel_get_uint(&r), t[i].v);
        CHECK(r.ok);
        CHECK_EQ(spinel_remaining(&r), 0);
        for (size_t cut = 0; cut < t[i].n; cut++) {
            spinel_reader_init(&r, buf, cut);
            CHECK_EQ(spinel_get_uint(&r), 0);
            CHECK(!r.ok);
            uint8_t small[4];
            spinel_writer_init(&w, small, cut);
            spinel_put_uint(&w, t[i].v);
            CHECK(!w.ok);
        }
    }
    uint8_t buf[8];
    spinel_writer_t w;
    spinel_writer_init(&w, buf, sizeof buf);
    spinel_put_uint(&w, 2097152);
    CHECK(!w.ok);
    CHECK_EQ(w.len, 0);
    const uint8_t four[4] = {0x80, 0x80, 0x80, 0x01};
    spinel_reader_t r;
    spinel_reader_init(&r, four, 4);
    CHECK_EQ(spinel_get_uint(&r), 0);
    CHECK(!r.ok);
}

TEST(fixed_types_byte_exact)
{
    static const uint8_t want[] = {
        0x01, 0x00, 0xAB, 0xC4, 0x34, 0x12, 0x78, 0x56, 0x34, 0x12,
        0x08, 0x07, 0x06, 0x05, 0x04, 0x03, 0x02, 0x01,
        0x00, 0x12, 0x4B, 0x00, 0x01, 0x02, 0x03, 0x04, /* EUI-64, big endian */
        0x03, 0x00, 'a', 'b', 'c', 'x', 'y', 'O', 'K', 0x00,
    };
    uint8_t buf[sizeof want];
    spinel_writer_t w;
    spinel_writer_init(&w, buf, sizeof buf);
    spinel_put_bool(&w, true);
    spinel_put_bool(&w, false);
    spinel_put_u8(&w, 0xAB);
    spinel_put_i8(&w, -60);
    spinel_put_u16(&w, 0x1234);
    spinel_put_u32(&w, 0x12345678);
    spinel_put_u64(&w, 0x0102030405060708u);
    spinel_put_eui64(&w, 0x00124B0001020304u);
    spinel_put_data_len(&w, (const uint8_t *)"abc", 3);
    spinel_put_data(&w, (const uint8_t *)"xy", 2);
    spinel_put_utf8(&w, "OK");
    CHECK(w.ok);
    CHECK_EQ(w.len, sizeof want);
    CHECK_MEM(buf, want, sizeof want);

    spinel_reader_t r;
    size_t n = 9;
    spinel_reader_init(&r, buf, sizeof buf);
    CHECK_EQ(spinel_get_bool(&r), true);
    CHECK_EQ(spinel_get_bool(&r), false);
    CHECK_EQ(spinel_get_u8(&r), 0xAB);
    CHECK_EQ(spinel_get_i8(&r), -60);
    CHECK_EQ(spinel_get_u16(&r), 0x1234);
    CHECK_EQ(spinel_get_u32(&r), 0x12345678);
    CHECK(spinel_get_u64(&r) == 0x0102030405060708u);
    CHECK(spinel_get_eui64(&r) == 0x00124B0001020304u);
    CHECK(spinel_get_data_len(&r, &n) == buf + 28);
    CHECK_EQ(n, 3);
    CHECK_EQ(spinel_remaining(&r), 5);
    CHECK(r.ok);
}

TEST(any_nonzero_octet_is_true)
{
    const uint8_t b[3] = {0x00, 0x02, 0xFF};
    spinel_reader_t r;
    spinel_reader_init(&r, b, 3);
    CHECK(!spinel_get_bool(&r));
    CHECK(spinel_get_bool(&r));
    CHECK(spinel_get_bool(&r));
}

/* Every fixed-size reader and writer at every shorter length. */
TEST(truncation_everywhere)
{
    static const uint8_t size[] = {1, 1, 1, 2, 4, 8, 8};
    uint8_t ones[8];
    memset(ones, 0xFF, sizeof ones);
    for (unsigned kind = 0; kind < sizeof size; kind++) {
        for (size_t len = 0; len <= size[kind]; len++) {
            uint8_t *mem = malloc(len ? len : 1); /* exact size: ASan sees any overrun */
            if (!mem)
                abort();
            memset(mem, 0xFF, len ? len : 1);
            spinel_reader_t r;
            spinel_reader_init(&r, mem, len);
            uint64_t v = 0;
            switch (kind) {
            case 0: v = spinel_get_bool(&r); break;
            case 1: v = spinel_get_u8(&r); break;
            case 2: v = (uint64_t)spinel_get_i8(&r); break;
            case 3: v = spinel_get_u16(&r); break;
            case 4: v = spinel_get_u32(&r); break;
            case 5: v = spinel_get_u64(&r); break;
            default: v = spinel_get_eui64(&r); break;
            }
            CHECK_EQ(r.ok, len == size[kind]);
            CHECK_EQ(v != 0, len == size[kind]);
            CHECK_EQ(spinel_remaining(&r), 0);
            if (len < size[kind]) {
                CHECK_EQ(spinel_get_u8(&r), 0); /* sticky, even if an octet is left */
                CHECK(!r.ok);
            }

            spinel_writer_t w;
            spinel_writer_init(&w, mem, len);
            switch (kind) {
            case 0: spinel_put_bool(&w, true); break;
            case 1: spinel_put_u8(&w, 1); break;
            case 2: spinel_put_i8(&w, 1); break;
            case 3: spinel_put_u16(&w, 1); break;
            case 4: spinel_put_u32(&w, 1); break;
            case 5: spinel_put_u64(&w, 1); break;
            default: spinel_put_eui64(&w, 1); break;
            }
            CHECK_EQ(w.ok, len == size[kind]);
            CHECK_EQ(w.len, w.ok ? len : 0);
            free(mem);
        }
    }
}

TEST(data_len_truncated)
{
    const uint8_t b[5] = {0x03, 0x00, 1, 2, 3};
    for (size_t len = 0; len < 5; len++) {
        spinel_reader_t r;
        size_t n = 7;
        spinel_reader_init(&r, b, len);
        CHECK(spinel_get_data_len(&r, &n) == NULL);
        CHECK_EQ(n, 0);
        CHECK(!r.ok);
    }
    const uint8_t huge[3] = {0xFF, 0xFF, 1};
    spinel_reader_t r;
    size_t n;
    spinel_reader_init(&r, huge, 3);
    CHECK(spinel_get_data_len(&r, &n) == NULL);
    const uint8_t empty[2] = {0, 0};
    spinel_reader_init(&r, empty, 2);
    CHECK(spinel_get_data_len(&r, &n) == empty + 2);
    CHECK_EQ(n, 0);
    CHECK(r.ok);
}

TEST(structs_nest)
{
    uint8_t buf[16];
    spinel_writer_t w;
    spinel_writer_init(&w, buf, sizeof buf);
    const size_t outer = spinel_struct_open(&w);
    spinel_put_u8(&w, 0xAA);
    const size_t inner = spinel_struct_open(&w);
    spinel_put_u16(&w, 0x0102);
    spinel_struct_close(&w, inner);
    spinel_struct_close(&w, outer);
    static const uint8_t want[] = {0x05, 0x00, 0xAA, 0x02, 0x00, 0x02, 0x01};
    CHECK(w.ok);
    CHECK_EQ(w.len, sizeof want);
    CHECK_MEM(buf, want, sizeof want);
    spinel_writer_init(&w, buf, 1);
    spinel_struct_close(&w, spinel_struct_open(&w)); /* no room: must not touch buf[-2] */
    CHECK(!w.ok);
}

TEST(writer_error_is_sticky)
{
    uint8_t buf[3] = {0, 0, 0};
    spinel_writer_t w;
    spinel_writer_init(&w, buf, sizeof buf);
    spinel_put_u32(&w, 0xFFFFFFFF);
    CHECK(!w.ok);
    spinel_put_u8(&w, 0xFF);
    CHECK_EQ(w.len, 0);
    CHECK_EQ(buf[0], 0);
    CHECK_EQ(buf[2], 0);
}

ZBTEST_MAIN()
