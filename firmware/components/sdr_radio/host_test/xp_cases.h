/*
 * xp_cases.h - link experiment, included by sdr_test.c. SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Everything is checked from outside: what the DAC played against what the text records say.
 */
#include <limits.h>

#include "sdr_exp.h"

/* ---- records, as main.c takes them ---- */
#define LINES 256
static char xp_text[LINES][200];
static unsigned xp_n;

static void xp_take(void)
{
    while (xp_n < LINES && sdr_exp_line(xp_text[xp_n], sizeof xp_text[0])) {
        CHECK_MSG(strlen(xp_text[xp_n]) < sizeof xp_text[0] - 1, "line cut off");
        if (getenv("VERBOSE"))
            puts(xp_text[xp_n]);
        xp_n++;
    }
}
static void xp_ms(unsigned ms) { run_ms(ms); xp_take(); }
static void xp_fresh(void) { xp_take(); xp_n = 0; start_over(); }
/* k-th record of a kind, or NULL */
static const char *xp_find(const char *kind, unsigned k)
{
    for (unsigned j = 0; j < xp_n; j++)
        if (!strncmp(xp_text[j], kind, 2) && !k--)
            return xp_text[j];
    return NULL;
}
static const char *xp_str(const char *line, char key)
{
    const char find[] = {' ', key, '=', 0};
    const char *p = line ? strstr(line, find) : NULL;
    CHECK_MSG(p, "no %c in %s", key, line ? line : "(no record)");
    return p + 3;
}
static long xp_num(const char *line, char key) { return strtol(xp_str(line, key), NULL, 10); }
static long xp_hex(const char *line, char key) { return strtol(xp_str(line, key), NULL, 16); }

static void xp_channel(uint8_t ch)
{
    CHECK(!R->set_channel(radio.ctx, ch));
    run_ms(5);
}

/* A frame of ours after an ACK is, word for word, what an empty bank would have given. */
static void xp_check_words(const rcp_tx_request_t *q, unsigned first)
{
    static uint32_t w[16384];
    zb_mod_t m;
    uint8_t p[127];
    memcpy(p, q->psdu, q->len);
    zb_psdu_set_fcs(p, q->len);
    CHECK(zb_mod_init(&m, &sdr.wave, p, q->len));
    const uint32_t banks = zb_mod_bank_count(&m, SDR_SYMS_PER_BANK);
    CHECK_MSG(played_n == first + banks, "%u banks", played_n - first);
    for (uint32_t k = 0; k < banks; k++) {
        const zb_mod_bank_t b = zb_mod_bank(&m, SDR_SYMS_PER_BANK, SDR_DAC_SEAM, k);
        zb_mod_render(&m, b.pos, w, b.count);
        CHECK_MSG(played[first + k].n == b.count, "bank %u: %u words", k, played[first + k].n);
        CHECK_MSG(!memcmp(played[first + k].w, w, b.count * 4), "bank %u differs", k);
    }
}

static void xp_acks(void)
{
    puts("experiment: ACK arms");
    unsigned seen[XP_ARMS] = {0};
    double sum[XP_ARMS] = {0};
    long k_min[XP_ARMS], k_max[XP_ARMS], expect_n = -1;
    for (unsigned j = 0; j < 40 * XP_ARMS; j++) {
        char hex[60];
        sprintf(hex, "61 88 %02x 62 10 00 00 34 12 01 02 03", j & 255);
        char packed[60];
        unsigned at = 0;
        for (const char *c = hex; *c; c++)
            if (*c != ' ')
                packed[at++] = *c;
        packed[at] = 0;
        xp_fresh();
        const uint64_t end = air_at(soon(), packed, 15);
        air_t *a = &air[(air_n - 1) % AIR];
        a->cfo_hz = j % 3 == 0 ? 0 : j % 3 == 1 ? 100e3 : -100e3;
        xp_ms(6);
        CHECK(rx_n == 1);
        const char *r = xp_find("XA", 0);
        CHECK(r && !xp_find("XA", 1) && !xp_find("XB", 0) && !xp_find("XF", 0) && !xp_find("XD", 0));
        const unsigned m = (unsigned)xp_num(r, 'm');
        CHECK(m < XP_ARMS);
        const xp_arm_t *arm = &sdr_exp_arms[m];
        /* what was played */
        CHECK(played_n == 1);
        const uint32_t words = arm->flags & XP_LONG_TAIL ? 14280 : 14120;
        CHECK_MSG(played[0].n == words, "arm %u: %u words", m, played[0].n);
        for (uint32_t w = 14100; w < words; w++)
            CHECK_MSG(!played[0].w[w], "arm %u: word %u not zero", m, w);
        CHECK_MSG(tx_step == arm->step, "arm %u: step %d", m, tx_step);
        sent_t s;
        CHECK(next_sent(&s) && s.ok && s.len == 5 && s.psdu[2] == (j & 255));
        const double us = ((double)s.start - (double)end) / (double)US;
        CHECK_MSG(fabs(us - 192 - arm->off_us) < 1, "arm %u: ACK at %.2f", m, us);
        sum[m] += us;
        /* the record */
        CHECK(xp_num(r, 'q') == (long)(j & 255) && xp_num(r, 'l') == 14 && xp_num(r, 'x') == 1);
        CHECK(xp_hex(r, 'a') == 0x1234 && xp_hex(r, 'f') == (a->mod.ppdu[18] | a->mod.ppdu[19] << 8));
        CHECK_MSG(labs(xp_num(r, 't') - (long)(uint32_t)(end / US)) <= 2, "%s", r);
        CHECK_MSG(xp_num(r, 'e') >= 0 && xp_num(r, 'e') < 200, "%s", r);
        CHECK_MSG(labs(xp_num(r, 'w') - (long)words * 6) < 300, "%s", r);
        const long carrier = xp_num(r, 'c');
        CHECK_MSG(fabs((double)carrier - a->cfo_hz / 1e3) < 8, "%+.0f kHz: %s", a->cfo_hz / 1e3, r);
        CHECK_MSG(xp_num(r, 'p') > -128 && xp_num(r, 'p') < -90, "%s", r);
        CHECK(xp_num(r, 'i') == rx[0].rssi_dbm && xp_num(r, 'v') == rx[0].lqi);
        CHECK_MSG(expect_n < 0 || xp_num(r, 'n') == expect_n, "%s", r);
        expect_n = xp_num(r, 'n') + 1;
        /* slack plus END delay is what the turnaround leaves, whatever the arm */
        const long k = xp_num(r, 'k') + (arm->flags & XP_SHORT_LEAD ? 0 : xp_num(r, 'd'));
        k_min[m] = seen[m] && k_min[m] < k ? k_min[m] : k;
        k_max[m] = seen[m] && k_max[m] > k ? k_max[m] : k;
        seen[m]++;
        /* the same bank must now give a correct frame of ours: 6 octets fill bank 0 exactly */
        rcp_tx_request_t q = request(j & 1 ? "01008877" : "4188726210ffff00000102030405060708090a0b0c0d0e0f", 5);
        forget_sent();
        CHECK(!R->submit_tx(radio.ctx, &q));
        xp_ms(20);
        xp_check_words(&q, 0);
        CHECK_MSG(!xp_find("XD", 0), "no ACK was asked for");
    }
    long lo = LONG_MAX, hi = LONG_MIN;
    for (unsigned m = 0; m < XP_ARMS; m++) {
        CHECK_MSG(seen[m] >= 15, "arm %u: %u", m, seen[m]);
        printf("  arm %2u (%d:%u:%u): %u ACKs, mean start %.2f us, slack%s %ld to %ld us\n", m,
               sdr_exp_arms[m].off_us, sdr_exp_arms[m].step, sdr_exp_arms[m].flags, seen[m], sum[m] / seen[m],
               sdr_exp_arms[m].flags & XP_SHORT_LEAD ? "" : " + END delay", k_min[m], k_max[m]);
        if (sdr_exp_arms[m].flags & XP_SHORT_LEAD) {
            CHECK(k_min[m] >= 0 && k_max[m] <= XP_LEAD_US - (long)front_end_us);
            continue;
        }
        lo = k_min[m] < lo ? k_min[m] : lo;
        hi = k_max[m] > hi ? k_max[m] : hi;
    }
    CHECK_MSG(hi - lo <= 4, "slack depends on the arm: %ld to %ld", lo, hi);
}

static void xp_other_frames(void)
{
    puts("experiment: filtered, damaged, withheld");
    xp_fresh();
    uint64_t end = air_at(soon(), "61885d62100700341201", 15);
    xp_ms(6);
    const char *r = xp_find("XF", 0);
    CHECK_MSG(xp_n == 1 && xp_hex(r, 'a') == 0x1234 && xp_num(r, 'q') == 0x5d && xp_num(r, 'l') == 12 &&
          xp_num(r, 'r') == 1 && xp_num(r, 'i') > -85 && xp_num(r, 'i') < -70, "%s", r);
    CHECK(labs(xp_num(r, 't') - (long)(uint32_t)(end / US)) <= 2);
    xp_fresh();
    (void)air_at(soon(), "41885e621007000807060504030201" "04", 15); /* no ACK request; short source 0x0708 */
    (void)air_at(soon() + 3000 * US, "00885f", 15);                 /* a beacon without addresses is accepted */
    xp_ms(12);
    r = xp_find("XF", 0);
    CHECK_MSG(xp_num(r, 'r') == 0 && xp_hex(r, 'a') == 0x0708, "%s", r);

    xp_fresh();
    (void)air_at(soon(), "61885c6210000034120102", 15);
    air[(air_n - 1) % AIR].mod.ppdu[16] ^= 0x10;
    xp_ms(6);
    r = xp_find("XB", 0);
    CHECK_MSG(xp_n == 1 && xp_num(r, 'l') == 13 && xp_num(r, 'v') > 200 && !played_n, "%s", r);

    /* The host does not take frames: the queue fills up, and the records too. */
    xp_fresh();
    CHECK(XP_SLOTS == 32);
    const unsigned frames = 40;
    for (unsigned k = 0; k < frames; k++) {
        (void)air_at(soon(), "61885b6210000034120102", 15);
        const uint64_t until = self->clock + 6000 * US;
        while (self->clock < until)
            ulTaskNotifyTake(1, 1);
    }
    CHECK_MSG(played_n == RCP_RX_QUEUE_LEN, "%u ACKs", played_n);
    const long before = xp_n;
    CHECK(before == 0);
    xp_take();
    CHECK_MSG(xp_n == XP_SLOTS, "%u records", xp_n);
    for (unsigned k = 0; k < XP_SLOTS; k++) {
        r = xp_find("XA", k);
        CHECK_MSG(xp_num(r, 'x') == (k < RCP_RX_QUEUE_LEN ? 1 : 2), "%s", r);
        CHECK_MSG(xp_num(r, 'n') == ((xp_num(xp_find("XA", 0), 'n') + k) & 0xffff), "%s", r);
    }
    CHECK_MSG(xp_num(r, 'p') == 127 && xp_num(r, 'i') > -85 && xp_num(r, 'i') < -70 && xp_num(r, 'w') == 0, "%s", r);
    const long last = xp_num(r, 'n');
    run_ms(5);
    xp_fresh();
    (void)air_at(soon(), "61885a6210000034120102", 15);
    xp_ms(6);
    r = xp_find("XA", 0);
    CHECK_MSG(xp_num(r, 'n') == ((last + 1 + frames - XP_SLOTS) & 0xffff), "the counter must show the gap: %s", r);
}

static const char *xp_send(const rcp_tx_request_t *q, const char *answer, unsigned after, bool damage)
{
    xp_fresh();
    CHECK(!R->submit_tx(radio.ctx, q));
    while (!played_n) {
        ulTaskNotifyTake(1, 0);
        mock_spend(20 * US);
    }
    if (answer) {
        air_at(played[0].start + (uint64_t)(q->len + 6) * 32 * US + after * US, answer, 15);
        if (damage)
            air[(air_n - 1) % AIR].mod.ppdu[9] ^= 1;
    } else if (after) {
        const uint64_t until = played[0].start + (uint64_t)(q->len + 6) * 32 * US + 100 * US;
        while (self->clock < until) {
            ulTaskNotifyTake(1, 0);
            mock_spend(20 * US);
        }
        carrier_amplitude = (int)after;
    }
    xp_ms(12);
    carrier_amplitude = 0;
    const char *r = xp_find("XD", 0);
    CHECK_MSG(r && xp_hex(r, 'a') == 0x3412 && xp_num(r, 'q') == q->psdu[2] && xp_num(r, 'l') == q->len &&
          xp_num(r, 'r') == 1, "%s", r ? r : "no XD line");
    CHECK_MSG(labs(xp_num(r, 't') - (long)(uint32_t)(played[0].start / US + (q->len + 6u) * 32u)) <= 2, "%s", r);
    CHECK(xp_num(r, 'm') < (long)XP_ARMS);
    bool known = false;
    for (unsigned k = 0; k < XP_GAPS; k++)
        known |= xp_num(r, 'h') == sdr_exp_gaps[k];
    CHECK_MSG(known, "%s", r);
    printf("  %s\n", r);
    return r;
}

static void xp_data(void)
{
    puts("experiment: our frames");
    rcp_tx_request_t q = request("61887162101234000001020304", 4), keep;
    q.psdu[5] = 0x12;
    q.psdu[6] = 0x34;
    q.max_retries = 0;
    for (unsigned k = 0; k < 24; k++) { /* 1.5 us steps */
        memcpy(&keep, &q, sizeof q);
        const char *r = xp_send(&q, "020071", 192 + k, false);
        CHECK_MSG(*xp_str(r, 'y') == 'k', "%s", r);
        CHECK_MSG(labs(xp_num(r, 'u') - 16 * (192 + (long)k)) <= 8, "ACK after %u us: %s", 192 + k, r);
        CHECK_MSG(xp_num(r, 'j') < 200 && xp_num(r, 'i') > -85 && xp_num(r, 'i') < -70 && xp_num(r, 'v') > 200, "%s", r);
        CHECK(tx_step == sdr_exp_arms[xp_num(r, 'm')].step);
        // NOLINTNEXTLINE(bugprone-suspicious-memory-comparison,cert-exp42-c,cert-flp37-c): memcpy() took the padding along
        CHECK(!memcmp(&keep, &q, sizeof q));
    }
    const char *r = xp_send(&q, "020072", 192, false);
    CHECK(*xp_str(r, 'y') == 'm');
    r = xp_send(&q, "41885d62100700341201", 192, false);
    CHECK(*xp_str(r, 'y') == 'o' && xp_find("XF", 0));
    r = xp_send(&q, "020071", 192, true);
    CHECK(*xp_str(r, 'y') == 'b' && xp_find("XB", 0) && xp_num(r, 'u') == 0);
    char lng[260] = "41885d62100700341201";
    while (strlen(lng) < 240)
        strcat(lng, "55"); // NOLINT(clang-analyzer-security.insecureAPI.strcpy): ends at 240 of 260
    r = xp_send(&q, lng, 400, false);
    CHECK(*xp_str(r, 'y') == 's');
    r = xp_send(&q, NULL, 200, false);
    CHECK(*xp_str(r, 'y') == 'e' && xp_num(r, 'p') > -72 && xp_num(r, 'g') >= 192 && xp_num(r, 'g') <= 864);
    r = xp_send(&q, NULL, 0, false);
    CHECK(*xp_str(r, 'y') == 'q' && xp_num(r, 'p') < -90 && xp_num(r, 'i') == 127 && xp_num(r, 'v') == 0);

    q.max_retries = 3; /* one record per attempt */
    xp_fresh();
    CHECK(!R->submit_tx(radio.ctx, &q));
    xp_ms(60);
    for (unsigned k = 0; k < 4; k++)
        CHECK(xp_num(xp_find("XD", k), 'r') == (long)k + 1);
    CHECK(!xp_find("XD", 4));

    q.max_retries = 0; /* switched off while waiting */
    xp_fresh();
    CHECK(!R->submit_tx(radio.ctx, &q));
    while (!played_n) {
        ulTaskNotifyTake(1, 0);
        mock_spend(20 * US);
    }
    const uint64_t until = played[0].start + (q.len + 6u) * 32 * US + 300 * US;
    while (self->clock < until) {
        ulTaskNotifyTake(1, 0);
        mock_spend(20 * US);
    }
    CHECK(!R->set_enabled(radio.ctx, false));
    xp_ms(2);
    r = xp_find("XD", 0);
    CHECK_MSG(*xp_str(r, 'y') == 'x', "%s", r);
    CHECK(!R->set_enabled(radio.ctx, true));
    run_ms(5);
}

#if CONFIG_SDR_RADIO_LINK_EXP_MODE == 3
/* The CSMA generator, watched. */
static uint32_t csma[16];
static unsigned csma_n;
static zb_rng_t csma_rng;
static uint32_t xp_rng(void *ctx)
{
    const uint32_t r = csma_rng(ctx);
    csma[csma_n++ % 16] = r;
    return r;
}

static void xp_retry_gaps(void)
{
    puts("experiment: retry gaps");
    CHECK(XP_GAPS == 3 && sdr_exp_gaps[0] == 0 && sdr_exp_gaps[1] == 1500 && sdr_exp_gaps[2] == 3000);
    csma_rng = sdr.tx.rng;
    sdr.tx.rng = xp_rng;
    unsigned seen[XP_GAPS] = {0}, follows[XP_GAPS][XP_GAPS] = {{0}}, last = 0;
    double sum[XP_GAPS] = {0}, rest[XP_GAPS] = {0}, lo = 1e9, hi = -1e9;
    const unsigned frames = 360;
    for (unsigned j = 0; j < frames; j++) {
        rcp_tx_request_t q = request("61887162101234000001020304", 4);
        q.psdu[2] = (uint8_t)j;
        q.max_retries = j % 8 ? 1 : 3;
        const unsigned attempts = q.max_retries + 1u;
        xp_fresh();
        csma_n = 0;
        CHECK(!R->submit_tx(radio.ctx, &q));
        xp_ms(attempts * 7);
        CHECK(res_n == 1 && res[0].status == RCP_TX_NO_ACK && res[0].attempts == attempts);
        CHECK_MSG(csma_n == attempts, "%u CSMA draws for %u attempts", csma_n, attempts);
        const long h = xp_num(xp_find("XD", 0), 'h');
        const unsigned g = h == 0 ? 0 : h == 1500 ? 1 : 2;
        CHECK(h == sdr_exp_gaps[g]);
        uint64_t before = 0;
        for (unsigned k = 0; k < attempts; k++) {
            const char *r = xp_find("XD", k);
            sent_t s;
            CHECK(xp_num(r, 'r') == (long)k + 1 && xp_num(r, 'q') == (long)(j & 255));
            CHECK_MSG(xp_num(r, 'h') == h, "the gap changed within a frame: %s", r);
            CHECK(next_sent(&s) && s.ok);
            CHECK_MSG(labs(xp_num(r, 't') - (long)(uint32_t)(s.start / US + (q.len + 6u) * 32u)) <= 2, "%s", r);
            if (k) { /* start to start, less all that is known: what is left must not depend on the gap */
                const double apart = (double)(s.start - before) / (double)US;
                const double left = apart - (q.len + 6) * 32 - 864 - (double)h - (csma[k] & 7u) * 320.0;
                CHECK_MSG(left >= 0 && left < 400, "gap %ld, attempt %u: %.1f us left", h, k + 1, left);
                lo = left < lo ? left : lo;
                hi = left > hi ? left : hi;
                if (k == 1) {
                    sum[g] += apart;
                    rest[g] += left;
                }
            }
            before = s.start;
        }
        CHECK(!xp_find("XD", attempts));
        seen[g]++;
        if (j)
            follows[last][g]++;
        last = g;
    }
    for (unsigned g = 0; g < XP_GAPS; g++) {
        printf("  gap %4u: %u frames, attempt 2 starts %.0f us after attempt 1 (mean); %.1f us not explained by "
               "frame, ACK wait, gap and backoff\n", sdr_exp_gaps[g], seen[g], sum[g] / seen[g], rest[g] / seen[g]);
        CHECK_MSG(seen[g] > frames / 3 - 36 && seen[g] < frames / 3 + 36, "%u", seen[g]); /* 4 sigma */
        CHECK(fabs(rest[g] / seen[g] - rest[0] / seen[0]) < 40);
        for (unsigned k = 0; k < XP_GAPS; k++)
            CHECK_MSG(follows[g][k] > 15 && follows[g][k] < 65, "%u after %u: %u", k, g, follows[g][k]);
    }
    printf("  rest %.1f to %.1f us\n", lo, hi);

    /* A frame that asks for no ACK takes no draw. */
    const uint16_t held = sdr.tx.retry_gap_us;
    rcp_tx_request_t b = request("4188726210ffff0000010203", 5);
    for (unsigned k = 0; k < 6; k++) {
        CHECK(!R->submit_tx(radio.ctx, &b));
        run_ms(6);
        CHECK(sdr.tx.retry_gap_us == held);
    }
    sdr.tx.rng = csma_rng;
    xp_fresh();
}
#endif

static void xp_channel_13(void)
{
    puts("experiment: silent on channel 13");
    xp_channel(13);
    xp_fresh();
    for (unsigned k = 0; k < 3; k++) {
        (void)air_at(soon(), "61885a6210000034120102", 13);
        xp_ms(6);
        CHECK_MSG(rx_n == k + 1, "received all the same");
        CHECK(xp_num(xp_find("XA", k), 'x') == 0);
    }
    rcp_tx_request_t q = request("61887162101234000001020304", 9);
    q.channel = q.rx_channel_after = 13;
    CHECK(!R->submit_tx(radio.ctx, &q));
    q = request("4188726210ffff0000010203", 9);
    q.channel = 13;
    CHECK(!R->submit_tx(radio.ctx, &q)); /* back to 15 afterwards */
    run_ms(120);
    CHECK(res_n == 2 && res[0].status == RCP_TX_FAILED && res[1].status == RCP_TX_FAILED && !res[0].attempts);
    CHECK(!played_n && channel_now == 15);
    CHECK_MSG(sdr_exp.refused == 3 + 2 * 4, "%u", sdr_exp.refused);
    xp_fresh();
    const uint64_t end = air_at(soon(), "61885a6210000034120102", 15);
    xp_ms(6);
    sent_t s;
    CHECK(next_sent(&s) && s.ok && s.start > end);
}

static void xp_cases(void)
{
    front_end_us = 60; /* as measured on the board; 80 would leave the short lead no margin */
    run_ms(5);
    CHECK(!sdr.diag.ack_not_staged);
    char line[200];
    CHECK(sdr_exp_line(line, sizeof line) && !strncmp(line, "XP ", 3));
    puts(line);
    char want[32];
    sprintf(want, "XP mode=%d trim=0 arms=", CONFIG_SDR_RADIO_LINK_EXP_MODE);
    CHECK(!strncmp(line, want, strlen(want)) && strstr(line, " ver="));
    CHECK(strstr(line, CONFIG_SDR_RADIO_LINK_EXP_MODE == 3 ? " gaps=0,1500,3000 ver=" : " gaps=0 ver="));
    CHECK_MSG(!sdr_exp_line(line, sizeof line), "%s", line);

    xp_acks();
    xp_other_frames();
    xp_data();
#if CONFIG_SDR_RADIO_LINK_EXP_MODE == 3
    xp_retry_gaps();
#endif
    xp_channel_13();
    /* XP again after 30 s, naming the image */
    xp_fresh();
    sdr_exp_start("0.1.0-xp1-a9d796e-dirty/123456789");
    xp_take();
    CHECK(xp_n == 1 && strstr(xp_text[0], " ver=0.1.0-xp1-a9d796e-dirty/123456789 up=") && strstr(xp_text[0], " refused=11"));
    xp_n = 0;
    xp_ms(29900);
    CHECK_MSG(!xp_n, "%s", xp_text[0]);
    xp_ms(200);
    CHECK(xp_n == 1 && !strncmp(xp_text[0], "XP ", 3));
    CHECK(!wrong_words && !sdr.diag.seam_bad && !sdr.diag.ack_not_staged && !sdr.diag.tx_render_late);
    xp_fresh();
    front_end_us = 80;
}
