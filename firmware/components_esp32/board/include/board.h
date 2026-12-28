/*
 * board.h - ESP32-DevKitC-V4 (ESP32-WROOM-32E): the interface of the S3 board with this board's pins.
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef BOARD_ESP32_H
#define BOARD_ESP32_H

#include "../../../components/board/include/board.h"

/* CP2102N USB-UART bridge on UART0. Its DTR/RTS drive the reset and boot circuit: there is no flow control. */
#undef BOARD_UART_TX_GPIO
#undef BOARD_UART_RX_GPIO
#define BOARD_UART_TX_GPIO 1
#define BOARD_UART_RX_GPIO 3

#endif /* BOARD_ESP32_H */
