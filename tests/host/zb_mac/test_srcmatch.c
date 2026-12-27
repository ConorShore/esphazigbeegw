// SPDX-License-Identifier: AGPL-3.0-or-later
/* Source-match tables, single-threaded and with a concurrent reader. */
#include "zb_srcmatch.h"
#include "zbtest.h"

#include <pthread.h>

static zb_srcmatch_t m;

static bool has_s(uint16_t a) { return zb_srcmatch_pending_short(&m, a); }
static bool has_e(uint64_t a) { return zb_srcmatch_pending_ext(&m, a); }

TEST(disabled_means_pending)
{
    zb_srcmatch_init(&m);
    CHECK(has_s(1) && has_e(1) && zb_srcmatch_pending_none(&m));
    zb_srcmatch_enable(&m, true);
    CHECK(!has_s(1) && !has_e(1) && !zb_srcmatch_pending_none(&m));
    zb_srcmatch_enable(&m, false);
    CHECK(has_s(1) && has_e(1) && zb_srcmatch_pending_none(&m));
}

TEST(short_table)
{
    zb_srcmatch_init(&m);
    zb_srcmatch_enable(&m, true);
    const uint16_t a[] = {0x1234, 0x5678, 0x1234, 0x0000};
    CHECK_EQ(zb_srcmatch_update_short(&m, RCP_SRC_MATCH_REPLACE, a, 4), RCP_OK);
    CHECK(has_s(0x1234) && has_s(0x5678) && has_s(0) && !has_s(0x3412));
    CHECK(!has_e(0x1234)); /* the tables are separate */
    const uint16_t b[] = {0x9999, 0x5678};
    CHECK_EQ(zb_srcmatch_update_short(&m, RCP_SRC_MATCH_ADD, b, 2), RCP_OK);
    CHECK(has_s(0x9999) && has_s(0x1234));
    /* One removal suffices, so duplicates were stored once. */
    CHECK_EQ(zb_srcmatch_update_short(&m, RCP_SRC_MATCH_REMOVE, a, 1), RCP_OK);
    CHECK(!has_s(0x1234) && has_s(0x5678));
    CHECK_EQ(zb_srcmatch_update_short(&m, RCP_SRC_MATCH_REMOVE, a, 1), RCP_ERR_NOT_FOUND);
    /* One missing entry: nothing is removed. */
    const uint16_t c[] = {0x5678, 0x1111, 0x9999};
    CHECK_EQ(zb_srcmatch_update_short(&m, RCP_SRC_MATCH_REMOVE, c, 3), RCP_ERR_NOT_FOUND);
    CHECK(has_s(0x5678) && has_s(0x9999));
    const uint16_t d[] = {0x5678, 0x5678};
    CHECK_EQ(zb_srcmatch_update_short(&m, RCP_SRC_MATCH_REMOVE, d, 2), RCP_OK);
    CHECK(!has_s(0x5678) && has_s(0x9999));
    CHECK_EQ(zb_srcmatch_update_short(&m, RCP_SRC_MATCH_ADD, NULL, 0), RCP_OK);
    CHECK_EQ(zb_srcmatch_update_short(&m, RCP_SRC_MATCH_REMOVE, NULL, 0), RCP_OK);
    CHECK(has_s(0x9999));
    CHECK_EQ(zb_srcmatch_update_short(&m, RCP_SRC_MATCH_REPLACE, NULL, 0), RCP_OK);
    CHECK(!has_s(0x9999));
}

TEST(ext_table)
{
    zb_srcmatch_init(&m);
    zb_srcmatch_enable(&m, true);
    const uint64_t a[] = {UINT64_C(0x00124B0001020304), UINT64_C(0x00124B0001020305),
                          UINT64_C(0x00124B0001020304)};
    CHECK_EQ(zb_srcmatch_update_ext(&m, RCP_SRC_MATCH_ADD, a, 3), RCP_OK);
    CHECK(has_e(a[0]) && has_e(a[1]));
    CHECK(!has_e(0x01020304) && !has_e(a[0] ^ UINT64_C(1) << 63)); /* all 64 bits count */
    CHECK_EQ(zb_srcmatch_update_ext(&m, RCP_SRC_MATCH_REMOVE, a, 1), RCP_OK);
    CHECK(!has_e(a[0]) && has_e(a[1]));
    CHECK_EQ(zb_srcmatch_update_ext(&m, RCP_SRC_MATCH_REMOVE, a, 1), RCP_ERR_NOT_FOUND);
    CHECK_EQ(zb_srcmatch_update_ext(&m, RCP_SRC_MATCH_REPLACE, a, 1), RCP_OK);
    CHECK(has_e(a[0]) && !has_e(a[1]));
}

TEST(overflow_changes_nothing)
{
    uint16_t s[70];
    uint64_t e[70];
    for (unsigned i = 0; i < 70; i++) {
        s[i] = (uint16_t)(100 + i);
        e[i] = UINT64_C(0xABC0000000000000) + i;
    }
    zb_srcmatch_init(&m);
    zb_srcmatch_enable(&m, true);
    CHECK_EQ(zb_srcmatch_update_short(&m, RCP_SRC_MATCH_REPLACE, s, 64), RCP_OK);
    CHECK_EQ(zb_srcmatch_update_ext(&m, RCP_SRC_MATCH_REPLACE, e, 64), RCP_OK);
    CHECK_EQ(zb_srcmatch_update_short(&m, RCP_SRC_MATCH_ADD, s + 64, 1), RCP_ERR_NO_MEM);
    CHECK_EQ(zb_srcmatch_update_ext(&m, RCP_SRC_MATCH_ADD, e + 64, 1), RCP_ERR_NO_MEM);
    CHECK_EQ(zb_srcmatch_update_short(&m, RCP_SRC_MATCH_REPLACE, s + 5, 65), RCP_ERR_NO_MEM);
    CHECK_EQ(zb_srcmatch_update_ext(&m, RCP_SRC_MATCH_REPLACE, e + 5, 65), RCP_ERR_NO_MEM);
    for (unsigned i = 0; i < 70; i++) {
        CHECK_EQ(has_s(s[i]), i < 64);
        CHECK_EQ(has_e(e[i]), i < 64);
    }
    /* Present entries do not count against the limit. */
    CHECK_EQ(zb_srcmatch_update_short(&m, RCP_SRC_MATCH_ADD, s, 64), RCP_OK);
    CHECK_EQ(zb_srcmatch_update_short(&m, RCP_SRC_MATCH_REMOVE, s, 64), RCP_OK);
    CHECK_EQ(zb_srcmatch_update_ext(&m, RCP_SRC_MATCH_REMOVE, e, 64), RCP_OK);
    for (unsigned i = 0; i < 64; i++)
        CHECK(!has_s(s[i]) && !has_e(e[i]));
}

TEST(clear_disables_and_empties)
{
    const uint16_t s = 7;
    const uint64_t e = 7;
    zb_srcmatch_init(&m);
    zb_srcmatch_update_short(&m, RCP_SRC_MATCH_ADD, &s, 1);
    zb_srcmatch_update_ext(&m, RCP_SRC_MATCH_ADD, &e, 1);
    zb_srcmatch_enable(&m, true);
    zb_srcmatch_clear(&m);
    CHECK(has_s(8) && has_e(8)); /* disabled */
    zb_srcmatch_enable(&m, true);
    CHECK(!has_s(7) && !has_e(7)); /* empty */
}

/* A held buffer is never written: freeze the reader inside its search and keep updating. */
TEST(writer_avoids_the_buffer_being_read)
{
    zb_srcmatch_init(&m);
    for (uint32_t held = 0; held < 3; held++) {
        const uint16_t mark = 0xBEEF;
        /* Get the mark into buffer `held`: twice, blocking the third buffer the second time. */
        zb_srcmatch_update_short(&m, RCP_SRC_MATCH_REPLACE, &mark, 1);
        if (atomic_load(&m.shorts.active) != held) {
            atomic_store(&m.shorts.reading, 3 - held - atomic_load(&m.shorts.active));
            zb_srcmatch_update_short(&m, RCP_SRC_MATCH_REPLACE, &mark, 1);
        }
        REQUIRE(atomic_load(&m.shorts.active) == held);
        atomic_store(&m.shorts.reading, held);
        for (uint16_t k = 0; k < 10; k++) {
            CHECK_EQ(zb_srcmatch_update_short(&m, RCP_SRC_MATCH_REPLACE, &k, 1), RCP_OK);
            CHECK(atomic_load(&m.shorts.active) != held);
            CHECK(m.shorts.count[held] == 1 && m.shorts.addr[held][0] == mark);
        }
        atomic_store(&m.shorts.reading, 3);
    }
}

/* Random operations against a plain bitmap. */
TEST(random_operations_match_a_set)
{
    uint32_t seed = 99;
    bool in[128] = {false};
    unsigned count = 0, errors[2] = {0, 0};
    zb_srcmatch_init(&m);
    zb_srcmatch_enable(&m, true);
    for (unsigned round = 0; round < 20000; round++) {
        uint16_t s[80];
        uint64_t e[80];
        const rcp_src_match_op_t op = (rcp_src_match_op_t)(zbtest_rand(&seed) % 8 ? 1 + round % 2 : 0);
        const size_t n = zbtest_rand(&seed) % (op == RCP_SRC_MATCH_REPLACE ? 80 : 5);
        bool next[128];
        unsigned next_count = op == RCP_SRC_MATCH_REPLACE ? 0 : count;
        rcp_err_t want = RCP_OK;
        memcpy(next, in, sizeof in);
        if (op == RCP_SRC_MATCH_REPLACE)
            memset(next, 0, sizeof next);
        for (size_t i = 0; i < n; i++) {
            const unsigned x = (zbtest_rand(&seed) >> 7) % 128;
            s[i] = (uint16_t)(x * 257);
            e[i] = x * UINT64_C(0x0101010101010101);
            if (op == RCP_SRC_MATCH_REMOVE && !in[x])
                want = RCP_ERR_NOT_FOUND;
            const bool now = op != RCP_SRC_MATCH_REMOVE;
            next_count += (unsigned)now - (unsigned)next[x];
            next[x] = now;
        }
        if (next_count > 64 && want == RCP_OK)
            want = RCP_ERR_NO_MEM;
        CHECK_EQ(zb_srcmatch_update_short(&m, op, s, n), want);
        CHECK_EQ(zb_srcmatch_update_ext(&m, op, e, n), want);
        if (want == RCP_OK) {
            memcpy(in, next, sizeof in);
            count = next_count;
        } else {
            errors[want == RCP_ERR_NO_MEM]++;
        }
        unsigned bad = 0;
        for (unsigned x = 0; x < 128; x++)
            bad += has_s((uint16_t)(x * 257)) != in[x] ||
                   has_e(x * UINT64_C(0x0101010101010101)) != in[x];
        CHECK_EQ(bad, 0);
    }
    CHECK(errors[0] > 100 && errors[1] > 100);
}

/* ---- two threads -------------------------------------------------------------------------- */

#define SWAPS 60000u
static atomic_bool done;

static void *swap_tables(void *arg)
{
    uint16_t s[2][64];
    uint64_t e[2][64];
    for (unsigned t = 0; t < 2; t++)
        for (unsigned i = 0; i < 64; i++) {
            s[t][i] = (uint16_t)(1000 * (t + 1) + i);
            e[t][i] = UINT64_C(0x1000000000) * (t + 1) + i;
        }
    s[0][63] = s[1][0] = 0xABCD; /* common to both, at different places */
    e[0][63] = e[1][0] = 0xABCD;
    for (unsigned k = 0; k < SWAPS; k++) {
        zb_srcmatch_update_short(&m, RCP_SRC_MATCH_REPLACE, s[k & 1], 64);
        zb_srcmatch_update_ext(&m, RCP_SRC_MATCH_REPLACE, e[k & 1], 64);
    }
    atomic_store(&done, true);
    return arg;
}

TEST(lookup_while_tables_are_swapped)
{
    pthread_t t;
    const uint16_t s = 0xABCD;
    const uint64_t e = 0xABCD;
    zb_srcmatch_init(&m);
    zb_srcmatch_update_short(&m, RCP_SRC_MATCH_ADD, &s, 1);
    zb_srcmatch_update_ext(&m, RCP_SRC_MATCH_ADD, &e, 1);
    zb_srcmatch_enable(&m, true);
    atomic_store(&done, false);
    REQUIRE(pthread_create(&t, NULL, swap_tables, NULL) == 0);
    unsigned long lookups = 0, wrong = 0;
    while (!atomic_load(&done)) {
        wrong += (has_s(0xABCD) ? 0u : 1u) + (has_e(0xABCD) ? 0u : 1u); /* always listed */
        wrong += (has_s(0x7777) ? 1u : 0u) + (has_e(0x7777) ? 1u : 0u); /* never listed */
        lookups += 4;
    }
    pthread_join(t, NULL);
    CHECK_EQ(wrong, 0);
    TRACE("%lu lookups during %u swaps\n", lookups, SWAPS);
}

/* A reset must never look like "enabled and not listed" to the reader. Only the first clear can be
 * caught in the act, since matching stays disabled afterwards; test_srcmatch_interleave.c goes
 * through every interleaving of that one. */
static void *clear_and_refill(void *arg)
{
    const uint16_t s = 0xABCD;
    for (unsigned k = 0; k < SWAPS; k++) {
        zb_srcmatch_clear(&m);
        zb_srcmatch_update_short(&m, RCP_SRC_MATCH_ADD, &s, 1);
        atomic_thread_fence(memory_order_seq_cst);
    }
    atomic_store(&done, true);
    return arg;
}

TEST(lookup_while_cleared)
{
    pthread_t t;
    const uint16_t s = 0xABCD;
    zb_srcmatch_init(&m);
    zb_srcmatch_update_short(&m, RCP_SRC_MATCH_ADD, &s, 1);
    zb_srcmatch_enable(&m, true);
    atomic_store(&done, false);
    REQUIRE(pthread_create(&t, NULL, clear_and_refill, NULL) == 0);
    unsigned long wrong = 0;
    while (!atomic_load(&done))
        wrong += !has_s(0xABCD);
    pthread_join(t, NULL);
    CHECK_EQ(wrong, 0);
}

ZBTEST_MAIN()
