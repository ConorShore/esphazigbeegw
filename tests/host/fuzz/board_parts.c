// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * Both files of firmware/components/board as they are, in one unit with the function that clears their state, as a
 * reset of the chip does. Two names occur in both files, so the second file gets others.
 */
#include "../../../firmware/components/board/src/board_uart.c"

#include <stdarg.h>
/* Says that it takes a format, which clang wants to know and GCC does not ask. */
__attribute__((format(printf, 1, 0))) static int log_vprintf(const char *format, va_list ap);
#define lock log_lock
#include "../../../firmware/components/board/src/board_log.c"
#undef lock

#include "idf_sim.h"

void board_parts_forget(void)
{
    memset(rx_ring, 0, sizeof rx_ring);
    memset(tx_ring, 0, sizeof tx_ring);
    atomic_store(&rx_head, 0);
    atomic_store(&rx_tail, 0);
    atomic_store(&tx_head, 0);
    atomic_store(&tx_tail, 0);
    memset(&stats, 0, sizeof stats);
    reader = NULL;
    handle = NULL;
    memset(ring, 0, sizeof ring);
    head = tail = dropped = lines = 0;
    refused = false;
}
