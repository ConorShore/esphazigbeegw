// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * Source match: EVERY interleaving of one reader with a writer, at the granularity of atomic
 * operations. The sources are compiled in here with atomic_load/atomic_store replaced by versions
 * that hand control to a scheduler first. Both threads really run, but only one at a time, so each
 * schedule is reproducible. (All atomics are seq_cst, so interleavings are all there is.)
 *
 * Two updates are the least that can bring the writer back to the buffer the reader is about to
 * hold. The free-running threads of test_srcmatch.c practically never hit the windows tested here.
 */
#include "zb_srcmatch.h"
#include "zbtest.h"

#include <pthread.h>

static uint32_t hooked_load(_Atomic uint32_t *p);
static void hooked_store(_Atomic uint32_t *p, uint32_t x);
static bool hooked_load_bool(atomic_bool *p);
static void hooked_store_bool(atomic_bool *p, bool x);

#undef atomic_load
#undef atomic_store
#define atomic_load(p) _Generic((p), atomic_bool *: hooked_load_bool, default: hooked_load)(p)
#define atomic_store(p, x)                                                                         \
    _Generic((p), atomic_bool *: hooked_store_bool, default: hooked_store)((p), (x))
#include "../../../firmware/components/zb_mac/src/zb_srcmatch.c"

/* ---- scheduler --------------------------------------------------------------------------- */

enum { READER, WRITER };
#define MAX_STEPS 64u

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t turn_changed = PTHREAD_COND_INITIALIZER;
static int turn;
static bool finished[2];
static bool scheduling;
static _Thread_local int self;

/* The schedule: choice[d] is who does step d. Steps beyond `depth` go to the reader first. */
static uint8_t choice[MAX_STEPS];
static bool forced[MAX_STEPS]; /* the other thread had finished: no alternative */
static unsigned step_count, depth;

/** Called with the lock held by the running thread: choose who does the next step. */
static void pick_next(void)
{
    if (finished[READER] && finished[WRITER])
        return;
    if (step_count >= MAX_STEPS)
        abort();
    const unsigned d = step_count++;
    if (d >= depth) {
        choice[d] = READER;
        depth = d + 1;
    }
    forced[d] = finished[READER] || finished[WRITER];
    if (forced[d])
        choice[d] = finished[READER] ? WRITER : READER;
    turn = choice[d];
    pthread_cond_broadcast(&turn_changed);
}

/** Before every atomic operation: let the schedule decide who goes on. */
static void yield_point(void)
{
    if (!scheduling)
        return;
    pthread_mutex_lock(&lock);
    pick_next();
    while (turn != self)
        pthread_cond_wait(&turn_changed, &lock);
    pthread_mutex_unlock(&lock);
}

static void leave(void)
{
    pthread_mutex_lock(&lock);
    finished[self] = true;
    pick_next();
    pthread_mutex_unlock(&lock);
}

static uint32_t hooked_load(_Atomic uint32_t *p)
{
    yield_point();
    return atomic_load_explicit(p, memory_order_seq_cst);
}
static void hooked_store(_Atomic uint32_t *p, uint32_t x)
{
    yield_point();
    atomic_store_explicit(p, x, memory_order_seq_cst);
}
static bool hooked_load_bool(atomic_bool *p)
{
    yield_point();
    return atomic_load_explicit(p, memory_order_seq_cst);
}
static void hooked_store_bool(atomic_bool *p, bool x)
{
    yield_point();
    atomic_store_explicit(p, x, memory_order_seq_cst);
}

/* ---- scenarios ---------------------------------------------------------------------------- */

static zb_srcmatch_t m;
static void (*writer_script)(void);

static void *writer_main(void *arg)
{
    self = WRITER;
    pthread_mutex_lock(&lock);
    while (turn != WRITER)
        pthread_cond_wait(&turn_changed, &lock);
    pthread_mutex_unlock(&lock);
    writer_script();
    leave();
    return arg;
}

/** Run script against read() under every schedule; returns the number of schedules. */
static unsigned explore(void (*setup)(void), void (*script)(void), void (*read)(void))
{
    unsigned schedules = 0;
    writer_script = script;
    depth = 0;
    for (;;) {
        scheduling = false;
        setup();
        step_count = 0;
        finished[READER] = finished[WRITER] = false;
        turn = READER;
        self = READER;
        scheduling = true;
        pthread_t t;
        if (pthread_create(&t, NULL, writer_main, NULL) != 0)
            abort();
        read();
        leave();
        pthread_join(t, NULL);
        scheduling = false;
        schedules++;

        depth = step_count;
        while (depth > 0 && (forced[depth - 1] || choice[depth - 1] == WRITER))
            depth--;
        if (depth == 0)
            return schedules;
        choice[depth - 1] = WRITER;
    }
}

/* Table k holds { 0xAAAA, k }. The writer publishes 1, then 2; `begun` and `published` are
 * written by it between atomic steps, so the reader sees exact values. */
static unsigned begun, published;
static unsigned wrong;

static void put_table(uint16_t k)
{
    const uint16_t s[2] = {0xAAAA, k};
    const uint64_t e[2] = {0xAAAA, k};
    if (zb_srcmatch_update_short(&m, RCP_SRC_MATCH_REPLACE, s, 2) != RCP_OK ||
        zb_srcmatch_update_ext(&m, RCP_SRC_MATCH_REPLACE, e, 2) != RCP_OK)
        abort();
}

static void setup_enabled(void)
{
    zb_srcmatch_init(&m);
    put_table(100);
    zb_srcmatch_enable(&m, true);
    begun = published = 0;
}

static void two_short_updates(void)
{
    for (uint16_t k = 1; k <= 2; k++) {
        const uint16_t s[2] = {0xAAAA, k};
        begun = k;
        (void)zb_srcmatch_update_short(&m, RCP_SRC_MATCH_REPLACE, s, 2);
        published = k;
    }
}

static void two_ext_updates(void)
{
    for (uint16_t k = 1; k <= 2; k++) {
        const uint64_t e[2] = {0xAAAA, k};
        begun = k;
        (void)zb_srcmatch_update_ext(&m, RCP_SRC_MATCH_REPLACE, e, 2);
        published = k;
    }
}

static unsigned probe; /* which table's own entry is looked up */

/* A hit on k needs table k to have been active at some time during the lookup, a miss needs
 * another one. Table 0 of the script is the initial one, with entry 100. */
static void judge(bool hit, unsigned before, unsigned active_before)
{
    if (hit)
        wrong += probe > begun || probe < before;
    else /* no other table was ever active meanwhile */
        wrong += active_before == probe && begun == probe;
}

static void read_short(void)
{
    const unsigned before = published;
    judge(zb_srcmatch_pending_short(&m, (uint16_t)probe), before, before);
}
static void read_ext(void)
{
    const unsigned before = published;
    judge(zb_srcmatch_pending_ext(&m, probe), before, before);
}
/* Seen through the active index: an entry of a table that is filled but not yet published. */
static void read_unpublished(void)
{
    const bool hit = zb_srcmatch_pending_short(&m, 2);
    const uint32_t i = atomic_load_explicit(&m.shorts.active, memory_order_seq_cst);
    wrong += hit && m.shorts.addr[i][1] != 2;
}
static void read_common(void)
{
    wrong += !zb_srcmatch_pending_short(&m, 0xAAAA);
    wrong += !zb_srcmatch_pending_ext(&m, 0xAAAA);
}

TEST(every_interleaving_with_two_updates)
{
    unsigned n = 0;
    wrong = 0;
    for (probe = 1; probe <= 2; probe++) {
        n += explore(setup_enabled, two_short_updates, read_short);
        n += explore(setup_enabled, two_ext_updates, read_ext);
    }
    n += explore(setup_enabled, two_short_updates, read_unpublished);
    n += explore(setup_enabled, two_short_updates, read_common);
    CHECK_EQ(wrong, 0);
    CHECK(n > 1000);
    TRACE("%u schedules\n", n);
}

/* RESET(STACK) while a Data Request arrives: a listed child must never get pending = 0. */
static void clear_all(void) { zb_srcmatch_clear(&m); }
static void refill_and_enable(void)
{
    zb_srcmatch_enable(&m, false);
    put_table(1);
    zb_srcmatch_enable(&m, true);
}

TEST(every_interleaving_with_clear_and_enable)
{
    wrong = 0;
    unsigned n = explore(setup_enabled, clear_all, read_common);
    n += explore(setup_enabled, refill_and_enable, read_common);
    CHECK_EQ(wrong, 0);
    CHECK(n > 1000);
    TRACE("%u schedules\n", n);
}

ZBTEST_MAIN()
