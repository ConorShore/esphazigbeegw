// SPDX-License-Identifier: AGPL-3.0-or-later
/* Simulated clock, event list, random numbers, log. */
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

#include "sim.h"

typedef struct event {
    struct event *next;
    uint64_t at;
    sim_fn_t fn;
    void *ctx;
    uint64_t arg;
} event_t;

uint64_t sim_now;
bool sim_quit;
unsigned sim_failures;
static event_t *events, *spare;
static uint32_t rng = 1;
static FILE *log_file;

void sim_at(uint64_t at, sim_fn_t fn, void *ctx, uint64_t arg)
{
    event_t *e = spare;
    if (e)
        spare = e->next;
    else if (!(e = malloc(sizeof *e)))
        abort();
    if (at < sim_now)
        at = sim_now;
    event_t **p = &events;
    while (*p && (*p)->at <= at) /* events of the same time run in the order given */
        p = &(*p)->next;
    *e = (event_t){.next = *p, .at = at, .fn = fn, .ctx = ctx, .arg = arg};
    *p = e;
}

bool sim_next(uint64_t *at)
{
    if (events)
        *at = events->at;
    return events != NULL;
}

bool sim_step(void)
{
    event_t *e = events;
    if (!e)
        return false;
    events = e->next;
    if (e->at > sim_now)
        sim_now = e->at;
    const event_t run = *e;
    e->next = spare;
    spare = e;
    run.fn(run.ctx, run.arg);
    return true;
}

void sim_reset(void)
{
    while (events) {
        event_t *e = events;
        events = e->next;
        e->next = spare;
        spare = e;
    }
    sim_now = 0;
    rng = 1;
}

void sim_seed(uint32_t seed) { rng = seed ? seed : 1; }

uint32_t sim_rand(void)
{
    rng ^= rng << 13;
    rng ^= rng >> 17;
    rng ^= rng << 5;
    return rng;
}

double sim_gauss(void)
{
    const double u = (sim_rand() + 1.0) / 4294967297.0, v = sim_rand() / 4294967296.0;
    return sqrt(-2.0 * log(u)) * cos(6.283185307179586 * v);
}

bool sim_log_open(const char *path)
{
    log_file = path ? fopen(path, "w") : stderr;
    if (log_file)
        setvbuf(log_file, NULL, _IOLBF, 0);
    return log_file != NULL;
}

void sim_log(const char *fmt, ...)
{
    if (!log_file)
        return;
    fprintf(log_file, "%6llu.%06llu ", (unsigned long long)(sim_now / 1000000u),
            (unsigned long long)(sim_now % 1000000u));
    va_list ap;
    va_start(ap, fmt);
    vfprintf(log_file, fmt, ap);
    va_end(ap);
    fputc('\n', log_file);
}

const char *sim_hex(const uint8_t *d, size_t n)
{
    static char buf[4][1024];
    static unsigned k;
    char *s = buf[k++ % 4];
    size_t at = 0;
    s[0] = 0;
    for (size_t i = 0; i < n && at + 4 < sizeof buf[0]; i++)
        at += (size_t)snprintf(s + at, sizeof buf[0] - at, "%02x", d[i]);
    return s;
}
