// SPDX-License-Identifier: AGPL-3.0-or-later
/* Transmit queue: limits, validation, order, TIDs. */
#include "zb_mac_tx.h"
#include "zbtest.h"

#include <pthread.h>

static zb_txq_t q;

static rcp_tx_request_t request(uint8_t tid, uint8_t len)
{
    rcp_tx_request_t r = {.len = len,
                          .tid = tid,
                          .channel = 15,
                          .rx_channel_after = 15,
                          .channel_epoch = 3,
                          .csma = true,
                          .max_backoffs = 1,
                          .max_retries = 4,
                          .tx_power_dbm = RCP_TX_POWER_DEFAULT};
    for (unsigned i = 0; i < len; i++)
        r.psdu[i] = (uint8_t)(tid * 16u + i);
    return r;
}

TEST(fourteen_fit_in_order)
{
    zb_txq_init(&q);
    zb_txq_pop(&q); /* no effect */
    CHECK(zb_txq_peek(&q) == NULL);
    for (uint8_t tid = 1; tid <= 14; tid++) {
        const rcp_tx_request_t r = request(tid, (uint8_t)(5 + tid * 8));
        CHECK_EQ(zb_txq_push(&q, &r), RCP_OK);
    }
    const rcp_tx_request_t extra = request(15, 12);
    CHECK_EQ(zb_txq_push(&q, &extra), RCP_ERR_NO_MEM);
    for (uint8_t tid = 1; tid <= 14; tid++) {
        const rcp_tx_request_t *const got = zb_txq_peek(&q);
        REQUIRE(got != NULL);
        CHECK(zb_txq_peek(&q) == got); /* peek does not consume */
        CHECK_EQ(got->tid, tid);
        CHECK_EQ(got->len, 5 + tid * 8);
        const rcp_tx_request_t r = request(tid, got->len);
        CHECK_MEM(got->psdu, r.psdu, got->len - 2u);
        CHECK_EQ(zb_fcs16(got->psdu, got->len), 0);
        CHECK(got->csma && !got->timed && got->max_backoffs == 1 && got->max_retries == 4 &&
              got->channel_epoch == 3 && got->tx_power_dbm == RCP_TX_POWER_DEFAULT);
        zb_txq_pop(&q);
    }
    CHECK(zb_txq_peek(&q) == NULL);
}

TEST(a_frame_being_sent_counts_until_popped)
{
    zb_txq_init(&q);
    uint8_t in = 0, out = 0;
    for (; in < 14; in++) {
        const rcp_tx_request_t r = request(in, 12);
        CHECK_EQ(zb_txq_push(&q, &r), RCP_OK);
    }
    for (unsigned k = 0; k < 100; k++) { /* also wraps the slot index */
        const rcp_tx_request_t r = request(in % 16, 12);
        CHECK(zb_txq_peek(&q) != NULL);
        CHECK_EQ(zb_txq_push(&q, &r), RCP_ERR_NO_MEM);
        CHECK_EQ(zb_txq_peek(&q)->tid, out++ % 16);
        zb_txq_pop(&q);
        CHECK_EQ(zb_txq_push(&q, &r), RCP_OK);
        in++;
    }
}

TEST(push_copies)
{
    zb_txq_init(&q);
    rcp_tx_request_t r = request(1, 127);
    CHECK_EQ(zb_txq_push(&q, &r), RCP_OK);
    const rcp_tx_request_t before = r;
    memset(&r, 0, sizeof r);
    CHECK_MEM(zb_txq_peek(&q)->psdu, before.psdu, 125);
    CHECK_EQ(zb_fcs16(zb_txq_peek(&q)->psdu, 127), 0);
}

TEST(invalid_arguments)
{
    static const struct {
        uint8_t len, channel, after, backoffs, retries;
        rcp_err_t want;
    } t[] = {
        {5, 11, 26, 0, 0, RCP_OK},
        {127, 26, 11, 5, 7, RCP_OK},
        {4, 15, 15, 1, 1, RCP_ERR_INVALID_ARG},
        {0, 15, 15, 1, 1, RCP_ERR_INVALID_ARG},
        {128, 15, 15, 1, 1, RCP_ERR_INVALID_ARG},
        {255, 15, 15, 1, 1, RCP_ERR_INVALID_ARG},
        {12, 10, 15, 1, 1, RCP_ERR_INVALID_ARG},
        {12, 27, 15, 1, 1, RCP_ERR_INVALID_ARG},
        {12, 15, 10, 1, 1, RCP_ERR_INVALID_ARG},
        {12, 15, 27, 1, 1, RCP_ERR_INVALID_ARG},
        {12, 15, 15, 6, 1, RCP_ERR_INVALID_ARG},
        {12, 15, 15, 1, 8, RCP_ERR_INVALID_ARG},
    };
    for (int csma = 0; csma < 2; csma++)
        for (size_t i = 0; i < sizeof t / sizeof t[0]; i++) {
            zb_txq_init(&q);
            rcp_tx_request_t r = request(1, 12);
            r.len = t[i].len;
            r.channel = t[i].channel;
            r.rx_channel_after = t[i].after;
            r.max_backoffs = t[i].backoffs;
            r.max_retries = t[i].retries;
            r.csma = csma;
            CHECK_EQ(zb_txq_push(&q, &r), t[i].want);
            CHECK_EQ(zb_txq_peek(&q) != NULL, t[i].want == RCP_OK);
        }
}

#define N_FRAMES 50000u
static void *produce(void *arg)
{
    for (uint32_t k = 0; k < N_FRAMES;) {
        rcp_tx_request_t r = request((uint8_t)(k % 16), (uint8_t)(9 + k % 50));
        memcpy(r.psdu, &k, 4);
        k += zb_txq_push(&q, &r) == RCP_OK;
    }
    return arg;
}

TEST(two_threads)
{
    pthread_t t;
    zb_txq_init(&q);
    REQUIRE(pthread_create(&t, NULL, produce, NULL) == 0);
    unsigned wrong = 0;
    for (uint32_t k = 0; k < N_FRAMES;) {
        const rcp_tx_request_t *const r = zb_txq_peek(&q);
        if (!r)
            continue;
        uint32_t stamp;
        memcpy(&stamp, r->psdu, 4);
        wrong += stamp != k || r->tid != k % 16 || r->len != 9 + k % 50 ||
                 zb_fcs16(r->psdu, r->len) != 0;
        zb_txq_pop(&q);
        k++;
    }
    pthread_join(t, NULL);
    CHECK_EQ(wrong, 0);
}

ZBTEST_MAIN()
