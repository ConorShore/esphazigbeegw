/*
 * board.h - Waveshare ESP32-S3-LCD-1.28: pins, UART0 byte transport, log ring.
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef BOARD_H
#define BOARD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

/* CH343P USB-UART bridge. Its DTR/RTS drive the reset and boot circuit: there is no flow control. */
#define BOARD_UART_TX_GPIO 43
#define BOARD_UART_RX_GPIO 44

/* ---- UART0 --------------------------------------------------------------------------------- */

#define BOARD_UART_RX_RING 4096u
#define BOARD_UART_TX_RING 4096u
/** An unsolicited write that would leave less than this free is refused (see spinel_write_t). */
#define BOARD_UART_TX_RESERVE 1024u

typedef struct {
    uint32_t rx_bytes;
    uint32_t tx_bytes;
    uint32_t rx_ring_full; /**< Octets lost because the host task was too slow. */
    uint32_t rx_fifo_ovf;  /**< Hardware FIFO overflows: the interrupt was too late. */
    uint32_t rx_line_err;  /**< Framing and parity errors. */
    uint32_t tx_refused;   /**< Writes refused for lack of space. */
} board_uart_stats_t;

/**
 * Take over UART0, 8N1, CONFIG_BOARD_UART_BAUD, no flow control. The interrupt is allocated on the
 * calling core (must be 0) and runs from IRAM.
 * @param wake notified when octets have arrived
 */
bool board_uart_start(TaskHandle_t wake);

/** Copy up to cap received octets. Never blocks. Only one task may read. */
size_t board_uart_read(uint8_t *dst, size_t cap);

/** All or nothing, never blocks. Signature of spinel_write_t. Only one task may write. */
bool board_uart_write(void *ctx, const uint8_t *data, size_t len, bool solicited);

/** Wait until everything has left the pin, at most ms milliseconds. */
void board_uart_flush(uint32_t ms);

void board_uart_get_stats(board_uart_stats_t *out);

/* ---- log ring -------------------------------------------------------------------------------- */

/**
 * Send ESP_LOGx and the ROM/PHY printf channel to a RAM ring instead of a console. Call first thing in
 * app_main. When the ring is full, new text is dropped and counted.
 */
void board_log_start(void);

/** Next complete line, without line end and color codes; false if there is none. One reader. */
bool board_log_line(char *dst, size_t cap);

uint32_t board_log_dropped(void);

#endif /* BOARD_H */
