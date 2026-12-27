// SPDX-License-Identifier: AGPL-3.0-or-later
/* Script files: peers, timed events and expectations. Syntax: README.md. */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sim.h"

#define WORDS 80
#define ANY (-99)

typedef enum { EXPECT_ACK, EXPECT_TX, EXPECT_HOST, EXPECT_PEER } expect_kind_t;

typedef struct expect {
    struct expect *next;
    expect_kind_t kind;
    int line;
    uint64_t until;
    int count; /* exact number wanted, or -1: at least one */
    int seen;
    int from, to, fp;
    uint8_t match[160];
    size_t match_len;
    char event[16];
} expect_t;

typedef struct {
    int line;
    int n;
    char *word[WORDS];
    char text[1024];
} statement_t;

static expect_t *open_expects;

static bool fail(int line, const char *what, const char *word)
{
    fprintf(stderr, "script line %d: %s: %s\n", line, what, word ? word : "");
    return false;
}

/* 100ms, 1s, 250us */
static bool parse_time(const char *w, uint64_t *us)
{
    char *end;
    const double v = strtod(w, &end);
    double unit;
    if (strcmp(end, "us") == 0)
        unit = 1;
    else if (strcmp(end, "ms") == 0)
        unit = 1e3;
    else if (strcmp(end, "s") == 0)
        unit = 1e6;
    else
        return false;
    *us = (uint64_t)(v * unit + 0.5);
    return end != w && v >= 0;
}

static bool parse_hex(const char *w, uint8_t *out, size_t cap, size_t *n)
{
    const size_t len = strlen(w);
    if (len % 2 != 0 || len / 2 > cap - *n || strspn(w, "0123456789abcdefABCDEF") != len)
        return false;
    for (size_t i = 0; i < len; i += 2) {
        const char pair[3] = {w[i], w[i + 1], 0};
        out[(*n)++] = (uint8_t)strtoul(pair, NULL, 16);
    }
    return true;
}

/* Value of key=value among words[from..], or NULL. */
static const char *option(const statement_t *s, int from, const char *key)
{
    const size_t k = strlen(key);
    for (int i = from; i < s->n; i++)
        if (strncmp(s->word[i], key, k) == 0 && s->word[i][k] == '=')
            return s->word[i] + k + 1;
    return NULL;
}

static bool known_options(const statement_t *s, int from, const char *keys)
{
    for (int i = from; i < s->n; i++) {
        const char *eq = strchr(s->word[i], '=');
        char key[24];
        if (!eq || eq - s->word[i] > 20)
            return fail(s->line, "expected key=value", s->word[i]);
        snprintf(key, sizeof key, " %.*s ", (int)(eq - s->word[i]), s->word[i]);
        if (!strstr(keys, key))
            return fail(s->line, "unknown option", s->word[i]);
    }
    return true;
}

static unsigned long number(const char *w, int base, unsigned long fallback)
{
    return w ? strtoul(w, NULL, base) : fallback;
}

static bool on_off(const char *w, bool fallback) { return w ? strcmp(w, "off") != 0 : fallback; }

/* ---- expectations --------------------------------------------------------------------------- */

static void saw(expect_kind_t kind, int from, int to, int fp, const uint8_t *d, size_t n,
                const char *event)
{
    for (expect_t *e = open_expects; e; e = e->next) {
        if (e->kind != kind || (e->from != ANY && e->from != from) ||
            (e->to != ANY && e->to != to) || (e->fp != ANY && e->fp != fp) ||
            /* cppcheck-suppress nullPointer ; d is NULL only with n == 0, which the test before rules out */
            e->match_len > n || (e->match_len && memcmp(e->match, d, e->match_len) != 0) ||
            (event && strcmp(e->event, event) != 0))
            continue;
        e->seen++;
    }
}

void script_saw_ack(int from, int to, bool fp) { saw(EXPECT_ACK, from, to, fp, NULL, 0, NULL); }
void script_saw_tx(const uint8_t *d, size_t n) { saw(EXPECT_TX, ANY, ANY, ANY, d, n, NULL); }
void script_saw_host(const uint8_t *d, size_t n) { saw(EXPECT_HOST, ANY, ANY, ANY, d, n, NULL); }
void script_saw_peer(int peer, const char *event)
{
    saw(EXPECT_PEER, peer, ANY, ANY, NULL, 0, event);
}

static void expect_deadline(void *ctx, uint64_t arg)
{
    (void)arg;
    expect_t *e = ctx, **p = &open_expects;
    while (*p != e)
        p = &(*p)->next;
    *p = e->next;
    const bool ok = e->count < 0 ? e->seen > 0 : e->seen == e->count;
    if (ok) {
        sim_log("check line %d ok (%d seen)", e->line, e->seen);
    } else {
        sim_failures++;
        sim_log("check line %d FAILED: %d seen", e->line, e->seen);
        fprintf(stderr, "script line %d: expectation failed at %llu us (%d seen)\n", e->line,
                (unsigned long long)sim_now, e->seen);
    }
    free(e);
}

static void expect_begin(void *ctx, uint64_t arg)
{
    (void)arg;
    expect_t *e = ctx;
    e->next = open_expects;
    open_expects = e;
    sim_at(e->until, expect_deadline, e, 0);
}

static bool who(const char *w, int *out)
{
    *out = !w ? ANY : strcmp(w, "rcp") == 0 ? SRC_RCP : peer_find(w);
    return !w || strcmp(w, "rcp") == 0 || *out >= 0;
}

/* words[2] = "expect", words[3] = kind */
static bool add_expect(const statement_t *s, uint64_t at)
{
    expect_t *e = calloc(1, sizeof *e);
    if (!e)
        abort();
    e->line = s->line;
    e->from = e->to = e->fp = ANY;
    const char *kind = s->n > 3 ? s->word[3] : "";
    int from = 4;
    bool ok = true;
    if (strcmp(kind, "ack") == 0) {
        e->kind = EXPECT_ACK;
    } else if (strcmp(kind, "tx") == 0) {
        e->kind = EXPECT_TX;
    } else if (strcmp(kind, "host") == 0) {
        e->kind = EXPECT_HOST;
    } else if (strcmp(kind, "peer") == 0 && s->n > 5) {
        e->kind = EXPECT_PEER;
        e->from = peer_find(s->word[4]);
        ok = e->from >= 0;
        snprintf(e->event, sizeof e->event, "%s", s->word[5]);
        from = 6;
    } else {
        ok = false;
    }
    uint64_t within = 1000;
    ok = ok && known_options(s, from, " from  to  fp  match  within  count ");
    const char *w = option(s, from, "within");
    ok = ok && (!w || parse_time(w, &within));
    if (e->kind != EXPECT_PEER)
        ok = ok && who(option(s, from, "from"), &e->from) && who(option(s, from, "to"), &e->to);
    w = option(s, from, "fp");
    if (w)
        e->fp = atoi(w);
    w = option(s, from, "match");
    ok = ok && (!w || parse_hex(w, e->match, sizeof e->match, &e->match_len));
    e->count = (int)number(option(s, from, "count"), 10, (unsigned long)-1);
    if (!option(s, from, "count"))
        e->count = -1;
    if (!ok) {
        free(e);
        return fail(s->line, "bad expectation", kind);
    }
    e->until = at + within;
    sim_at(at, expect_begin, e, 0);
    return true;
}

/* ---- timed actions --------------------------------------------------------------------------- */

typedef struct {
    int peer;
    uint8_t data[200];
    size_t len;
    unsigned retries;
    uint16_t pan;
    bool ext, on;
    uint64_t every, duration;
    uint8_t capability, channel;
    double dbm;
} action_t;

static void do_send(void *c, uint64_t arg)
{
    (void)arg;
    const action_t *a = c;
    peer_send(a->peer, a->data, (uint8_t)a->len, a->retries);
    free(c);
}
static void do_poll(void *c, uint64_t arg)
{
    (void)arg;
    const action_t *a = c;
    peer_poll(a->peer, a->on ? a->pan : peer_cfg(a->peer)->pan, a->ext, a->every);
    free(c);
}
static void do_join(void *c, uint64_t arg)
{
    (void)arg;
    const action_t *a = c;
    peer_join(a->peer, a->capability);
    free(c);
}
static void do_ack(void *c, uint64_t arg)
{
    (void)arg;
    const action_t *a = c;
    peer_cfg(a->peer)->ack = a->on;
    free(c);
}
static void do_channel(void *c, uint64_t arg)
{
    (void)arg;
    const action_t *a = c;
    peer_cfg(a->peer)->channel = a->channel;
    free(c);
}
static void do_noise(void *c, uint64_t arg)
{
    (void)arg;
    const action_t *a = c;
    (void)air_send(SRC_NOISE, a->channel, a->dbm, NULL, 0, a->duration);
    free(c);
}
static void do_host(void *c, uint64_t arg)
{
    (void)arg;
    const action_t *a = c;
    host_inject(a->data, a->len);
    free(c);
}
static void do_quit(void *c, uint64_t arg)
{
    (void)c;
    (void)arg;
    sim_quit = true;
}

static bool channel_ok(unsigned long c) { return c >= ZB_CHANNEL_MIN && c <= ZB_CHANNEL_MAX; }

static bool add_peer_action(const statement_t *s, uint64_t at, action_t *a)
{
    const char *verb = s->n > 3 ? s->word[3] : "";
    if (strcmp(verb, "send") == 0 && s->n > 4) {
        a->retries = (unsigned)number(option(s, 5, "retries"), 10, 3);
        if (!parse_hex(s->word[4], a->data, ZB_PSDU_MAX - ZB_FCS_LEN, &a->len) || a->len < 3 ||
            !known_options(s, 5, " retries "))
            return fail(s->line, "bad frame", s->word[4]);
        sim_at(at, do_send, a, 0);
    } else if (strcmp(verb, "poll") == 0) {
        const char *src = option(s, 4, "src"), *every = option(s, 4, "every");
        a->on = option(s, 4, "pan") != NULL; /* else the PAN it is in by then */
        a->pan = (uint16_t)number(option(s, 4, "pan"), 16, 0);
        a->ext = src && strcmp(src, "ext") == 0;
        if (!known_options(s, 4, " src  every  pan ") || (every && !parse_time(every, &a->every)))
            return fail(s->line, "bad poll", every);
        sim_at(at, do_poll, a, 0);
    } else if (strcmp(verb, "join") == 0) {
        a->capability = (uint8_t)number(option(s, 4, "capability"), 16, 0x80);
        if (!known_options(s, 4, " capability "))
            return false;
        sim_at(at, do_join, a, 0);
    } else if (strcmp(verb, "ack") == 0 && s->n > 4) {
        a->on = on_off(s->word[4], true);
        sim_at(at, do_ack, a, 0);
    } else if (strcmp(verb, "channel") == 0 && s->n > 4) {
        const unsigned long c = number(s->word[4], 10, 0);
        if (!channel_ok(c))
            return fail(s->line, "bad channel", s->word[4]);
        a->channel = (uint8_t)c;
        sim_at(at, do_channel, a, 0);
    } else {
        return fail(s->line, "unknown action", verb);
    }
    return true;
}

static bool add_at(const statement_t *s)
{
    uint64_t at;
    if (s->n < 3 || !parse_time(s->word[1], &at))
        return fail(s->line, "bad time", s->n > 1 ? s->word[1] : NULL);
    const char *what = s->word[2];
    if (strcmp(what, "expect") == 0)
        return add_expect(s, at);
    if (strcmp(what, "quit") == 0) {
        sim_at(at, do_quit, NULL, 0);
        return true;
    }
    action_t *a = calloc(1, sizeof *a);
    if (!a)
        abort();
    bool ok = true;
    if (strcmp(what, "noise") == 0) {
        const unsigned long c = number(option(s, 5, "channel"), 10, 0);
        ok = s->n == 6 && parse_time(s->word[4], &a->duration) && channel_ok(c);
        if (ok) {
            a->dbm = atof(s->word[3]);
            a->channel = (uint8_t)c;
            sim_at(at, do_noise, a, 0);
        } else {
            fail(s->line, "usage: noise DBM TIME channel=N", NULL);
        }
    } else if (strcmp(what, "host") == 0) {
        char hex[2 * sizeof a->data + 1] = ""; /* spaces may stand anywhere */
        for (int i = 3; i < s->n; i++)
            strncat(hex, s->word[i], sizeof hex - strlen(hex) - 1u);
        ok = parse_hex(hex, a->data, sizeof a->data, &a->len);
        if (ok && a->len)
            sim_at(at, do_host, a, 0);
        else
            ok = fail(s->line, "bad host payload", NULL);
    } else if ((a->peer = peer_find(what)) >= 0) {
        ok = add_peer_action(s, at, a);
    } else {
        ok = fail(s->line, "unknown peer or statement", what);
    }
    if (!ok)
        free(a);
    return ok;
}

static bool add_peer(const statement_t *s)
{
    if (s->n < 2 ||
        !known_options(s, 2, " short  ext  rssi  channel  ack  ack_delay  cfo  pan  beacon "))
        return fail(s->line, "bad peer", NULL);
    const char *rssi = option(s, 2, "rssi"), *cfo = option(s, 2, "cfo"),
               *ext = option(s, 2, "ext");
    peer_cfg_t c = {
        .short_addr = (uint16_t)number(option(s, 2, "short"), 16, 0xFFFE),
        .ext_addr = ext ? strtoull(ext, NULL, 16) : 0,
        .rssi = rssi ? atoi(rssi) : -55,
        .ack = on_off(option(s, 2, "ack"), true),
        .ack_delay = (unsigned)number(option(s, 2, "ack_delay"), 10, ZB_TURNAROUND_US),
        .cfo = cfo ? atof(cfo) : 0,
        .pan = (uint16_t)number(option(s, 2, "pan"), 16, 0xFFFF),
        .beacon = on_off(option(s, 2, "beacon"), false),
    };
    const unsigned long channel = number(option(s, 2, "channel"), 10, 0);
    if (!channel_ok(channel))
        return fail(s->line, "peer needs channel=11..26", NULL);
    c.channel = (uint8_t)channel;
    snprintf(c.name, sizeof c.name, "%s", s->word[1]);
    return peer_add(&c) >= 0 || fail(s->line, "duplicate or too many peers", s->word[1]);
}

/* pass 0: peers and expectations; pass 1: actions. So an expectation is always in place before an
 * action of the same time. */
static bool load_pass(const char *path, int pass)
{
    FILE *f = fopen(path, "r");
    if (!f) {
        fprintf(stderr, "%s: %s\n", path, strerror(errno));
        return false;
    }
    bool ok = true;
    static statement_t s;
    for (s.line = 1; ok && fgets(s.text, sizeof s.text, f); s.line++) {
        char *hash = strchr(s.text, '#'), *save = NULL;
        if (hash)
            *hash = 0;
        s.n = 0;
        for (char *w = strtok_r(s.text, " \t\r\n", &save); w && s.n < WORDS;
             w = strtok_r(NULL, " \t\r\n", &save))
            s.word[s.n++] = w;
        if (s.n == 0)
            continue;
        if (strcmp(s.word[0], "peer") == 0)
            ok = pass != 0 || add_peer(&s);
        else if (strcmp(s.word[0], "at") == 0)
            ok = pass == (s.n > 2 && strcmp(s.word[2], "expect") == 0) || add_at(&s);
        else
            ok = fail(s.line, "unknown statement", s.word[0]);
    }
    fclose(f);
    return ok;
}

bool script_load(const char *path) { return load_pass(path, 0) && load_pass(path, 1); }
