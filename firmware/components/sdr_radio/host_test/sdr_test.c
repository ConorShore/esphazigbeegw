/*
 * sdr_test.c - the real sdr_radio sources against a fake dump engine, DAC, air and scheduler.
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Checks logic and arithmetic: bank rotation and splits, ACK instant and frame-pending bit, multi-bank
 * frames, CSMA/ACK/retry wiring, scan, commands. The fake hardware does what we BELIEVE the real one
 * does, so nothing here proves hardware behaviour or real cycle costs.
 *
 * Every task is a thread with its own cycle clock; one runs at a time, always the one that is behind.
 */
#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "sdr_priv.h"
#include "zb_demod.h"

#undef zb_demod_feed
#undef zb_mod_patch
#undef zb_mod_render

#define US 240ull
#define CTRL 0x60033d5cu
#define DACR 0x60033d64u
#define USAGE SENSITIVE_INTERNAL_SRAM_USAGE_3_REG
#define FAIL(...) \
    do { \
        printf("FAIL line %d: ", __LINE__); \
        printf(__VA_ARGS__); \
        puts(""); \
        exit(1); \
    } while (0)
/* The text of a condition is an argument, never the format: it may contain a '%'. */
#define CHECK(c) do { if (!(c)) FAIL("%s ", #c); } while (0)
#define CHECK_MSG(c, ...) do { if (!(c)) { printf("FAIL line %d: %s ", __LINE__, #c); printf(__VA_ARGS__); \
                               printf("\n"); exit(1); } } while (0)

/* Stand-ins defined below. sdr_rt.c declares those of esp_sdr itself, so mock.h, which it includes, must not. */
extern bool esp_sdr_turn_retune;
extern uint32_t esp_sdr_turn_settle_us;
extern sdr_mutex_t esp_sdr_lock;
int esp_sdr_dac_begin(enum esp_sdr_rate r);
void esp_sdr_dac_end(void);
bool esp_sdr_rx_gain_refresh_after(uint32_t ms);
uint32_t cost_demod_feed(zb_demod_t *d, const uint32_t *w, uint32_t n, uint32_t first);
void cost_mod_patch(const zb_mod_t *m, uint32_t s, uint32_t n, uint32_t *b);
void cost_mod_render(const zb_mod_t *m, uint32_t pos, uint32_t *b, uint32_t n);

/* ---- scheduler ------------------------------------------------------------------------------- */

struct mock_task {
    const char *name;
    void (*fn)(void *);
    void *arg;
    uint64_t clock, wake;
    bool waiting, dead;
    uint32_t notified;
    uint64_t last_yield;
    pthread_cond_t cond;
};
static struct mock_task tasks[3];
static int ntasks;
static struct mock_task *running;
static __thread struct mock_task *self;
static pthread_mutex_t big = PTHREAD_MUTEX_INITIALIZER;

/* environment: DEMOD = cycles per sample, WAKE = us until a notified task on the other core runs */
static uint32_t demod_cost = 11, wake_us = 10;

static uint64_t ready_at(const struct mock_task *t)
{
    if (t->dead)
        return UINT64_MAX;
    return t->waiting && !t->notified ? t->wake : t->clock;
}
static void yield(void)
{
    struct mock_task *next = self;
    for (int k = 0; k < ntasks; k++)
        if (ready_at(&tasks[k]) < ready_at(next))
            next = &tasks[k];
    if (next == self)
        return;
    running = next;
    pthread_cond_signal(&next->cond);
    while (running != self)
        pthread_cond_wait(&self->cond, &big);
}
static void engine_run(void);
void mock_spend(uint32_t cycles)
{
    self->clock += cycles;
    if (self == &tasks[2])
        engine_run();
    if (self->clock - self->last_yield > 720 || self->last_yield > self->clock) {
        yield();
        self->last_yield = self->clock;
    }
}
static void *thread(void *p)
{
    self = p;
    pthread_mutex_lock(&big);
    while (running != self)
        pthread_cond_wait(&self->cond, &big);
    self->fn(self->arg);
    abort();
}
int xTaskCreatePinnedToCore(void (*fn)(void *), const char *name, uint32_t stack, void *arg, int prio,
                            TaskHandle_t *out, int core)
{
    (void)stack, (void)prio, (void)core;
    struct mock_task *t = &tasks[ntasks++];
    *t = (struct mock_task){.name = name, .fn = fn, .arg = arg, .clock = self->clock};
    pthread_cond_init(&t->cond, NULL);
    *out = t;
    pthread_t id;
    pthread_create(&id, NULL, thread, t);
    return pdPASS;
}
TaskHandle_t xTaskGetCurrentTaskHandle(void) { return self; }
uint32_t ulTaskNotifyTake(int clear, TickType_t ticks)
{
    (void)clear;
    self->wake = ticks == portMAX_DELAY ? UINT64_MAX : self->clock + ticks * 1000 * US;
    self->waiting = true;
    yield();
    self->waiting = false;
    if (!self->notified)
        self->clock = self->wake;
    const uint32_t n = self->notified;
    self->notified = 0;
    return n;
}
static void give(TaskHandle_t t)
{
    if (t->waiting && !t->notified && t->clock < self->clock + wake_us * US)
        t->clock = self->clock + wake_us * US;
    t->notified++;
}
void vTaskNotifyGiveFromISR(TaskHandle_t t, BaseType_t *w) { (void)w; give(t); }
int xTaskNotifyGive(TaskHandle_t t) { give(t); return 1; }
static uint32_t start_value;
int xTaskNotify(TaskHandle_t t, uint32_t v, int how) { (void)how; start_value = v; give(t); return 1; }
int xTaskNotifyWait(uint32_t a, uint32_t b, uint32_t *v, TickType_t ticks)
{
    (void)a, (void)b;
    const int r = ulTaskNotifyTake(1, ticks) != 0;
    *v = start_value;
    return r;
}
void vTaskDelay(TickType_t ticks) { mock_spend((uint32_t)(ticks * 1000 * US)); }
void vTaskDelete(TaskHandle_t t) { (void)t; FAIL("vTaskDelete"); }

/* ---- CPU ---------------------------------------------------------------------------------------- */

static uint32_t level;
uint32_t mock_intlevel(uint32_t l) { const uint32_t old = level; level = l; return old; }
uint32_t esp_cpu_get_cycle_count(void) { mock_spend(8); return (uint32_t)self->clock; }
void esp_rom_delay_us(uint32_t us) { mock_spend((uint32_t)(us * US)); }
int64_t esp_timer_get_time(void) { mock_spend(40); return (int64_t)(self->clock / US); }
uint32_t esp_random(void) { return 12345; }
int esp_efuse_mac_get_default(uint8_t *m) { memcpy(m, "\x02\x11\x22\x33\x44\x55", 6); return 0; } // NOLINT(bugprone-not-null-terminated-result): six octets, not a string
void esp_restart(void) { FAIL("restart"); }

/* ---- air ------------------------------------------------------------------------------------------- */

typedef struct {
    uint64_t start; /* cycle of chip 0 */
    int channel, amplitude;
    double cfo_hz;
    zb_mod_t mod;
} air_t;
#define AIR 64
static air_t air[AIR];
static unsigned air_n;
static zb_mod_wave_t air_wave;
static int channel_now = 11, carrier_amplitude; /* a constant carrier, for CCA */

static uint32_t last_len;
static uint64_t air_at(uint64_t start, const char *hex, int channel)
{
    uint8_t p[127];
    size_t n = 0;
    for (; hex[2 * n]; n++) {
        unsigned v;
        sscanf(hex + 2 * n, "%2x", &v);
        p[n] = (uint8_t)v;
    }
    n += 2;
    zb_psdu_set_fcs(p, n);
    air_t *a = &air[air_n++ % AIR];
    a->start = start;
    a->channel = channel;
    a->amplitude = 60;
    a->cfo_hz = 0;
    zb_mod_init(&a->mod, &air_wave, p, (uint8_t)n);
    last_len = (uint32_t)n;
    return start + a->mod.symbols * 16u * US; /* frame end */
}

static uint32_t noise_state = 1;
static int noise(void)
{
    noise_state = noise_state * 1664525u + 1013904223u;
    return (int)(noise_state >> 24) % 9 - 4;
}
static uint32_t air_sample(uint64_t t)
{
    int i = noise(), q = noise();
    if (carrier_amplitude) { /* +1 MHz */
        static const int c[16] = {100, 92, 71, 38, 0, -38, -71, -92, -100, -92, -71, -38, 0, 38, 71, 92};
        i += carrier_amplitude * c[(t / 15) & 15] / 100;
        q += carrier_amplitude * c[((t / 15) + 12) & 15] / 100;
    }
    for (unsigned k = 0; k < AIR; k++) {
        const air_t *a = &air[k];
        if (!a->mod.symbols || a->channel != channel_now || t < a->start)
            continue;
        const uint64_t pos = (t - a->start) / 6;
        if (pos >= zb_mod_samples(&a->mod))
            continue;
        uint32_t w;
        zb_mod_render(&a->mod, (uint32_t)pos, &w, 1);
        int x = ((int32_t)(w << 22) >> 22) * a->amplitude / 230;
        int y = ((int32_t)(w << 12) >> 22) * a->amplitude / 230;
        if (fpclassify(a->cfo_hz) != FP_ZERO) {
            const double turn = 2 * 3.14159265358979 * a->cfo_hz * (double)(t - a->start) / 240e6;
            const double re = x * cos(turn) - y * sin(turn), im = x * sin(turn) + y * cos(turn);
            x = (int)lround(re);
            y = (int)lround(im);
        }
        i += x;
        q += y;
    }
    return zb_port_rx_word(i, q, 64);
}

/* ---- dump engine ------------------------------------------------------------------------------------- */

uint32_t mock_banks[3 * 16384];
static uint32_t truth[16384]; /* what an ideal single ring would hold */
static uint32_t wrong_words;
static uint32_t usage_reg, usage_eff;
static uint64_t usage_at;
static bool capturing, dac_on, dac_done;
static uint64_t cap_next, dac_start, dac_triggered;
static uint32_t cap_pos, dac_count, dac_mode, dac_read, dac_bank;
static bool dac_session;

/* everything we transmitted: words with the cycle of the first one */
typedef struct {
    uint64_t start;
    uint32_t n;
    uint32_t w[16384];
} played_t;
#define PLAYED 256
static played_t *played;
static unsigned played_n;

static int bank_of(uint32_t usage)
{
    const uint32_t b = (usage >> 4) & 15;
    return b == 1 ? 0 : b == 2 ? 1 : b == 4 ? 2 : -1;
}
static void engine_run(void)
{
    const uint64_t now = self->clock;
    while (capturing && cap_next <= now) {
        if (usage_at && cap_next >= usage_at) {
            usage_eff = usage_reg;
            usage_at = 0;
        }
        const int b = bank_of(usage_eff);
        CHECK_MSG(b == 1 || b == 2, "capture into bank %d", b);
        mock_banks[(uint32_t)b * 16384u + cap_pos] = truth[cap_pos] = air_sample(cap_next);
        cap_pos = (cap_pos + 1) & 16383;
        cap_next += 15;
    }
    while (dac_on && dac_read < dac_count && dac_start + dac_read * 6ull <= now) {
        played_t *p = &played[played_n - 1];
        p->w[dac_read] = mock_banks[dac_bank * 16384 + dac_read];
        p->n = ++dac_read;
    }
    if (dac_on && dac_triggered && now >= dac_start + dac_count * 6ull)
        dac_done = true;
}
uint32_t mock_reg_read(uint32_t reg)
{
    mock_spend(24);
    if (reg == CTRL + 4)
        return cap_pos;
    if (reg == USAGE)
        return usage_reg;
    if (reg == DACR)
        return dac_mode | (dac_done ? BIT(18) : 0);
    FAIL("read %x", reg);
}
void mock_reg_write(uint32_t reg, uint32_t v)
{
    mock_spend(12);
    const uint64_t now = self->clock;
    if (reg == USAGE) {
        usage_reg = v;
        usage_at = now + 38; /* the switch lands a few samples later */
        if (!capturing) {
            usage_eff = v;
            usage_at = 0;
        }
    } else if (reg == CTRL) {
        CHECK_MSG(!v || !dac_session, "capture while transmitting");
        if (v && !capturing) {
            cap_next = now + 30;
            cap_pos = (cap_pos + 77) & 16383;
        }
        capturing = v != 0;
    } else if (reg == DACR) {
        if (!v) {
            dac_on = dac_done = false;
            dac_triggered = 0;
        } else if (!dac_on) {
            CHECK_MSG(dac_session, "DAC without front end");
            CHECK_MSG(level == 3, "interrupts on");
            dac_on = true;
            dac_start = now;
            dac_count = v & 16383;
            dac_read = 0;
            dac_bank = (uint32_t)bank_of(usage_reg);
            played_t *p = &played[played_n++ % PLAYED];
            CHECK_MSG(played_n <= PLAYED, "too many banks");
            p->start = now;
            p->n = 0;
        } else if (v & BIT(19)) {
            CHECK_MSG(now - dac_start >= 20 * US, "trigger too early");
            dac_triggered = now;
        }
        dac_mode = v & ~BIT(19);
    } else {
        CHECK(reg == 0x60033d90u && v == 0xc2040u);
    }
}

bool esp_sdr_turn_retune = true;
uint32_t esp_sdr_turn_settle_us;
sdr_mutex_t esp_sdr_lock;
static int tunes;
int esp_sdr_init(void) { mock_spend(1000); return 0; }
int esp_sdr_set_freq(uint32_t mhz)
{
    CHECK_MSG(!capturing && !level, "retune while capturing or masked");
    mock_spend(4000 * US);
    channel_now = (int)(mhz - 2405) / 5 + 11;
    tunes++;
    return 0;
}
int esp_sdr_rx_set_gain(int v) { return v == 64 ? 0 : -1; }
static int tx_step = -1;
int esp_sdr_tx_set_gain(int v) { CHECK_MSG(v <= 7, "step %d", v); tx_step = v; return 0; }
bool esp_sdr_rx_gain_refresh_after(uint32_t ms) { (void)ms; mock_spend(2000); return false; }
static uint32_t front_end_us = 80;
int esp_sdr_dac_begin(enum esp_sdr_rate r)
{
    (void)r;
    CHECK(!capturing && !dac_session);
    dac_session = true;
    mock_spend((uint32_t)(front_end_us * US));
    return 0;
}
void esp_sdr_dac_end(void)
{
    dac_session = dac_on = false;
    mock_spend(75 * US);
}

/* costs: a constant number of cycles per sample (more at a preamble is not modelled); 3.3 cycles per word */
uint32_t cost_demod_feed(zb_demod_t *d, const uint32_t *w, uint32_t n, uint32_t first)
{
    uint32_t k = 0;
    for (uint32_t j = 0; j < n; j++) /* every sample exactly once, none stale */
        if (w[j] != truth[(first + j) & 16383]) {
            wrong_words++;
            if (getenv("VERBOSE"))
                printf("  stale word %u of %u, bank %u ring %u at %.1f us\n", j, n, (unsigned)((w - mock_banks) / 16384), (first + j) & 16383, (double)self->clock / (double)US);
        }
    while (k < n) {
        const uint32_t m = n - k < 64 ? n - k : 64;
        mock_spend(m * demod_cost);
        const uint32_t used = zb_demod_feed(d, w + k, m, first + k);
        k += used;
        if (used < m)
            return k;
    }
    return n;
}
void cost_mod_patch(const zb_mod_t *m, uint32_t s, uint32_t n, uint32_t *b)
{
    mock_spend(n * 2300);
    zb_mod_patch(m, s, n, b);
}
void cost_mod_render(const zb_mod_t *m, uint32_t pos, uint32_t *b, uint32_t n)
{
    zb_mod_render(m, pos, b, n);
    for (uint32_t k = 0; k < n; k += 64)
        mock_spend(64 * 7 / 2);
}

/* ---- what we sent, decoded by a second receiver -------------------------------------------------- */

typedef struct {
    uint64_t start;
    uint8_t len;
    bool ok;
    uint8_t psdu[127];
} sent_t;
static sent_t dec;
static bool dec_event(void *ctx, const zb_demod_event_t *ev)
{
    (void)ctx;
    if (ev->kind == ZB_DEMOD_EV_END) {
        dec.len = ev->len;
        dec.ok = ev->fcs_ok;
        memcpy(dec.psdu, ev->psdu, ev->len);
    }
    return true;
}
static unsigned played_done;
/* Next transmission after the last one decoded; consecutive banks with short holes are one frame. */
static bool next_sent(sent_t *out)
{
    if (played_done == played_n)
        return false;
    static zb_demod_t d;
    zb_demod_init(&d, dec_event, NULL);
    memset(&dec, 0, sizeof dec);
    unsigned last = played_done + 1;
    while (last < played_n && played[last].start - (played[last - 1].start + played[last - 1].n * 6ull) < 10 * US)
        last++;
    const uint64_t begin = played[played_done].start;
    const played_t *e = &played[last - 1];
    const uint64_t end = e->start + e->n * 6ull;
    uint32_t s = 0;
    for (uint64_t t = begin - 6000; t < end + 6000; t += 15, s++) {
        int i = 0, q = 0;
        for (unsigned k = played_done; k < last; k++)
            if (t >= played[k].start && t < played[k].start + played[k].n * 6ull) {
                const uint32_t w = played[k].w[(t - played[k].start) / 6];
                i = ((int32_t)(w << 22) >> 22) / 3;
                q = ((int32_t)(w << 12) >> 22) / 3;
            }
        const uint32_t w = zb_port_rx_word(i + noise() / 2, q + noise() / 2, 64);
        zb_demod_feed(&d, &w, 1, s);
    }
    dec.start = begin;
    *out = dec;
    played_done = last;
    return true;
}
static void forget_sent(void) { played_done = played_n = 0; }

/* ---- host side ----------------------------------------------------------------------------------------- */

static rcp_radio_t radio;
#define R radio.ops
static rcp_rx_frame_t rx[64];
static rcp_tx_result_t res[64];
static unsigned rx_n, res_n, scan_n;
static int8_t scan_dbm;
static void cb_rx(void *c, const rcp_rx_frame_t *f) { (void)c; rx[rx_n++ % 64] = *f; }
static void cb_tx(void *c, const rcp_tx_result_t *r) { (void)c; res[res_n++ % 64] = *r; }
static void cb_scan(void *c, uint8_t ch, int8_t dbm) { (void)c; (void)ch; scan_n++; scan_dbm = dbm; }
static void cb_reset(void *c, rcp_reset_reason_t r) { (void)c; (void)r; FAIL("radio_reset"); }
static const rcp_radio_callbacks_t cbs = {cb_rx, cb_tx, cb_scan, cb_reset};

static void run_ms(unsigned ms)
{
    const uint64_t end = self->clock + ms * 1000 * US;
    while (self->clock < end) {
        ulTaskNotifyTake(1, 1);
        R->process(radio.ctx);
    }
}
static void start_over(void)
{
    rx_n = res_n = scan_n = 0;
    forget_sent();
}
static rcp_tx_request_t request(const char *hex, uint8_t tid)
{
    rcp_tx_request_t q = {.tid = tid, .channel = 15, .rx_channel_after = 15, .csma = true,
                          .max_backoffs = 4, .max_retries = 3, .tx_power_dbm = RCP_TX_POWER_DEFAULT};
    for (; hex[2 * q.len]; q.len++) {
        unsigned v;
        sscanf(hex + 2 * q.len, "%2x", &v);
        q.psdu[q.len] = (uint8_t)v;
    }
    q.len = (uint8_t)(q.len + 2);
    return q;
}
/* A peer that acknowledges: watch our transmissions and answer 192 us after they end. */
static void expect_ack(uint64_t end, uint8_t seq, bool fp, const char *what)
{
    sent_t s;
    CHECK_MSG(next_sent(&s), "%s: nothing sent", what);
    const double us = ((double)s.start - (double)end) / (double)US;
    if (*what)
        printf("  %-28s ACK at frame end + %.2f us\n", what, us);
    CHECK_MSG(s.ok && s.len == 5 && s.psdu[2] == seq, "%s: ok %d len %d seq %d", what, s.ok, s.len, s.psdu[2]);
    CHECK_MSG(((s.psdu[0] >> 4) & 1) == fp, "%s: fp", what);
    CHECK_MSG(us > 191 && us < 193, "%s", what);
}
static uint64_t soon(void) { return self->clock + 2000 * US + (uint64_t)(rand() % 1024) * 15; } // NOLINT(cert-msc30-c,cert-msc50-cpp): repeatable on purpose

#ifdef CONFIG_SDR_RADIO_LINK_EXP
#include "xp_cases.h"
#else
/* Until our first attempt of q has gone unanswered and the retry gap has begun; returns its start. */
static uint64_t into_gap(const rcp_tx_request_t *q)
{
    start_over();
    CHECK(!R->submit_tx(radio.ctx, q));
    while (!played_n) {
        ulTaskNotifyTake(1, 0);
        mock_spend(20 * US);
    }
    const uint64_t until = played[0].start + ((q->len + 6u) * 32u + 864u + 300u) * US;
    while (self->clock < until) {
        ulTaskNotifyTake(1, 0);
        mock_spend(20 * US);
    }
    return played[0].start;
}

/* The gap is waited like a backoff: we receive and acknowledge, a channel change waits for the end of the
 * frame, switching off aborts it. */
static void retry_gap(void)
{
    puts("retry gap");
    const uint32_t gap = 3000;
    sent_t s;
    sdr.tx.retry_gap_us = (uint16_t)gap; /* core 1 has nothing to send now */
    rcp_tx_request_t q = request("61887162103412000001020304", 4);

    const uint64_t first = into_gap(&q);
    const uint64_t end = air_at(self->clock + 100 * US, "6188a5621000003412010203", 15);
    run_ms(60);
    CHECK(res_n == 1 && res[0].status == RCP_TX_NO_ACK && res[0].attempts == 4 && rx_n == 1);
    CHECK(next_sent(&s) && s.start == first);
    expect_ack(end, 0xa5, false, "during the gap");
    uint64_t before = first;
    for (int k = 1; k < 4; k++) {
        CHECK(next_sent(&s) && s.ok && s.psdu[2] == 0x71 && s.len == q.len);
        const double more = (double)(s.start - before) / (double)US - (q.len + 6) * 32 - 864 - gap;
        CHECK_MSG(more >= 0 && more < 7 * 320 + 400, "attempt %d: %.1f us after the gap", k + 1, more);
        before = s.start;
    }
    CHECK(!next_sent(&s));

    (void)into_gap(&q); /* channel */
    CHECK(played_n == 2 && !R->set_channel(radio.ctx, 17) && channel_now == 17);
    run_ms(5);
    CHECK(res_n == 1 && res[0].status == RCP_TX_NO_ACK && res[0].attempts == 4 && res[0].channel == 15);
    for (int k = 0; k < 4; k++)
        CHECK(next_sent(&s) && s.ok);
    CHECK(!next_sent(&s) && !R->set_channel(radio.ctx, 15));

    (void)into_gap(&q); /* off */
    const uint64_t asked = self->clock;
    CHECK(!R->set_enabled(radio.ctx, false) && self->clock - asked < 1000 * US);
    run_ms(20);
    CHECK(res_n == 1 && res[0].status == RCP_TX_ABORTED && res[0].attempts == 1);
    CHECK(next_sent(&s) && !next_sent(&s));
    CHECK(!R->set_enabled(radio.ctx, true));
    run_ms(5);
    sdr.tx.retry_gap_us = CONFIG_SDR_RADIO_RETRY_GAP_US;
}
#endif

static void host(void *arg)
{
    (void)arg;
    int8_t dbm;
    uint64_t end;
    sent_t s;
    CHECK(sdr_radio_start(&radio, self));
    R->attach(radio.ctx, &cbs, NULL);
    CHECK(!R->reset(radio.ctx));
    CHECK(R->get_rssi(radio.ctx, &dbm) == RCP_ERR_INVALID_STATE);
    CHECK(!R->set_channel(radio.ctx, 15) && !R->set_pan_id(radio.ctx, 0x1062) &&
          !R->set_short_addr(radio.ctx, 0) && !R->set_enabled(radio.ctx, true) &&
          !R->set_rx_on(radio.ctx, true));
    run_ms(5);
    CHECK(!R->get_rssi(radio.ctx, &dbm));
    printf("noise reads %d dBm\n", dbm);
    CHECK(sdr.tx.retry_gap_us == CONFIG_SDR_RADIO_RETRY_GAP_US);
#ifdef CONFIG_SDR_RADIO_LINK_EXP
    xp_cases();
    if (CONFIG_SDR_RADIO_LINK_EXP_MODE == 1) { /* the cases below expect every ACK at 192 us */
        puts("PASS");
        exit(0);
    }
    const sdr_radio_diag_t before = sdr.diag; /* some of the cases above provoke errors */
#endif

    puts("receive");
    const struct { const char *hex; bool deliver, ack, fp; uint8_t seq; const char *what; } in[] = {
        {"61885a621000003412010203", true, true, false, 0x5a, "data to us"},
        {"63885b62100000341204", true, true, true, 0x5b, "data request"},
        {"41885c6210ffff341201", true, false, false, 0, "broadcast"},
        {"61885d62100700341201", false, false, false, 0, "to another"},
        {"61885e63100000341201", false, false, false, 0, "foreign PAN"},
        {"63c85e621000000807060504030201" "04", true, true, true, 0x5e, "data request, extended"},
        {"63885f62100000341204", true, true, true, 0x5f, "data request again"},
    };
    for (unsigned round = 0; round < 60; round++)
        for (unsigned k = 0; k < sizeof in / sizeof in[0]; k++) {
            start_over();
            end = air_at(soon(), in[k].hex, 15);
            run_ms(6);
            CHECK_MSG(rx_n == in[k].deliver, "%s: %u frames", in[k].what, rx_n);
            if (in[k].deliver) {
                CHECK(rx[0].len == last_len && !memcmp(rx[0].psdu, air[(air_n - 1) % AIR].mod.ppdu + 6, last_len));
                const double off = (double)rx[0].timestamp_us -
                                   (double)(end - (uint64_t)(last_len + 1) * 32 * US) / (double)US;
                CHECK_MSG(off > -2 && off < 2, "timestamp off by %.1f", off);
                CHECK_MSG((rx[0].flags == RCP_RX_FLAG_ACKED_FP) == (in[k].ack && in[k].fp), "flags");
                CHECK_MSG(rx[0].rssi_dbm > -85 && rx[0].rssi_dbm < -70, "rssi %d", rx[0].rssi_dbm);
            }
            if (in[k].ack)
                expect_ack(end, in[k].seq, in[k].fp, round ? "" : in[k].what);
            CHECK_MSG(!next_sent(&s), "%s: extra transmission", in[k].what);
        }

    puts("source match");
    const uint16_t child = 0x1234;
    CHECK(!R->src_match_enable(radio.ctx, true));
    start_over();
    end = air_at(soon(), "63886062100000341204", 15);
    run_ms(6);
    expect_ack(end, 0x60, false, "not in the table");
    CHECK(rx_n == 1 && rx[0].flags == 0);
    CHECK(!R->src_match_short(radio.ctx, RCP_SRC_MATCH_ADD, &child, 1));
    start_over();
    end = air_at(soon(), "63886162100000341204", 15);
    run_ms(6);
    expect_ack(end, 0x61, true, "in the table");

    puts("transmit, broadcast");
    char hex[300];
    for (unsigned n = 5; n <= 127; n += n < 40 ? 1 : 29) {
        strcpy(hex, "4188706210ffff0000");
        for (unsigned k = 9; k < n - 2; k++)
            sprintf(hex + 2 * k, "%02x", (k * 37 + n) & 255);
        if (n < 11) {
            strcpy(hex, "010070");
            sprintf(hex + 6, "%.*s", (int)(2 * (n - 5)), "aabbccddeeff");
        }
        start_over();
        rcp_tx_request_t q = request(hex, 3);
        CHECK_MSG(q.len == n, "%u %u", q.len, n);
        CHECK(!R->submit_tx(radio.ctx, &q));
        run_ms(20);
        CHECK_MSG(res_n == 1 && res[0].status == RCP_TX_OK && res[0].tid == 3 && res[0].attempts == 1, "%u octets: n %u status %d", n, res_n, res_n ? (int)res[0].status : -1);
        CHECK_MSG(next_sent(&s) && s.ok && s.len == n && !memcmp(s.psdu, q.psdu, n - 2), "%u octets not decoded (ok %d len %d)", n, s.ok, s.len);
        const double off = (double)res[0].timestamp_us - ((double)s.start / (double)US + 160);
        CHECK_MSG(off > -2 && off < 2, "timestamp %.1f", off);
        CHECK(!next_sent(&s));
    }

    puts("transmit, no ACK");
    start_over();
    rcp_tx_request_t q = request("61887162103412000001020304", 4);
    CHECK(!R->submit_tx(radio.ctx, &q));
    run_ms(60);
    CHECK_MSG(res_n == 1 && res[0].status == RCP_TX_NO_ACK && res[0].attempts == 4, "n %u st %d att %d", res_n, (int)res[0].status, res[0].attempts);
    for (int k = 0; k < 4; k++) {
        const uint64_t previous = s.start;
        CHECK(next_sent(&s) && s.ok && s.psdu[2] == 0x71);
        const double more = (double)(s.start - previous) / (double)US - (q.len + 6) * 32 - 864 - sdr.tx.retry_gap_us;
        CHECK_MSG(!k || (more >= 0 && more < 7 * 320 + 400), "attempt %d: %.1f us", k + 1, more);
    }

    puts("transmit, acknowledged");
    for (unsigned k = 0; k < 20; k++) {
        start_over();
        q.psdu[2] = (uint8_t)(0x80 + k);
        CHECK(!R->submit_tx(radio.ctx, &q));
        while (!played_n) {
            ulTaskNotifyTake(1, 0);
            mock_spend(20 * US);
        }
        char ack[8];
        sprintf(ack, "%02x00%02x", k & 1 ? 0x12u : 0x02u, 0x80 + k);
        air_at(played[0].start + (13 + 2 + 6) * 32 * US + (192 + k % 12) * US, ack, 15);
        run_ms(8);
        CHECK_MSG(res_n == 1 && res[0].status == RCP_TX_OK && res[0].acked && res[0].attempts == 1 &&
              res[0].ack_fp == (k & 1) && res[0].ack_seq == 0x80 + k, "n %u st %d att %d", res_n, (int)res[0].status, res[0].attempts);
        CHECK(!rx_n);
    }

    puts("polls while frames are queued");
    unsigned acks = 0, ours = 0, polls = 0;
    CHECK(!R->src_match_enable(radio.ctx, false));
    for (unsigned k = 0; k < 40; k++) {
        start_over();
        end = air_at(self->clock + (200 + 97 * k) * US, "63889962100000341204", 15);
        if (getenv("VERBOSE"))
            printf("  poll %u ends at %.1f us\n", k, (double)end / (double)US);
        rcp_tx_request_t b = request("4188726210ffff00000102030405060708090a0b0c0d0e0f", 5);
        CHECK(!R->submit_tx(radio.ctx, &b));
        run_ms(12);
        CHECK(res_n == 1);
        CHECK(!R->submit_tx(radio.ctx, &b));
        run_ms(12);
        CHECK(res_n == 2);
        if (getenv("VERBOSE"))
            printf("  poll %u: sfd %u windows %u\n", k, sdr.diag.sfd, sdr.diag.windows);
        bool overlap = false, acked = false;
        while (next_sent(&s)) {
            CHECK(s.ok);
            if (getenv("VERBOSE"))
                printf("  poll %u: sent %d octets at poll end %+.1f us\n", k, s.len,
                       ((double)s.start - (double)end) / (double)US);
            if (s.len == 5) {
                acks++;
                acked = true;
                const double us = ((double)s.start - (double)end) / (double)US;
                CHECK_MSG(us > 191 && us < 293, "ACK at %.1f", us);
                CHECK(s.psdu[0] == 0x12);
            } else {
                ours++;
                if (s.start < end && s.start + 1500 * US > end - 576 * US)
                    overlap = true;
            }
        }
        polls++;
        if (!acked && !overlap)
            printf("  windows %u sfd %u good %u bad %u supp %u aborted %u rx %u\n", sdr.diag.windows, sdr.diag.sfd, sdr.stats.rx_good, sdr.stats.rx_bad_fcs, sdr.stats.ack_suppressed, sdr.diag.aborted, rx_n);
        CHECK_MSG(acked || overlap, "poll %u neither acknowledged nor hidden by our own frame", k);
    }
    printf("  %u polls, %u acknowledged, %u frames sent\n", polls, acks, ours);

    puts("busy channel");
    start_over();
    carrier_amplitude = 100;
    run_ms(2);
    CHECK(!R->get_rssi(radio.ctx, &dbm));
    printf("  carrier reads %d dBm\n", dbm);
    CHECK(!R->submit_tx(radio.ctx, &q));
    run_ms(200);
    CHECK_MSG(res_n == 1 && res[0].status == RCP_TX_CCA_FAILURE && res[0].attempts == 0, "n %u st %d", res_n, (int)res[0].status);
    CHECK(!played_n);
    carrier_amplitude = 0;

    puts("energy scan");
    start_over();
    CHECK(!R->energy_scan(radio.ctx, 20, 50));
    CHECK(R->set_channel(radio.ctx, 16) == RCP_ERR_INVALID_STATE);
    CHECK(R->energy_scan(radio.ctx, 20, 50) == RCP_ERR_INVALID_STATE);
    air_at(self->clock + 30000 * US, "4188706210ffff000001020304", 20);
    CHECK(R->submit_tx(radio.ctx, &(rcp_tx_request_t){0}) == RCP_ERR_INVALID_ARG);
    run_ms(80);
    printf("  %d dBm\n", scan_dbm);
    CHECK(scan_n == 1 && scan_dbm > -85 && scan_dbm < -70 && channel_now == 15);
    CHECK(!R->energy_scan(radio.ctx, 21, 60000));
    run_ms(20);
    CHECK(!R->set_enabled(radio.ctx, false)); /* cancels it */
    CHECK(!R->set_enabled(radio.ctx, true));
    run_ms(20);
    CHECK(scan_n == 1 && channel_now == 15);

    puts("commands");
    start_over();
    q.max_retries = 0;
    for (uint8_t k = 0; k < 14; k++) {
        q.tid = k;
        CHECK(!R->submit_tx(radio.ctx, &q));
    }
    CHECK(R->submit_tx(radio.ctx, &q) == RCP_ERR_NO_MEM);
    run_ms(5);
    CHECK(!R->set_channel(radio.ctx, 17) && channel_now == 17);
    run_ms(5);
    CHECK(!R->set_enabled(radio.ctx, false));
    run_ms(2);
    CHECK_MSG(res_n == 14, "%u", res_n);
    for (uint8_t k = 0; k < 14; k++)
        CHECK(res[k].tid == k);
    CHECK(res[13].status == RCP_TX_ABORTED);
    CHECK(R->submit_tx(radio.ctx, &q) == RCP_ERR_INVALID_STATE);
    CHECK(!R->set_channel(radio.ctx, 15) && !R->set_enabled(radio.ctx, true));

    puts("off-channel frame, pause, reset");
    start_over();
    q = request("4188706210ffff0000aabb", 7);
    q.channel = 20;
    CHECK(!R->submit_tx(radio.ctx, &q));
    run_ms(20);
    CHECK(res_n == 1 && res[0].status == RCP_TX_OK && channel_now == 15);
    CHECK(sdr_radio_pause() && !capturing && !level);
    run_ms(20);
    CHECK(!capturing);
    sdr_radio_resume();
    start_over();
    end = air_at(soon(), "6188a1621000003412010203", 15);
    run_ms(6);
    CHECK(rx_n == 1);
    expect_ack(end, 0xa1, false, "after a pause");
    CHECK(!R->submit_tx(radio.ctx, &q));
    CHECK(!R->reset(radio.ctx));
    start_over();
    run_ms(20);
    CHECK(!res_n && !played_n && !capturing);

    puts("slow front end: late ACK, then none");
    CHECK(!R->set_channel(radio.ctx, 15) && !R->set_pan_id(radio.ctx, 0x1062) &&
          !R->set_short_addr(radio.ctx, 0) && !R->set_enabled(radio.ctx, true) &&
          !R->set_rx_on(radio.ctx, true));
    rcp_radio_stats_t a, b;
    R->get_stats(radio.ctx, &a);
    front_end_us = 230;
    start_over();
    end = air_at(soon(), "6188a2621000003412010203", 15);
    run_ms(6);
    CHECK(rx_n == 1 && next_sent(&s) && s.ok && s.start > end + 192 * US);
    front_end_us = 400;
    start_over();
    (void)air_at(soon(), "6388a362100000341204", 15);
    run_ms(6);
    CHECK(rx_n == 1 && !rx[0].flags && !next_sent(&s));
    R->get_stats(radio.ctx, &b);
    CHECK(b.ack_late == a.ack_late + 1 && b.ack_suppressed == a.ack_suppressed + 1);

    puts("long idle, across a wrap of the 32-bit cycle counter");
    front_end_us = 80;
    run_ms(19000);
    start_over();
    end = air_at(soon(), "6188a4621000003412010203", 15);
    run_ms(6);
    CHECK(rx_n == 1);
    expect_ack(end, 0xa4, false, "after 19 s");
#ifndef CONFIG_SDR_RADIO_LINK_EXP
    retry_gap();
#endif

    sdr_radio_diag_t d;
    sdr_radio_get_diag(&d);
#ifdef CONFIG_SDR_RADIO_LINK_EXP
    CHECK(before.tx_dac_fault == 0 && before.ack_not_staged == 0);
#endif
    printf("stale or misplaced words fed: %u\n", wrong_words);
    printf("windows %u blocks %u late %u lag %u seam %u stalls %u gain %u unstaged %u render late %u max %u "
           "overruns %u block max %u job overflow %u timeouts %u\n", d.windows, d.blocks, d.late_blocks,
           d.lag_max, d.seam_bad, d.capture_stalls, d.gain_lost, d.ack_not_staged, d.tx_render_late,
           d.tx_render_max, b.rx_overruns, b.block_cycles_max, d.job_overflow, d.cmd_timeouts);
    printf("ACK slack bins:");
    for (unsigned k = 0; k < SDR_SLACK_BINS; k++)
        printf(" %u", d.ack_slack[k]);
    puts("");
    CHECK(!wrong_words && !d.seam_bad && !d.capture_stalls && !d.gain_lost && !d.ack_not_staged && !d.tx_render_late &&
          !b.rx_overruns && !d.job_overflow && !d.cmd_timeouts && !d.result_overflow && !d.tx_dac_fault);
    puts("PASS");
    exit(0);
}

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    const char *demod = getenv("DEMOD"), *wake = getenv("WAKE");
    if (demod)
        demod_cost = (uint32_t)atoi(demod);
    if (wake)
        wake_us = (uint32_t)atoi(wake);
    played = calloc(PLAYED, sizeof *played);
    zb_mod_wave_init(&air_wave, 230, false, NULL);
    tasks[0] = (struct mock_task){.name = "host", .fn = host};
    pthread_cond_init(&tasks[0].cond, NULL);
    ntasks = 1;
    running = &tasks[0];
    (void)thread(&tasks[0]);
}
