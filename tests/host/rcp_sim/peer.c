// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * Simulated Zigbee devices, MAC layer only: send with retries, acknowledge, poll the parent,
 * associate. Each has one radio and does one thing at a time; further orders wait in a queue.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sim.h"
#include "zb_mac_rx.h"
#include "zb_mac_tx.h"

#define ORDERS 64u
#define POLL_LISTEN_US 20000u
#define BEACON_WAIT_US 100000u
#define ASSOC_POLL_US 100000u
#define ASSOC_POLLS 10u

typedef enum { ORDER_FRAME, ORDER_POLL } order_kind_t;
typedef struct {
    order_kind_t kind;
    uint8_t len; /* with FCS */
    uint8_t retries;
    uint8_t psdu[ZB_PSDU_MAX];
} order_t;

typedef enum { JOIN_NO, JOIN_BEACON, JOIN_REQUEST, JOIN_POLL } join_t;

typedef struct {
    peer_cfg_t cfg;
    uint8_t seq;
    order_t order[ORDERS];
    unsigned head, count;
    bool busy;     /* order[head] is under way */
    bool wait_ack; /* on air already, ACK not seen yet */
    unsigned attempt;
    unsigned epoch; /* cancels old timers */
    uint64_t listen_until; /* after a poll that was answered with pending = 1 */
    bool got_data;
    uint64_t poll_every;
    bool poll_ext;
    join_t join;
    uint8_t capability;
    unsigned join_polls;
} peer_t;

static peer_t peers[PEERS_MAX];
static int n_peers;

static void start_order(int p);

int peer_add(const peer_cfg_t *cfg)
{
    if (n_peers == PEERS_MAX || peer_find(cfg->name) >= 0)
        return -1;
    peers[n_peers].cfg = *cfg;
    peers[n_peers].seq = (uint8_t)(n_peers * 37 + 1);
    return n_peers++;
}

void peers_reset(void)
{
    memset(peers, 0, sizeof peers);
    n_peers = 0;
}

int peer_find(const char *name)
{
    for (int i = 0; i < n_peers; i++)
        if (strcmp(peers[i].cfg.name, name) == 0)
            return i;
    return -1;
}

peer_cfg_t *peer_cfg(int p) { return &peers[p].cfg; }

static void event(int p, const char *what)
{
    sim_log("%-5s %s", peers[p].cfg.name, what);
    script_saw_peer(p, what);
}

/* ---- sending ------------------------------------------------------------------------------ */

static void enqueue(int p, order_kind_t kind, const uint8_t *body, uint8_t len, unsigned retries)
{
    peer_t *d = &peers[p];
    if (d->count == ORDERS || len + ZB_FCS_LEN > ZB_PSDU_MAX || len + ZB_FCS_LEN < ZB_PSDU_MIN) {
        event(p, "order refused");
        return;
    }
    order_t *o = &d->order[(d->head + d->count++) % ORDERS];
    *o = (order_t){.kind = kind, .len = (uint8_t)(len + ZB_FCS_LEN), .retries = (uint8_t)retries};
    memcpy(o->psdu, body, len);
    zb_psdu_set_fcs(o->psdu, o->len);
    start_order(p);
}

static bool wants_ack(const order_t *o) { return (o->psdu[0] & 0x20u) != 0; }

static void finish_order(int p)
{
    peer_t *d = &peers[p];
    d->busy = d->wait_ack = false;
    d->epoch++;
    d->head = (d->head + 1u) % ORDERS;
    d->count--;
    if (d->count && sim_now >= d->listen_until)
        start_order(p);
}

static void next_order(void *ctx, uint64_t p)
{
    (void)ctx;
    start_order((int)p);
}

static void attempt(void *ctx, uint64_t epoch);

static void no_ack(void *ctx, uint64_t epoch)
{
    peer_t *d = ctx;
    const int p = (int)(d - peers);
    if (epoch != d->epoch || !d->wait_ack)
        return;
    d->wait_ack = false;
    if (d->attempt <= d->order[d->head].retries) {
        sim_at(sim_now + 1000u + sim_rand() % 4000u, attempt, d, d->epoch);
        return;
    }
    event(p, "noack");
    if (d->join == JOIN_REQUEST) {
        d->join = JOIN_NO;
        event(p, "joinfail");
    }
    finish_order(p);
}

static void sent(void *ctx, uint64_t epoch)
{
    peer_t *d = ctx;
    if (epoch != d->epoch)
        return;
    if (wants_ack(&d->order[d->head])) {
        d->wait_ack = true;
        /* a started ACK may finish: its SFD is out by then if it was in time */
        sim_at(sim_now + ZB_ACK_WAIT_US, no_ack, d, epoch);
    } else {
        finish_order((int)(d - peers));
    }
}

static void attempt(void *ctx, uint64_t epoch)
{
    peer_t *d = ctx;
    if (epoch != d->epoch)
        return;
    const order_t *o = &d->order[d->head];
    d->attempt++;
    sim_at(air_send((int)(d - peers), d->cfg.channel, d->cfg.rssi, o->psdu, o->len, 0), sent, d,
           epoch);
}

static void start_order(int p)
{
    peer_t *d = &peers[p];
    if (d->busy || d->count == 0 || sim_now < d->listen_until)
        return;
    d->busy = true;
    d->attempt = 0;
    attempt(d, ++d->epoch);
}

void peer_send(int p, const uint8_t *body, uint8_t len, unsigned retries)
{
    enqueue(p, ORDER_FRAME, body, len, retries);
}

/* ---- polling ------------------------------------------------------------------------------- */

static uint8_t *le16(uint8_t *at, uint16_t v)
{
    *at++ = (uint8_t)v;
    *at++ = (uint8_t)(v >> 8);
    return at;
}

static uint8_t *le64(uint8_t *at, uint64_t v)
{
    for (int i = 0; i < 8; i++)
        *at++ = (uint8_t)(v >> (8 * i));
    return at;
}

/* Data Request to the coordinator (short address 0). */
static void send_poll(int p, bool ext_src)
{
    peer_t *d = &peers[p];
    uint8_t b[20], *w = b;
    *w++ = 0x63; /* command, ACK request, PAN id compression */
    *w++ = ext_src ? 0xC8 : 0x88;
    *w++ = d->seq++;
    w = le16(w, d->cfg.pan);
    w = le16(w, 0x0000);
    w = ext_src ? le64(w, d->cfg.ext_addr) : le16(w, d->cfg.short_addr);
    *w++ = ZB_MAC_CMD_DATA_REQUEST;
    enqueue(p, ORDER_POLL, b, (uint8_t)(w - b), 3);
}

static void poll_again(void *ctx, uint64_t arg)
{
    (void)arg;
    peer_t *d = ctx;
    if (d->poll_every == 0)
        return;
    send_poll((int)(d - peers), d->poll_ext);
    sim_at(sim_now + d->poll_every, poll_again, d, 0);
}

void peer_poll(int p, uint16_t pan, bool ext_src, uint64_t every)
{
    peer_t *d = &peers[p];
    const bool running = d->poll_every != 0;
    d->cfg.pan = pan;
    d->poll_ext = ext_src;
    d->poll_every = every;
    send_poll(p, ext_src);
    if (every && !running)
        sim_at(sim_now + every, poll_again, d, 0);
}

static void listen_over(void *ctx, uint64_t until)
{
    peer_t *d = ctx;
    if (d->listen_until != until)
        return;
    if (!d->got_data)
        event((int)(d - peers), "nodata");
    start_order((int)(d - peers));
}

/* ---- association ---------------------------------------------------------------------------- */

static void beacon_timeout(void *ctx, uint64_t arg)
{
    (void)arg;
    peer_t *d = ctx;
    if (d->join == JOIN_BEACON) {
        d->join = JOIN_NO;
        event((int)(d - peers), "joinfail");
    }
}

void peer_join(int p, uint8_t capability)
{
    peer_t *d = &peers[p];
    const uint8_t req[] = {0x03, 0x08, d->seq++, 0xFF, 0xFF, 0xFF, 0xFF, ZB_MAC_CMD_BEACON_REQUEST};
    d->join = JOIN_BEACON;
    d->capability = capability;
    enqueue(p, ORDER_FRAME, req, sizeof req, 0);
    sim_at(sim_now + BEACON_WAIT_US, beacon_timeout, d, 0);
}

static void associate(void *ctx, uint64_t arg)
{
    (void)arg;
    peer_t *d = ctx;
    uint8_t b[32], *w = b;
    *w++ = 0x23; /* command, ACK request */
    *w++ = 0xC8; /* short destination, extended source */
    *w++ = d->seq++;
    w = le16(w, d->cfg.pan);
    w = le16(w, 0x0000);
    w = le16(w, 0xFFFF);
    w = le64(w, d->cfg.ext_addr);
    *w++ = 0x01; /* Association Request */
    *w++ = d->capability;
    d->join = JOIN_REQUEST;
    enqueue((int)(d - peers), ORDER_FRAME, b, (uint8_t)(w - b), 3);
}

static void assoc_poll(void *ctx, uint64_t arg)
{
    (void)arg;
    peer_t *d = ctx;
    const int p = (int)(d - peers);
    if (d->join != JOIN_POLL)
        return;
    if (d->join_polls++ == ASSOC_POLLS) {
        d->join = JOIN_NO;
        event(p, "joinfail");
        return;
    }
    send_poll(p, true);
    sim_at(sim_now + ASSOC_POLL_US, assoc_poll, d, 0);
}

static void on_beacon(int p, const zb_mac_hdr_t *h, const uint8_t *psdu, uint8_t len)
{
    peer_t *d = &peers[p];
    if (d->join != JOIN_BEACON || len < h->hdr_len + 2u + ZB_FCS_LEN)
        return;
    const bool permit = (psdu[h->hdr_len + 1u] & 0x80u) != 0;
    sim_log("%-5s beacon from pan %04x, association %s", d->cfg.name, h->src_pan,
            permit ? "permitted" : "closed");
    script_saw_peer(p, "beacon");
    if (!permit || h->src_mode != ZB_MAC_ADDR_SHORT || h->src_short != 0)
        return;
    d->cfg.pan = h->src_pan;
    d->join = JOIN_REQUEST;
    sim_at(sim_now + 5000u, associate, d, 0);
}

static void on_assoc_response(int p, const uint8_t *cmd, unsigned len)
{
    peer_t *d = &peers[p];
    if (d->join != JOIN_POLL || len < 4)
        return;
    d->join = JOIN_NO;
    if (cmd[3] != 0) {
        event(p, "joinfail");
        return;
    }
    d->cfg.short_addr = (uint16_t)(cmd[1] | cmd[2] << 8);
    sim_log("%-5s has short address %04x in pan %04x", d->cfg.name, d->cfg.short_addr, d->cfg.pan);
    event(p, "joined");
}

/* ---- receiving ------------------------------------------------------------------------------- */

static void send_ack(void *ctx, uint64_t seq)
{
    peer_t *d = ctx;
    uint8_t ack[ZB_ACK_LEN];
    zb_mac_build_ack(ack, (uint8_t)seq, false);
    (void)air_send((int)(d - peers), d->cfg.channel, d->cfg.rssi, ack, sizeof ack, 0);
    script_saw_ack((int)(d - peers), SRC_RCP, false);
}

static void on_ack(int p, const zb_mac_hdr_t *h)
{
    peer_t *d = &peers[p];
    const order_t *o = &d->order[d->head];
    if (!d->wait_ack || h->seq != o->psdu[2])
        return;
    d->wait_ack = false;
    sim_log("%-5s acked, pending %d", d->cfg.name, h->frame_pending);
    script_saw_peer(p, "acked");
    if (o->kind == ORDER_POLL && h->frame_pending) {
        d->got_data = false;
        d->listen_until = sim_now + POLL_LISTEN_US;
        sim_at(d->listen_until, listen_over, d, d->listen_until);
    }
    if (d->join == JOIN_REQUEST && o->kind == ORDER_FRAME && (o->psdu[0] & 7u) == 3u) {
        d->join = JOIN_POLL;
        d->join_polls = 0;
        sim_at(sim_now + ASSOC_POLL_US, assoc_poll, d, 0);
    }
    finish_order(p);
}

static void send_beacon(void *ctx, uint64_t arg)
{
    (void)arg;
    peer_t *d = ctx;
    uint8_t b[40], *w = b;
    *w++ = 0x00; /* beacon, short source */
    *w++ = 0x80;
    *w++ = d->seq++;
    w = le16(w, d->cfg.pan);
    w = le16(w, d->cfg.short_addr);
    w = le16(w, 0x8FFF); /* no superframe, association permitted */
    *w++ = 0;            /* GTS */
    *w++ = 0;            /* pending addresses */
    *w++ = 0;            /* Zigbee protocol id, then stack profile 2, version 2 */
    *w++ = 0x22;
    *w++ = 0x84; /* router and end device capacity */
    w = le64(w, d->cfg.ext_addr); /* extended PAN id */
    *w++ = 0xFF;
    *w++ = 0xFF;
    *w++ = 0xFF;
    *w++ = 0;
    enqueue((int)(d - peers), ORDER_FRAME, b, (uint8_t)(w - b), 0);
}

static void peer_receive(int p, const air_tx_t *t)
{
    peer_t *d = &peers[p];
    zb_mac_hdr_t h;
    if (!zb_mac_parse(&h, t->psdu, t->len))
        return;
    if (h.type == ZB_MAC_TYPE_ACK) {
        on_ack(p, &h);
        return;
    }
    if (h.type == ZB_MAC_TYPE_BEACON) {
        on_beacon(p, &h, t->psdu, t->len);
        return;
    }
    if (d->cfg.beacon && h.type == ZB_MAC_TYPE_COMMAND && h.dst_mode == ZB_MAC_ADDR_SHORT &&
        h.dst_short == ZB_MAC_BROADCAST && t->psdu[h.hdr_len] == ZB_MAC_CMD_BEACON_REQUEST)
        sim_at(sim_now + 2000u + sim_rand() % 8000u, send_beacon, d, 0);
    const bool to_us = (h.dst_mode == ZB_MAC_ADDR_SHORT && h.dst_short == d->cfg.short_addr &&
                        h.dst_short < 0xFFFE) ||
                       (h.dst_mode == ZB_MAC_ADDR_EXT && h.dst_ext == d->cfg.ext_addr);
    if (!to_us)
        return;
    if (h.ack_request && d->cfg.ack)
        sim_at(t->end_us + d->cfg.ack_delay, send_ack, d, h.seq);
    d->got_data = true;
    event(p, "data");
    if (h.type == ZB_MAC_TYPE_COMMAND && t->psdu[h.hdr_len] == 0x02)
        on_assoc_response(p, t->psdu + h.hdr_len, (unsigned)t->len - h.hdr_len - ZB_FCS_LEN);
    if (d->listen_until > sim_now) { /* one answer per poll; go on after our ACK */
        d->listen_until = sim_now;
        sim_at(sim_now + 1000u, next_order, NULL, (uint64_t)p);
    }
}

void peers_air_end(const air_tx_t *t)
{
    for (int p = 0; p < n_peers; p++)
        if (p != t->src && peers[p].cfg.channel == t->channel && phy->peer_hears(t, p))
            peer_receive(p, t);
}
