// SPDX-License-Identifier: AGPL-3.0-or-later
/* Parser, filter, ACK and frame-pending decisions. docs/INTERFACES.md 7.2. */
#include "mac_model.h"
#include "zbtest.h"

#define PAN 0x1062
#define EXT UINT64_C(0x00124B0001020304)
#define CHILD UINT64_C(0x00158D0003A1B2C3)

static zb_srcmatch_t match;

static zb_mac_rx_cfg_t coordinator(void)
{
    zb_srcmatch_init(&match);
    return (zb_mac_rx_cfg_t){
        .rx_on = true, .pan_id = PAN, .short_addr = 0x0000, .ext_addr = EXT, .srcmatch = &match};
}

static bool same_verdict(const zb_mac_verdict_t *a, const zb_mac_verdict_t *b)
{
    return a->accept == b->accept && a->ack == b->ack && a->fp == b->fp &&
           a->fp_final == b->fp_final && a->is_ack == b->is_ack;
}

/** Feed all octets with checks that hold for every frame, and return the verdict at a good END. */
static zb_mac_verdict_t receive(const zb_mac_rx_cfg_t *cfg, const uint8_t *psdu, uint8_t len)
{
    zb_mac_rx_t rx;
    zb_mac_rx_begin(&rx, cfg, len);
    unsigned bad = 0;
    for (unsigned i = 0; i < len; i++) {
        const zb_mac_verdict_t old = rx.v;
        const bool changed = zb_mac_rx_byte(&rx, psdu[i]);
        bad += changed == same_verdict(&old, &rx.v);
        bad += old.accept != ZB_DECISION_PENDING && old.accept != rx.v.accept;
        bad += old.ack != ZB_DECISION_PENDING && old.ack != rx.v.ack;
        bad += old.fp_final && (!rx.v.fp_final || old.fp != rx.v.fp);
        bad += rx.v.ack == ZB_DECISION_YES && !(rx.hdr.have & ZB_HAVE_SEQ);
        bad += rx.v.ack == ZB_DECISION_YES && rx.v.accept != ZB_DECISION_YES;
        bad += rx.v.ack == ZB_DECISION_NO && (rx.v.fp || !rx.v.fp_final);
    }
    CHECK_EQ(bad, 0);
    const zb_mac_verdict_t before = rx.v;
    zb_mac_rx_t copy = rx;
    const zb_mac_verdict_t *v = zb_mac_rx_end(&copy, false);
    CHECK(v->accept == ZB_DECISION_NO && v->ack == ZB_DECISION_NO && !v->fp && v->fp_final &&
          !v->is_ack);
    v = zb_mac_rx_end(&rx, true);
    if (len >= 4) /* then END only confirms */
        CHECK(same_verdict(&before, v));
    return *v;
}

/* ---- real frames, decision after every octet --------------------------------------------- */

/*
 * One character per octet: '.' open, Y, N. fp: 1/0 final, i/o the guess while not final.
 * Written out by hand from the rules. The FCS octets are 00 here and filled in by the test.
 */
typedef struct {
    const char *name;
    uint8_t len;
    uint8_t psdu[40];
    const char *accept, *ack, *fp;
} trace_t;

static void check_trace(const zb_mac_rx_cfg_t *cfg, const trace_t *t)
{
    uint8_t psdu[40];
    memcpy(psdu, t->psdu, t->len);
    zb_psdu_set_fcs(psdu, t->len);
    REQUIRE(strlen(t->accept) == t->len && strlen(t->ack) == t->len && strlen(t->fp) == t->len);

    zb_mac_rx_t rx;
    char accept[41] = {0}, ack[41] = {0}, fp[41] = {0};
    zb_mac_rx_begin(&rx, cfg, t->len);
    for (unsigned i = 0; i < t->len; i++) {
        zb_mac_rx_byte(&rx, psdu[i]);
        accept[i] = ".NY"[rx.v.accept];
        ack[i] = ".NY"[rx.v.ack];
        fp[i] = (rx.v.fp_final ? "01" : "oi")[rx.v.fp];
    }
    const bool ok = !strcmp(accept, t->accept) && !strcmp(ack, t->ack) && !strcmp(fp, t->fp);
    if (!ok)
        printf("%s\n  accept %s, expected %s\n  ack    %s, expected %s\n  fp     %s, expected %s\n",
               t->name, accept, t->accept, ack, t->ack, fp, t->fp);
    CHECK(ok);

    /* A prefix cut off by END (in the end the FCS decides) never leaves anything open. */
    for (unsigned n = 0; n <= t->len; n++) {
        zb_mac_rx_begin(&rx, cfg, t->len);
        for (unsigned i = 0; i < n; i++)
            zb_mac_rx_byte(&rx, psdu[i]);
        const zb_mac_verdict_t *v = zb_mac_rx_end(&rx, false);
        CHECK(v->accept == ZB_DECISION_NO && v->ack == ZB_DECISION_NO && v->fp_final && !v->fp);
    }
    receive(cfg, psdu, t->len);
}

#define EXT_LE 0x04, 0x03, 0x02, 0x01, 0x00, 0x4B, 0x12, 0x00
#define CHILD_LE 0xC3, 0xB2, 0xA1, 0x03, 0x00, 0x8D, 0x15, 0x00

TEST(real_frames_at_the_coordinator)
{
    /* Source match disabled, as with zigbee-on-host. */
    static const trace_t t[] = {
        {"beacon request", 10, {0x03, 0x08, 0x11, 0xFF, 0xFF, 0xFF, 0xFF, 0x07},
         "......YYYY", "NNNNNNNNNN", "0000000000"},
        {"beacon", 28,
         {0x00, 0x80, 0x22, 0x62, 0x10, 0x00, 0x00, 0xFF, 0xCF, 0x00, 0x00, 0x00, 0x22, 0x84,
          CHILD_LE, 0xFF, 0xFF, 0xFF, 0x00},
         ".YYYYYYYYYYYYYYYYYYYYYYYYYYY", "NNNNNNNNNNNNNNNNNNNNNNNNNNNN",
         "0000000000000000000000000000"},
        {"association request", 21,
         {0x23, 0xC8, 0x33, 0x62, 0x10, 0x00, 0x00, 0xFF, 0xFF, CHILD_LE, 0x01, 0x80},
         "......YYYYYYYYYYYYYYY", "......YYYYYYYYYYYYYYY", "iiiiiiiiiiiiiiiii0000"},
        {"association response, for another node", 27,
         {0x63, 0xCC, 0x44, 0x62, 0x10, CHILD_LE, EXT_LE, 0x02, 0x34, 0x12, 0x00},
         ".....NNNNNNNNNNNNNNNNNNNNNN", ".....NNNNNNNNNNNNNNNNNNNNNN",
         "iiiii0000000000000000000000"},
        {"association response, for us", 27,
         {0x63, 0xCC, 0x44, 0x62, 0x10, EXT_LE, CHILD_LE, 0x02, 0x34, 0x12, 0x00},
         "............YYYYYYYYYYYYYYY", "............YYYYYYYYYYYYYYY",
         "iiiiiiiiiiiiiiiiiiiii000000"},
        {"data request, short source", 12,
         {0x63, 0x88, 0x5A, 0x62, 0x10, 0x00, 0x00, 0x34, 0x12, 0x04},
         "......YYYYYY", "......YYYYYY", "iiiiiiiii111"},
        {"data request, extended source", 18,
         {0x63, 0xC8, 0x5B, 0x62, 0x10, 0x00, 0x00, CHILD_LE, 0x04},
         "......YYYYYYYYYYYY", "......YYYYYYYYYYYY", "iiiiiiiiiiiiiii111"},
        {"data request to our extended address", 24,
         {0x63, 0xCC, 0x5C, 0x62, 0x10, EXT_LE, CHILD_LE, 0x04},
         "............YYYYYYYYYYYY", "............YYYYYYYYYYYY", "iiiiiiiiiiiiiiiiiiiii111"},
        {"NWK unicast", 23,
         {0x61, 0x88, 0x66, 0x62, 0x10, 0x00, 0x00, 0x34, 0x12, 0x08, 0x02, 0x00, 0x00, 0x34, 0x12,
          0x1E, 0x77, 0x28, 0x01, 0x02, 0x03},
         "......YYYYYYYYYYYYYYYYY", "......YYYYYYYYYYYYYYYYY", "00000000000000000000000"},
        {"NWK broadcast", 19,
         {0x41, 0x88, 0x67, 0x62, 0x10, 0xFF, 0xFF, 0x34, 0x12, 0x08, 0x00, 0xFC, 0xFF, 0x34, 0x12,
          0x1E, 0x78},
         "......YYYYYYYYYYYYY", "NNNNNNNNNNNNNNNNNNN", "0000000000000000000"},
        {"broadcast that wrongly asks for an ACK", 14,
         {0x61, 0x88, 0x68, 0x62, 0x10, 0xFF, 0xFF, 0x34, 0x12, 0x08, 0x00, 0x01},
         "......YYYYYYYY", ".....NNNNNNNNN", "00000000000000"},
        {"other PAN, differs in the high octet", 12,
         {0x63, 0x88, 0x5A, 0x62, 0x11, 0x00, 0x00, 0x34, 0x12, 0x04},
         "....NNNNNNNN", "....NNNNNNNN", "iiii00000000"},
        {"other PAN, differs in the low octet", 12,
         {0x63, 0x88, 0x5A, 0x63, 0x10, 0x00, 0x00, 0x34, 0x12, 0x04},
         "...NNNNNNNNN", "...NNNNNNNNN", "iii000000000"},
        {"half a broadcast PAN", 12,
         {0x63, 0x88, 0x5A, 0xFF, 0x10, 0x00, 0x00, 0x34, 0x12, 0x04},
         "....NNNNNNNN", "....NNNNNNNN", "iiii00000000"},
        {"for a neighbour, differs in the high octet", 14,
         {0x61, 0x88, 0x69, 0x62, 0x10, 0x00, 0x56, 0x34, 0x12, 0x08, 0x00, 0x01},
         "......NNNNNNNN", "......NNNNNNNN", "00000000000000"},
        {"touchlink: our address in PAN 0xFFFF", 26,
         {0x21, 0xCC, 0x6A, 0xFF, 0xFF, EXT_LE, 0x99, 0x99, CHILD_LE, 0x0B},
         "............YYYYYYYYYYYYYY", "............YYYYYYYYYYYYYY",
         "00000000000000000000000000"},
        {"version 2 data, never acknowledged", 12,
         {0x61, 0xA8, 0x6B, 0x62, 0x10, 0x00, 0x00, 0x34, 0x12, 0x00},
         "......YYYYYY", ".NNNNNNNNNNN", "000000000000"},
        {"no destination, our PAN", 10, {0x21, 0x80, 0x6C, 0x62, 0x10, 0x34, 0x12, 0x00},
         "....YYYYYY", ".NNNNNNNNN", "0000000000"},
        {"no destination, other PAN", 10, {0x21, 0x80, 0x6C, 0x62, 0x20, 0x34, 0x12, 0x00},
         "....NNNNNN", ".NNNNNNNNN", "0000000000"},
        {"no destination and no source PAN", 8, {0x61, 0x80, 0x6C, 0x34, 0x12, 0x00},
         ".NNNNNNN", ".NNNNNNN", "00000000"},
        {"ACK", 5, {0x02, 0x00, 0x5A}, "NNNNN", "NNNNN", "00000"},
        {"ACK with frame pending", 5, {0x12, 0x00, 0x5A}, "NNNNN", "NNNNN", "00000"},
    };
    const zb_mac_rx_cfg_t cfg = coordinator();
    for (size_t i = 0; i < sizeof t / sizeof t[0]; i++)
        check_trace(&cfg, &t[i]);
}

TEST(pending_guess_with_table_enabled)
{
    static const trace_t t[] = {
        {"poll, listed", 12, {0x63, 0x88, 0x5A, 0x62, 0x10, 0x00, 0x00, 0x34, 0x12, 0x04},
         "......YYYYYY", "......YYYYYY", "iiiiiiiii111"},
        {"poll, not listed", 12, {0x63, 0x88, 0x5A, 0x62, 0x10, 0x00, 0x00, 0x35, 0x12, 0x04},
         "......YYYYYY", "......YYYYYY", "iiiiiiiio000"},
        {"association request from a listed address", 21,
         {0x23, 0xC8, 0x33, 0x62, 0x10, 0x00, 0x00, 0xFF, 0xFF, CHILD_LE, 0x01, 0x80},
         "......YYYYYYYYYYYYYYY", "......YYYYYYYYYYYYYYY", "iiiiiiiiiiiiiiiii0000"},
        {"association request, not listed", 21,
         {0x23, 0xC8, 0x33, 0x62, 0x10, 0x00, 0x00, 0xFF, 0xFF, EXT_LE, 0x01, 0x80},
         "......YYYYYYYYYYYYYYY", "......YYYYYYYYYYYYYYY", "iiiiiiiiiiiiiiiio0000"},
        {"poll without a source", 10, {0x23, 0x08, 0x5A, 0x62, 0x10, 0x00, 0x00, 0x04},
         "......YYYY", "......YYYY", "iiiiiio000"},
        {"secured version 1 poll, listed, key mode 1", 18,
         {0x6B, 0x98, 0x5A, 0x62, 0x10, 0x00, 0x00, 0x34, 0x12, 0x0D, 1, 0, 0, 0, 7, 0x04},
         "......YYYYYYYYYYYY", "......YYYYYYYYYYYY", "iiiiiiiiiiiiiii111"},
        {"secured version 1 poll, identifier missing", 17,
         {0x6B, 0x98, 0x5A, 0x62, 0x10, 0x00, 0x00, 0x34, 0x12, 0x0D, 1, 0, 0, 0, 7},
         "......YYYYYYYYYYY", "......YYYYYYYYYYY", "iiiiiiiii00000000"},
        {"secured version 0 poll: not readable", 18,
         {0x6B, 0x88, 0x5A, 0x62, 0x10, 0x00, 0x00, 0x34, 0x12, 0x0D, 1, 0, 0, 0, 7, 0x04},
         "......YYYYYYYYYYYY", "......YYYYYYYYYYYY", "i00000000000000000"},
        {"command without an identifier", 11,
         {0x63, 0x88, 0x5A, 0x62, 0x10, 0x00, 0x00, 0x34, 0x12},
         "......YYYYY", "......YYYYY", "i0000000000"},
    };
    const zb_mac_rx_cfg_t cfg = coordinator();
    const uint16_t s = 0x1234;
    const uint64_t e = CHILD;
    CHECK_EQ(zb_srcmatch_update_short(&match, RCP_SRC_MATCH_ADD, &s, 1), RCP_OK);
    CHECK_EQ(zb_srcmatch_update_ext(&match, RCP_SRC_MATCH_ADD, &e, 1), RCP_OK);
    zb_srcmatch_enable(&match, true);
    for (size_t i = 0; i < sizeof t / sizeof t[0]; i++)
        check_trace(&cfg, &t[i]);
}

TEST(short_address_unset_settles_ack_at_the_fcf)
{
    static const trace_t none[] = {
        {"0xFFFE is nobody", 12, {0x61, 0x88, 1, 0x62, 0x10, 0xFE, 0xFF, 0x34, 0x12, 0},
         ".....NNNNNNN", ".NNNNNNNNNNN", "000000000000"},
        {"broadcast still arrives", 12, {0x61, 0x88, 1, 0x62, 0x10, 0xFF, 0xFF, 0x34, 0x12, 0},
         "......YYYYYY", ".NNNNNNNNNNN", "000000000000"},
        {"no extended address either", 16, {0x21, 0x0C, 1, 0x62, 0x10, 0, 0, 0, 0, 0, 0, 0, 0},
         ".NNNNNNNNNNNNNNN", ".NNNNNNNNNNNNNNN", "0000000000000000"},
    };
    zb_mac_rx_cfg_t cfg = coordinator();
    cfg.ext_addr = 0;
    cfg.short_addr = 0xFFFE;
    for (size_t i = 0; i < 3; i++)
        check_trace(&cfg, &none[i]);
    cfg.short_addr = 0xFFFF;
    for (size_t i = 0; i < 3; i++)
        check_trace(&cfg, &none[i]);
}

/* ---- parser ----------------------------------------------------------------------------- */

static const mac_addrs_t addrs = {.dst_pan = 0xA1A2,
                                  .src_pan = 0xB1B2,
                                  .dst_short = 0xC1C2,
                                  .src_short = 0xD1D2,
                                  .dst_ext = UINT64_C(0x1112131415161718),
                                  .src_ext = UINT64_C(0x2122232425262728)};

/** Parse from an allocation of exactly n octets, so that ASan sees any read past them. */
static bool parse_exact(zb_mac_hdr_t *h, const uint8_t *psdu, uint8_t n)
{
    uint8_t *const exact = malloc(n ? n : 1);
    memcpy(exact, psdu, n);
    const bool ok = zb_mac_parse(h, exact, n);
    free(exact);
    return ok;
}

static void check_fields(const zb_mac_hdr_t *h, unsigned have, const mac_model_t *m)
{
    const zb_mac_hdr_t *const e = &m->hdr;
    unsigned bad = 0;
    if (have & ZB_HAVE_FCF)
        bad += h->type != e->type || h->version != e->version || h->security != e->security ||
               h->frame_pending != e->frame_pending || h->ack_request != e->ack_request ||
               h->pan_compression != e->pan_compression || h->dst_mode != e->dst_mode ||
               h->src_mode != e->src_mode;
    if (have & ZB_HAVE_SEQ)
        bad += h->seq != e->seq;
    if (have & ZB_HAVE_DST)
        bad += h->dst_pan_present != e->dst_pan_present || h->dst_pan != e->dst_pan ||
               (e->dst_mode == 2 && h->dst_short != e->dst_short) ||
               (e->dst_mode == 3 && h->dst_ext != e->dst_ext);
    if (have & ZB_HAVE_SRC)
        bad += h->src_pan_present != e->src_pan_present || h->src_pan != e->src_pan ||
               h->hdr_len != e->hdr_len || (e->src_mode == 2 && h->src_short != e->src_short) ||
               (e->src_mode == 3 && h->src_ext != e->src_ext);
    if (have & ZB_HAVE_CMD)
        bad += h->cmd != e->cmd || h->aux_len != e->aux_len;
    CHECK_EQ(bad, 0);
}

TEST(every_addressing_mode)
{
    static const uint8_t modes[] = {0, 2, 3};
    const zb_mac_rx_cfg_t cfg = coordinator();
    unsigned combinations = 0;
    for (unsigned ver = 0; ver <= 2; ver++)
        for (unsigned dm = 0; dm < 3; dm++)
            for (unsigned sm = 0; sm < 3; sm++)
                for (unsigned comp = 0; comp < 2; comp++)
                    for (unsigned noseq = 0; noseq < 2; noseq++) {
                        /* Bit 8 suppresses the sequence number in version 2 only. */
                        const uint16_t fcf =
                            (uint16_t)(3u | comp << 6 | noseq << 8 | (unsigned)modes[dm] << 10 |
                                       ver << 12 | (unsigned)modes[sm] << 14);
                        uint8_t psdu[40] = {0};
                        unsigned n = mac_build(psdu, fcf, 0x77, &addrs);
                        const uint8_t hdr_len = (uint8_t)n;
                        psdu[n++] = 0x04;
                        n += 2;
                        combinations++;

                        mac_model_t m;
                        mac_model(&m, &cfg, psdu, (uint8_t)n);
                        CHECK(m.well_formed);
                        CHECK_EQ(m.hdr.hdr_len, hdr_len);
                        /* The model itself against the values that went in. */
                        CHECK_EQ(m.hdr.dst_pan, m.hdr.dst_pan_present ? 0xA1A2 : 0xFFFF);
                        CHECK_EQ(m.hdr.src_pan, m.hdr.src_pan_present   ? 0xB1B2
                                                : m.hdr.dst_pan_present ? 0xA1A2
                                                                        : 0xFFFF);
                        if (dm)
                            CHECK(dm == 1 ? m.hdr.dst_short == addrs.dst_short
                                          : m.hdr.dst_ext == addrs.dst_ext);
                        if (sm)
                            CHECK(sm == 1 ? m.hdr.src_short == addrs.src_short
                                          : m.hdr.src_ext == addrs.src_ext);

                        /* Whole frame, and as a shorter PSDU of every length. */
                        for (unsigned len = 0; len <= n; len++) {
                            zb_mac_hdr_t h;
                            const bool ok = parse_exact(&h, psdu, (uint8_t)len);
                            CHECK_EQ(ok, len >= hdr_len + 2u);
                            CHECK_EQ(!(h.have & ZB_HAVE_ERROR), ok);
                            CHECK_EQ(!!(h.have & ZB_HAVE_CMD), len == n && ver < 2);
                            CHECK_EQ(!!(h.have & ZB_HAVE_SRC), ok);
                            check_fields(&h, h.have, &m);
                        }

                        /* Octet by octet: each field appears exactly when it is complete. */
                        zb_mac_rx_t rx;
                        zb_mac_rx_begin(&rx, &cfg, (uint8_t)n);
                        for (unsigned i = 0; i < n; i++) {
                            zb_mac_rx_byte(&rx, psdu[i]);
                            const unsigned got = i + 1 > n - 2 ? n - 2 : i + 1;
                            const unsigned first = m.has_seq ? 3 : 2;
                            unsigned want = got >= 2 ? ZB_HAVE_FCF : 0;
                            want |= m.has_seq && got >= 3 ? ZB_HAVE_SEQ : 0;
                            want |= got >= 2 && (got >= m.dst_end || m.dst_end == first)
                                        ? ZB_HAVE_DST : 0;
                            want |= got >= 2 && (got >= m.src_end || m.src_end == first)
                                        ? ZB_HAVE_SRC : 0;
                            want |= m.has_cmd && got > m.cmd_at ? ZB_HAVE_CMD : 0;
                            CHECK_EQ(rx.hdr.have, want);
                            check_fields(&rx.hdr, want, &m);
                        }
                    }
    CHECK_EQ(combinations, 108);
}

/* The PAN ids in the frame, row by row; lengths from IEEE 802.15.4 by hand. */
TEST(header_lengths)
{
    static const struct {
        uint16_t fcf;
        uint8_t hdr_len;
        bool dst_pan, src_pan;
    } t[] = {
        /* version 0 */
        {0x0001, 3, 0, 0},  {0x0041, 3, 0, 0},  {0x0801, 7, 1, 0},  {0x0841, 7, 1, 0},
        {0x0C01, 13, 1, 0}, {0x0C41, 13, 1, 0}, {0x8001, 7, 0, 1},  {0x8041, 5, 0, 0},
        {0xC001, 13, 0, 1}, {0xC041, 11, 0, 0}, {0x8801, 11, 1, 1}, {0x8841, 9, 1, 0},
        {0xC801, 17, 1, 1}, {0xC841, 15, 1, 0}, {0x8C01, 17, 1, 1}, {0x8C41, 15, 1, 0},
        {0xCC01, 23, 1, 1}, {0xCC41, 21, 1, 0},
        /* version 1: same layout */
        {0x1001, 3, 0, 0},  {0x9841, 9, 1, 0},  {0x9801, 11, 1, 1}, {0xDC41, 21, 1, 0},
        {0xDC01, 23, 1, 1}, {0xD001, 13, 0, 1},
        /* version 2, the fourteen rows of Table 7-2 */
        {0x2001, 3, 0, 0},  {0x2041, 5, 1, 0},  {0x2801, 7, 1, 0},  {0x2841, 5, 0, 0},
        {0xA001, 7, 0, 1},  {0xA041, 5, 0, 0},  {0xEC01, 21, 1, 0}, {0xEC41, 19, 0, 0},
        {0xA801, 11, 1, 1}, {0xE801, 17, 1, 1}, {0xAC01, 17, 1, 1}, {0xE841, 15, 1, 0},
        {0xAC41, 15, 1, 0}, {0xA841, 9, 1, 0},
        /* version 2 without a sequence number; the bit means nothing in version 0 */
        {0xA941, 8, 1, 0},  {0x8941, 9, 1, 0},
    };
    for (size_t i = 0; i < sizeof t / sizeof t[0]; i++) {
        uint8_t psdu[32] = {(uint8_t)t[i].fcf, (uint8_t)(t[i].fcf >> 8)};
        zb_mac_hdr_t h;
        CHECK(parse_exact(&h, psdu, (uint8_t)(t[i].hdr_len + 2)));
        CHECK_EQ(h.hdr_len, t[i].hdr_len);
        CHECK_EQ(h.dst_pan_present, t[i].dst_pan);
        CHECK_EQ(h.src_pan_present, t[i].src_pan);
        CHECK(!parse_exact(&h, psdu, (uint8_t)(t[i].hdr_len + 1)));
        CHECK_EQ(h.have, ZB_HAVE_FCF | ZB_HAVE_ERROR);
    }
}

TEST(malformed_is_rejected_at_the_fcf)
{
    static const struct {
        uint8_t len, lo, hi;
        uint8_t at; /* octet that rejects */
    } t[] = {
        {12, 0x64, 0x88, 0}, {12, 0x67, 0x88, 0}, /* types 4 and 7 */
        {12, 0x61, 0xB8, 1}, {12, 0x60, 0xB0, 1}, /* version 3, also for a beacon */
        {12, 0x61, 0x84, 1}, {12, 0x61, 0x48, 1}, /* reserved address modes */
        {10, 0x61, 0x88, 1}, {24, 0x21, 0xCC, 1}, /* one octet too short */
        {6, 0x00, 0x80, 1},                       /* beacon too short for its source */
        {3, 0x61, 0x88, 0},                       /* no room for an FCF */
    };
    zb_mac_rx_cfg_t cfg = coordinator();
    for (size_t i = 0; i < sizeof t / sizeof t[0]; i++) {
        zb_mac_rx_t rx;
        zb_mac_rx_begin(&rx, &cfg, t[i].len);
        zb_mac_rx_byte(&rx, t[i].lo);
        CHECK_EQ(rx.v.accept, t[i].at == 0 ? ZB_DECISION_NO : ZB_DECISION_PENDING);
        zb_mac_rx_byte(&rx, t[i].hi);
        CHECK(rx.hdr.have & ZB_HAVE_ERROR);
        CHECK_EQ(rx.v.accept, ZB_DECISION_NO);
        CHECK_EQ(rx.v.ack, ZB_DECISION_NO);
        CHECK_EQ(zb_mac_rx_end(&rx, true)->accept, ZB_DECISION_NO);
    }
}

TEST(security_header_all_key_modes)
{
    static const uint8_t aux[] = {5, 6, 10, 14};
    const zb_mac_rx_cfg_t cfg = coordinator();
    for (unsigned mode = 0; mode < 4; mode++) {
        uint8_t psdu[40] = {0x6B, 0x98, 0x5A, 0x62, 0x10, 0x00, 0x00, 0x34, 0x12};
        psdu[9] = (uint8_t)(0x05 | mode << 3);
        memset(psdu + 10, 0x55, sizeof psdu - 10);
        const unsigned cmd_at = 9u + aux[mode];
        psdu[cmd_at] = 0x04;
        zb_mac_hdr_t h;
        CHECK(parse_exact(&h, psdu, (uint8_t)(cmd_at + 3)));
        CHECK(h.have & ZB_HAVE_CMD);
        CHECK_EQ(h.cmd, 4);
        CHECK_EQ(h.aux_len, aux[mode]);
        CHECK_EQ(h.hdr_len, 9);
        CHECK(receive(&cfg, psdu, (uint8_t)(cmd_at + 3)).fp);
        psdu[cmd_at] = 0x05;
        CHECK(!receive(&cfg, psdu, (uint8_t)(cmd_at + 3)).fp);
        /* Every shorter PSDU: well formed, ACKed with pending = 0, identifier not readable. */
        for (unsigned len = 11; len < cmd_at + 3; len++) {
            CHECK(parse_exact(&h, psdu, (uint8_t)len));
            CHECK(!(h.have & ZB_HAVE_CMD));
            const zb_mac_verdict_t v = receive(&cfg, psdu, (uint8_t)len);
            CHECK(v.ack == ZB_DECISION_YES && !v.fp);
        }
    }
    /* A secured data frame has no aux_len and is acknowledged like any other. */
    const uint8_t data[14] = {0x69, 0x98, 0x5A, 0x62, 0x10, 0x00, 0x00, 0x34, 0x12, 0x0D};
    zb_mac_hdr_t h;
    CHECK(parse_exact(&h, data, 14));
    CHECK_EQ(h.aux_len, 0);
    CHECK_EQ(receive(&cfg, data, 14).ack, ZB_DECISION_YES);
}

/* ---- filter and ACK matrix ---------------------------------------------------------------- */

typedef enum { TO_SHORT, TO_EXT, TO_ALL, TO_OTHER_SHORT, TO_OTHER_EXT, TO_NONE, TO_COUNT } to_t;

static zb_mac_verdict_t send(const zb_mac_rx_cfg_t *cfg, unsigned type, uint16_t pan, to_t to,
                             bool ar)
{
    static const uint8_t mode[TO_COUNT] = {2, 3, 2, 2, 3, 0};
    const mac_addrs_t a = {.dst_pan = pan,
                           .src_pan = pan,
                           .dst_short = to == TO_SHORT ? 0x0000 : to == TO_ALL ? 0xFFFF : 0x5600,
                           .dst_ext = to == TO_EXT ? EXT : EXT ^ UINT64_C(1) << 63,
                           .src_short = 0x1234};
    uint8_t psdu[40] = {0};
    unsigned n = mac_build(
        psdu, (uint16_t)(type | (unsigned)ar << 5 | (unsigned)mode[to] << 10 | 2u << 14), 0x42, &a);
    psdu[n++] = 0x04;
    return receive(cfg, psdu, (uint8_t)(n + 2));
}

TEST(filter_matrix)
{
    static const uint16_t pans[] = {PAN, 0x1063, 0x2062, 0xFFFF};
    /* accept[to][pan], ack likewise; data and commands behave the same */
    static const bool accept[TO_COUNT][4] = {
        [TO_SHORT] = {1, 0, 0, 1},       [TO_EXT] = {1, 0, 0, 1},       [TO_ALL] = {1, 0, 0, 1},
        [TO_OTHER_SHORT] = {0, 0, 0, 0}, [TO_OTHER_EXT] = {0, 0, 0, 0}, [TO_NONE] = {1, 0, 0, 0},
    };
    static const bool ack[TO_COUNT][4] = {[TO_SHORT] = {1, 0, 0, 1}, [TO_EXT] = {1, 0, 0, 1}};
    zb_mac_rx_cfg_t cfg = coordinator();
    for (int mode = RCP_PROMISC_OFF; mode <= RCP_PROMISC_FULL; mode++)
        for (int on = 0; on < 2; on++)
            for (unsigned type = 0; type < 4; type++)
                for (unsigned to = 0; to < TO_COUNT; to++)
                    for (unsigned p = 0; p < 4; p++)
                        for (int ar = 0; ar < 2; ar++) {
                            cfg.promisc = (rcp_promisc_t)mode;
                            cfg.rx_on = on;
                            const zb_mac_verdict_t v = send(&cfg, type, pans[p], (to_t)to, ar);
                            bool want = accept[to][p], want_ack = ack[to][p] && ar;
                            if (type == ZB_MAC_TYPE_BEACON)
                                want = true;
                            if (type == ZB_MAC_TYPE_ACK)
                                want = false;
                            if (type == ZB_MAC_TYPE_BEACON || type == ZB_MAC_TYPE_ACK)
                                want_ack = false;
                            if (mode != RCP_PROMISC_OFF) {
                                want = true;
                                want_ack = false;
                            }
                            CHECK_EQ(v.accept == ZB_DECISION_YES, on && want);
                            CHECK_EQ(v.ack == ZB_DECISION_YES, on && want_ack);
                            CHECK_EQ(v.fp, on && want_ack && type == ZB_MAC_TYPE_COMMAND);
                        }
}

TEST(unassociated_pan_matches_only_broadcast_pan)
{
    zb_mac_rx_cfg_t cfg = coordinator();
    cfg.pan_id = 0xFFFF;
    CHECK_EQ(send(&cfg, 1, PAN, TO_SHORT, true).accept, ZB_DECISION_NO);
    CHECK_EQ(send(&cfg, 1, PAN, TO_ALL, true).accept, ZB_DECISION_NO);
    CHECK_EQ(send(&cfg, 1, 0xFFFF, TO_SHORT, true).ack, ZB_DECISION_YES);
    CHECK_EQ(send(&cfg, 1, 0xFFFF, TO_ALL, true).accept, ZB_DECISION_YES);
}

TEST(promiscuous_accepts_the_unparsable)
{
    zb_mac_rx_cfg_t cfg = coordinator();
    cfg.promisc = RCP_PROMISC_FULL;
    static const uint8_t junk[127] = {0xFF, 0xFF};
    for (unsigned len = 0; len <= 127; len++) {
        CHECK_EQ(receive(&cfg, junk, (uint8_t)len).accept, ZB_DECISION_YES);
        cfg.rx_on = false;
        CHECK_EQ(receive(&cfg, junk, (uint8_t)len).accept, ZB_DECISION_NO);
        cfg.rx_on = true;
    }
}

TEST(is_ack)
{
    static const struct {
        uint8_t len, lo, hi;
        bool want;
    } t[] = {
        {5, 0x02, 0x00, true},  {5, 0x12, 0x00, true},  {5, 0x02, 0x10, true},
        {6, 0x02, 0x00, false}, {5, 0x01, 0x00, false}, {5, 0x02, 0x88, false},
        {5, 0x02, 0x30, false}, {5, 0x02, 0x21, false}, /* version 3; no sequence number */
    };
    zb_mac_rx_cfg_t cfg = coordinator();
    for (int mode = 0; mode < 3; mode++)
        for (int on = 0; on < 2; on++)
            for (size_t i = 0; i < sizeof t / sizeof t[0]; i++) {
                cfg.promisc = (rcp_promisc_t)mode;
                cfg.rx_on = on;
                const uint8_t psdu[6] = {t[i].lo, t[i].hi, 0x5A};
                CHECK_EQ(receive(&cfg, psdu, t[i].len).is_ack, t[i].want);
                zb_mac_rx_t rx;
                zb_mac_rx_begin(&rx, &cfg, t[i].len);
                for (int k = 0; k < 3; k++)
                    zb_mac_rx_byte(&rx, psdu[k]);
                if (t[i].want) {
                    CHECK_EQ(rx.hdr.seq, 0x5A);
                    CHECK_EQ(rx.hdr.frame_pending, t[i].lo == 0x12);
                }
            }
}

TEST(nothing_survives_a_bad_frame)
{
    /* The known fault of the reference firmware: a bad frame must not affect the next one. */
    const zb_mac_rx_cfg_t cfg = coordinator();
    static const uint8_t poll[12] = {0x63, 0x88, 0x5A, 0x62, 0x10, 0, 0, 0x34, 0x12, 0x04};
    static const uint8_t data[12] = {0x61, 0x88, 0x5B, 0x62, 0x10, 0, 0, 0x34, 0x12, 0x04};
    zb_mac_rx_t rx, fresh;
    memset(&rx, 0xFF, sizeof rx);
    for (unsigned cut = 0; cut <= 12; cut++) {
        zb_mac_rx_begin(&rx, &cfg, 12);
        for (unsigned i = 0; i < cut; i++)
            zb_mac_rx_byte(&rx, poll[i]);
        zb_mac_rx_end(&rx, false);
        zb_mac_rx_begin(&rx, &cfg, 12);
        zb_mac_rx_begin(&fresh, &cfg, 12);
        for (unsigned i = 0; i < 12; i++) {
            CHECK_EQ(zb_mac_rx_byte(&rx, data[i]), zb_mac_rx_byte(&fresh, data[i]));
            CHECK(same_verdict(&rx.v, &fresh.v));
        }
        CHECK_EQ(rx.hdr.seq, 0x5B);
        CHECK(!zb_mac_rx_end(&rx, true)->fp);
    }
}

/* ---- pending bit matrix ------------------------------------------------------------------- */

TEST(pending_bit_matrix)
{
    static const struct {
        const char *name;
        uint8_t src_mode, cmd;
        bool listed;
        bool off, on; /* expected with source match disabled / enabled */
    } t[] = {
        {"poll short hit", 2, 0x04, true, 1, 1},   {"poll short miss", 2, 0x04, false, 1, 0},
        {"poll ext hit", 3, 0x04, true, 1, 1},     {"poll ext miss", 3, 0x04, false, 1, 0},
        {"poll no source", 0, 0x04, false, 1, 0},  {"assoc short hit", 2, 0x01, true, 0, 0},
        {"assoc ext hit", 3, 0x01, true, 0, 0},    {"other ext miss", 3, 0x05, false, 0, 0},
        {"other no source", 0, 0x07, false, 0, 0},
    };
    const zb_mac_rx_cfg_t cfg = coordinator();
    const uint16_t s = 0x1234;
    const uint64_t e = CHILD;
    zb_srcmatch_update_short(&match, RCP_SRC_MATCH_REPLACE, &s, 1);
    zb_srcmatch_update_ext(&match, RCP_SRC_MATCH_REPLACE, &e, 1);
    for (int on = 0; on < 2; on++) {
        zb_srcmatch_enable(&match, on);
        for (size_t i = 0; i < sizeof t / sizeof t[0]; i++)
            for (unsigned ver = 0; ver < 2; ver++)
                for (unsigned to_ext = 0; to_ext < 2; to_ext++) {
                    const mac_addrs_t a = {.dst_pan = PAN,
                                           .src_pan = PAN,
                                           .dst_ext = EXT,
                                           .src_short = t[i].listed ? 0x1234 : 0x1235,
                                           .src_ext = t[i].listed ? CHILD : CHILD + 1};
                    uint8_t psdu[40] = {0};
                    const uint16_t lay = (uint16_t)(0x20u | (2u + to_ext) << 10 | ver << 12 |
                                                    (unsigned)t[i].src_mode << 14);
                    const unsigned n = mac_build(psdu, lay | 3u, 9, &a);
                    psdu[n] = t[i].cmd;
                    zb_mac_verdict_t v = receive(&cfg, psdu, (uint8_t)(n + 3));
                    CHECK_EQ(v.ack, ZB_DECISION_YES);
                    if (v.fp != (on ? t[i].on : t[i].off))
                        printf("%s\n", t[i].name);
                    CHECK_EQ(v.fp, on ? t[i].on : t[i].off);
                    psdu[0] = (uint8_t)((psdu[0] & ~7) | 1); /* the same as a data frame */
                    v = receive(&cfg, psdu, (uint8_t)(n + 3));
                    CHECK(v.ack == ZB_DECISION_YES && !v.fp);
                }
    }
}

TEST(ack_builder)
{
    /* docs/INTERFACES.md 5.4 */
    static const uint8_t want[2][5] = {{0x02, 0x00, 0x5A, 0x67, 0x48},
                                       {0x12, 0x00, 0x5A, 0xF2, 0xCD}};
    uint8_t out[ZB_ACK_LEN];
    for (int fp = 0; fp < 2; fp++) {
        zb_mac_build_ack(out, 0x5A, fp);
        CHECK_MEM(out, want[fp], 5);
        for (unsigned seq = 0; seq < 256; seq++) {
            zb_mac_build_ack(out, (uint8_t)seq, fp);
            CHECK_EQ(zb_fcs16(out, 5), 0);
            zb_mac_hdr_t h;
            CHECK(zb_mac_parse(&h, out, 5));
            CHECK(h.type == ZB_MAC_TYPE_ACK && h.seq == seq && h.frame_pending == fp);
        }
    }
}

/* ---- comparison with the model ------------------------------------------------------------ */

static void check_against_model(const zb_mac_rx_cfg_t *cfg, const uint8_t *psdu, uint8_t len)
{
    mac_model_t m;
    mac_model(&m, cfg, psdu, len);
    zb_mac_rx_t rx;
    zb_mac_rx_begin(&rx, cfg, len);
    for (unsigned i = 0; i < len; i++)
        zb_mac_rx_byte(&rx, psdu[i]);
    const zb_mac_verdict_t v = *zb_mac_rx_end(&rx, true);
    const bool ok = (v.accept == ZB_DECISION_YES) == m.accept &&
                    (v.ack == ZB_DECISION_YES) == m.ack && v.fp == m.fp && v.is_ack == m.is_ack &&
                    !(rx.hdr.have & ZB_HAVE_ERROR) == m.well_formed &&
                    !!(rx.hdr.have & ZB_HAVE_CMD) == m.has_cmd;
    if (!ok)
        printf("fcf %02x%02x len %u: got %d %d %d %d, model %d %d %d %d\n", len > 1 ? psdu[1] : 0u, len ? psdu[0] : 0u, len,
               (int)v.accept, (int)v.ack, v.fp, v.is_ack, m.accept, m.ack, m.fp, m.is_ack);
    CHECK(ok);
    if (m.well_formed)
        check_fields(&rx.hdr, rx.hdr.have, &m);
}

#define N_VARIANTS 48u
/** One of 48 address combinations: destination PAN and source PAN 3 ways each, ... */
static mac_addrs_t variant(unsigned k)
{
    static const uint16_t pan[] = {PAN, 0xFFFF, 0x10FF};
    static const uint16_t dst[] = {0x0000, 0xFFFF, 0xFF00, 0x00FF};
    static const uint64_t ext[] = {EXT, UINT64_MAX, EXT ^ 1, EXT ^ UINT64_C(1) << 56};
    return (mac_addrs_t){.dst_pan = pan[k % 3],
                         .dst_short = dst[k / 3 % 4],
                         .dst_ext = ext[k / 3 % 4],
                         .src_pan = pan[k / 12 % 3],
                         .src_short = k / 12 % 2 ? 0x1234 : 0x1235,
                         .src_ext = k / 12 % 2 ? CHILD : CHILD + 1};
}

TEST(all_65536_frame_controls)
{
    const zb_mac_rx_cfg_t cfg = coordinator();
    const uint16_t s = 0x1234;
    const uint64_t e = CHILD;
    zb_srcmatch_update_short(&match, RCP_SRC_MATCH_REPLACE, &s, 1);
    zb_srcmatch_update_ext(&match, RCP_SRC_MATCH_REPLACE, &e, 1);
    zb_srcmatch_enable(&match, true);
    uint32_t seed = 1;
    for (uint32_t fcf = 0; fcf < 0x10000; fcf++)
        for (unsigned k = 0; k < 4; k++) {
            const mac_addrs_t a = variant(zbtest_rand(&seed) % N_VARIANTS);
            uint8_t psdu[64];
            memset(psdu, 0x04, sizeof psdu); /* any body octet may be the command identifier */
            const unsigned n = mac_build(psdu, (uint16_t)fcf, 0x31, &a);
            psdu[n] = zbtest_rand(&seed) & 1 ? 0x04 : (uint8_t)zbtest_rand(&seed);
            const uint8_t len = (uint8_t)(4 + zbtest_rand(&seed) % (n + 16));
            check_against_model(&cfg, psdu, len);
        }
}

/*
 * "At the earliest octet that determines them": after each octet, splice the prefix with the
 * tails of all other address combinations. If the model gives the same answer for all of them the
 * decision must be there, and if two differ it must be open.
 */
TEST(decisions_settle_at_the_earliest_octet)
{
    static const uint8_t low[] = {0x01, 0x03, 0x21, 0x23, 0x41, 0x43, 0x61, 0x63, 0x6B, 0x00, 0x20};
    enum { LEN = 45 };
    const zb_mac_rx_cfg_t cfg = coordinator();
    unsigned wrong = 0;
    for (size_t l = 0; l < sizeof low; l++)
        for (unsigned hi = 0; hi < 256; hi += 4) {
            const uint16_t fcf = (uint16_t)(low[l] | hi << 8);
            static uint8_t f[N_VARIANTS][LEN];
            memset(f, 0x04, sizeof f);
            for (unsigned k = 0; k < N_VARIANTS; k++) {
                const mac_addrs_t a = variant(k);
                mac_build(f[k], fcf, 0x31, &a);
            }
            for (unsigned k = 0; k < N_VARIANTS; k++) {
                zb_mac_rx_t rx;
                zb_mac_rx_begin(&rx, &cfg, LEN);
                zb_mac_rx_byte(&rx, f[k][0]);
                for (unsigned p = 1; p == 1 || p < rx.hdr.hdr_len; p++) {
                    zb_mac_rx_byte(&rx, f[k][p]);
                    unsigned acc[2] = {0, 0}, ack[2] = {0, 0};
                    for (unsigned j = 0; j < N_VARIANTS; j++) {
                        uint8_t g[LEN];
                        memcpy(g, f[j], LEN);
                        memcpy(g, f[k], p + 1);
                        mac_model_t m;
                        mac_model(&m, &cfg, g, LEN);
                        acc[m.accept]++;
                        ack[m.ack]++;
                    }
                    const zb_decision_t want_acc = acc[0] && acc[1] ? ZB_DECISION_PENDING
                                                   : acc[1]         ? ZB_DECISION_YES
                                                                    : ZB_DECISION_NO;
                    const zb_decision_t want_ack = ack[0] && ack[1] ? ZB_DECISION_PENDING
                                                   : ack[1]         ? ZB_DECISION_YES
                                                                    : ZB_DECISION_NO;
                    if (rx.v.accept != want_acc || rx.v.ack != want_ack) {
                        if (wrong++ < 5)
                            printf("fcf %04x octet %u: accept %d/%d ack %d/%d\n", fcf, p,
                                   (int)rx.v.accept, (int)want_acc, (int)rx.v.ack, (int)want_ack);
                    }
                }
            }
        }
    CHECK_EQ(wrong, 0);
}

/* ---- fuzz ------------------------------------------------------------------------------- */

TEST(fuzz_arbitrary_octets)
{
    uint32_t seed = 0x1D872B41;
    zb_mac_rx_cfg_t cfg = coordinator();
    unsigned acks = 0;
    for (unsigned round = 0; round < 300000; round++) {
        const uint32_t r = zbtest_rand(&seed);
        const uint8_t len = (uint8_t)(r % 3 ? r >> 8 & 31 : r >> 8 & 127);
        uint8_t *const psdu = malloc(len ? len : 1); /* exact size: ASan guards the end */
        if (!psdu)
            abort();
        for (unsigned i = 0; i < len; i++)
            psdu[i] = (uint8_t)(zbtest_rand(&seed) >> 11);
        if (len >= 7 && r & 0x10000) { /* often enough make it ours */
            psdu[0] = (uint8_t)(psdu[0] & 0xF8) | (r & 0x20000 ? 3 : 1);
            psdu[1] = (uint8_t)((psdu[1] & 0xD3) | 0x08);
            memcpy(psdu + 3, (const uint8_t[]){0x62, 0x10, 0x00, 0x00}, 4);
        }
        cfg.rx_on = (r >> 20) & 7;
        cfg.promisc = (r >> 23) % 8 == 0 ? RCP_PROMISC_FULL : RCP_PROMISC_OFF;
        zb_srcmatch_enable(&match, r >> 31);

        zb_mac_hdr_t h;
        const bool ok = zb_mac_parse(&h, psdu, len);
        CHECK_EQ(ok, !(h.have & ZB_HAVE_ERROR));
        if (ok)
            CHECK(h.hdr_len + 2u <= len);
        check_against_model(&cfg, psdu, len);
        acks += receive(&cfg, psdu, len).ack == ZB_DECISION_YES;

        /* More octets than announced must be harmless too. */
        zb_mac_rx_t rx;
        zb_mac_rx_begin(&rx, &cfg, len);
        for (unsigned i = 0; i < 300; i += 1 + (round & 63))
            zb_mac_rx_byte(&rx, (uint8_t)(i * r));
        zb_mac_rx_end(&rx, r & 1);
        free(psdu);
    }
    TRACE("%u of 300000 fuzz frames were owed an ACK\n", acks);
    CHECK(acks > 1000); /* the fuzzer reaches the interesting part */
}

ZBTEST_MAIN()
