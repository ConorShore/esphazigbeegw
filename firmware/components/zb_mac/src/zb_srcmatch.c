// SPDX-License-Identifier: AGPL-3.0-or-later
/* Source-match tables. Contract and algorithm: zb_srcmatch.h. */
#include "zb_srcmatch.h"

#include <string.h>

#define NOBODY 3u /* value of `reading` when the reader holds no buffer */

void zb_srcmatch_init(zb_srcmatch_t *m)
{
    atomic_init(&m->enabled, false);
    atomic_init(&m->shorts.active, 0);
    atomic_init(&m->shorts.reading, NOBODY);
    atomic_init(&m->exts.active, 0);
    atomic_init(&m->exts.reading, NOBODY);
    for (unsigned i = 0; i < 3; i++) {
        m->shorts.count[i] = 0;
        m->exts.count[i] = 0;
    }
}

void zb_srcmatch_enable(zb_srcmatch_t *m, bool on) { atomic_store(&m->enabled, on); }

void zb_srcmatch_clear(zb_srcmatch_t *m)
{
    zb_srcmatch_enable(m, false);
    (void)zb_srcmatch_update_short(m, RCP_SRC_MATCH_REPLACE, NULL, 0);
    (void)zb_srcmatch_update_ext(m, RCP_SRC_MATCH_REPLACE, NULL, 0);
}

/** Writer: a buffer that is neither published nor held by the reader. */
static uint32_t free_buffer(uint32_t active, uint32_t reading)
{
    uint32_t i = 0;
    while (i == active || i == reading)
        i++;
    return i;
}

/** Reader: hold the published buffer. */
static uint32_t acquire(_Atomic uint32_t *active, _Atomic uint32_t *reading)
{
    uint32_t i;
    do {
        i = atomic_load(active);
        atomic_store(reading, i);
    } while (atomic_load(active) != i);
    return i;
}

/*
 * The two tables differ only in the entry type. An update is prepared completely in the free
 * buffer; returning early therefore changes nothing. REMOVE looks for missing entries in the
 * published table, so that an address listed twice is not an error.
 */
/* NOLINTBEGIN(bugprone-macro-parentheses): the arguments are types and part of a name */
#define DEFINE_TABLE(kind, table_t, entry_t)                                                       \
    static size_t find_##kind(const entry_t *addr, size_t count, entry_t x)                        \
    {                                                                                              \
        size_t i = 0;                                                                              \
        while (i < count && addr[i] != x)                                                          \
            i++;                                                                                   \
        return i;                                                                                  \
    }                                                                                              \
                                                                                                   \
    static rcp_err_t update_##kind(table_t *t, rcp_src_match_op_t op, const entry_t *list,         \
                                   size_t n)                                                       \
    {                                                                                              \
        const uint32_t old = atomic_load(&t->active);                                              \
        const uint32_t new = free_buffer(old, atomic_load(&t->reading));                           \
        entry_t *const addr = t->addr[new];                                                        \
        size_t count = 0;                                                                          \
        if (op != RCP_SRC_MATCH_REPLACE) {                                                         \
            count = t->count[old];                                                                 \
            memcpy(addr, t->addr[old], count * sizeof *addr);                                      \
        }                                                                                          \
        for (size_t k = 0; k < n; k++) {                                                           \
            const size_t at = find_##kind(addr, count, list[k]);                                   \
            if (op == RCP_SRC_MATCH_REMOVE) {                                                      \
                if (at < count)                                                                    \
                    addr[at] = addr[--count];                                                      \
                else if (find_##kind(t->addr[old], t->count[old], list[k]) == t->count[old])       \
                    return RCP_ERR_NOT_FOUND;                                                      \
            } else if (at == count) {                                                              \
                if (count == RCP_SRC_MATCH_MAX)                                                    \
                    return RCP_ERR_NO_MEM;                                                         \
                addr[count++] = list[k];                                                           \
            }                                                                                      \
        }                                                                                          \
        t->count[new] = (uint16_t)count;                                                           \
        atomic_store(&t->active, new);                                                             \
        return RCP_OK;                                                                             \
    }                                                                                              \
                                                                                                   \
    static bool contains_##kind(table_t *t, entry_t x)                                             \
    {                                                                                              \
        const uint32_t i = acquire(&t->active, &t->reading);                                       \
        const size_t count = t->count[i];                                                          \
        const bool hit = find_##kind(t->addr[i], count, x) < count;                                \
        atomic_store(&t->reading, NOBODY);                                                         \
        return hit;                                                                                \
    }

/* NOLINTEND(bugprone-macro-parentheses) */
DEFINE_TABLE(short, zb_srcmatch_short_t, uint16_t)
DEFINE_TABLE(ext, zb_srcmatch_ext_t, uint64_t)

rcp_err_t zb_srcmatch_update_short(zb_srcmatch_t *m, rcp_src_match_op_t op, const uint16_t *list,
                                   size_t n)
{
    return update_short(&m->shorts, op, list, n);
}

rcp_err_t zb_srcmatch_update_ext(zb_srcmatch_t *m, rcp_src_match_op_t op, const uint64_t *list,
                                 size_t n)
{
    return update_ext(&m->exts, op, list, n);
}

/*
 * `enabled` is read before AND after a search. Before: tables may be filled just before enabling.
 * After a miss: zb_srcmatch_clear may have emptied the table meanwhile, but then it has disabled
 * matching first, and the answer must be the one for "disabled".
 */
bool zb_srcmatch_pending_short(zb_srcmatch_t *m, uint16_t addr)
{
    return !atomic_load(&m->enabled) || contains_short(&m->shorts, addr) ||
           !atomic_load(&m->enabled);
}

bool zb_srcmatch_pending_ext(zb_srcmatch_t *m, uint64_t addr)
{
    return !atomic_load(&m->enabled) || contains_ext(&m->exts, addr) || !atomic_load(&m->enabled);
}

bool zb_srcmatch_pending_none(zb_srcmatch_t *m) { return !atomic_load(&m->enabled); }
