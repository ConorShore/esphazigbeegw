// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * zb_srcmatch.h - which children have data waiting: the frame-pending decision for ACKs to MAC
 * Data Requests.
 *
 *   disabled (reset state): pending is always 1. zigbee-on-host relies on this.
 *   enabled: pending is 1 only if the source address is in the table of its kind.
 *
 * Threads: ONE writer (host task, core 0) and ONE reader (radio loop, core 1). Neither blocks.
 *
 * Atomic replacement (normative algorithm): each table has three buffers. `active` is the
 * published index, `reading` the index the reader holds (3 = none).
 *   reader: do { i = load(active); store(reading, i); } while (load(active) != i);
 *           search buffer i;  store(reading, 3)
 *   writer: pick a buffer that is neither active nor `reading`, fill it, store(active, it).
 * `active` and `reading` use memory_order_seq_cst. The reader retries only if a publication
 * lands between two adjacent loads, and the writer always finds a free buffer.
 */
#ifndef ZB_SRCMATCH_H
#define ZB_SRCMATCH_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "rcp_radio.h"

typedef struct {
    _Atomic uint32_t active;
    _Atomic uint32_t reading;
    uint16_t count[3];
    uint16_t addr[3][RCP_SRC_MATCH_MAX];
} zb_srcmatch_short_t;

typedef struct {
    _Atomic uint32_t active;
    _Atomic uint32_t reading;
    uint16_t count[3];
    uint64_t addr[3][RCP_SRC_MATCH_MAX];
} zb_srcmatch_ext_t;

/** About 2 KiB; internal RAM. Private fields. */
typedef struct {
    _Atomic bool enabled;
    zb_srcmatch_short_t shorts;
    zb_srcmatch_ext_t exts;
} zb_srcmatch_t;

/** Disabled, both tables empty. Before the reader starts. */
void zb_srcmatch_init(zb_srcmatch_t *m);

/** Writer: same as init, but safe while the reader runs. Disables BEFORE emptying. */
void zb_srcmatch_clear(zb_srcmatch_t *m);

/** Writer. */
void zb_srcmatch_enable(zb_srcmatch_t *m, bool on);

/**
 * Writer. Semantics and errors as rcp_radio_ops_t.src_match_short / src_match_ext. Duplicates
 * in the list are stored once. An error leaves the table unchanged. list may be NULL if n == 0.
 */
rcp_err_t zb_srcmatch_update_short(zb_srcmatch_t *m, rcp_src_match_op_t op, const uint16_t *list,
                                   size_t n);
rcp_err_t zb_srcmatch_update_ext(zb_srcmatch_t *m, rcp_src_match_op_t op, const uint64_t *list,
                                 size_t n);

/** Reader, HOT (under 5 us at full tables): pending bit for a Data Request from this source. */
bool zb_srcmatch_pending_short(zb_srcmatch_t *m, uint16_t addr);
bool zb_srcmatch_pending_ext(zb_srcmatch_t *m, uint64_t addr);
/** Reader: Data Request without a source address: 1 when disabled, 0 when enabled. */
bool zb_srcmatch_pending_none(zb_srcmatch_t *m);

#endif /* ZB_SRCMATCH_H */
