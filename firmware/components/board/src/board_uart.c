/*
 * board_uart.c - UART0 between two byte rings and an IRAM interrupt handler.
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Own handler instead of uart_driver_install(): writes must be all or nothing with an exact free
 * count, and nothing may block. The driver is used for clock, pins and format only. The FIFO holds
 * 128 octets, 1.4 ms at 921600; the handler is due after 48 (0.5 ms) or 4 idle characters.
 */
#include <stdatomic.h>
#include <string.h>

#include "driver/uart.h"
#include "esp_attr.h"
#include "esp_intr_alloc.h"
#include "esp_rom_serial_output.h"
#include "esp_rom_sys.h"
#include "hal/uart_ll.h"
#include "soc/interrupts.h"
#include "soc/soc_caps.h"

#include "board.h"

#define HW UART_LL_GET_HW(UART_NUM_0)
#define FIFO 128u
#define RX_FULL 48u
#define TX_EMPTY 40u /* 0.4 ms of data left when the refill interrupt comes */
#define RX_INTS (UART_INTR_RXFIFO_FULL | UART_INTR_RXFIFO_TOUT | UART_INTR_RXFIFO_OVF | \
                 UART_INTR_FRAM_ERR | UART_INTR_PARITY_ERR)

_Static_assert((BOARD_UART_RX_RING & (BOARD_UART_RX_RING - 1u)) == 0, "power of two");
_Static_assert((BOARD_UART_TX_RING & (BOARD_UART_TX_RING - 1u)) == 0, "power of two");

static uint8_t rx_ring[BOARD_UART_RX_RING], tx_ring[BOARD_UART_TX_RING];
static _Atomic uint32_t rx_head, rx_tail, tx_head, tx_tail; /* free running */
static board_uart_stats_t stats;
static TaskHandle_t reader;
static intr_handle_t handle;
static portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED; /* interrupt enable register */

static IRAM_ATTR void isr(void *arg)
{
    (void)arg;
    BaseType_t yield = pdFALSE;
    uart_dev_t *const hw = HW;
    const uint32_t why = uart_ll_get_intsts_mask(hw);
    uint8_t tmp[FIFO];

    if (why & RX_INTS) {
        if (why & UART_INTR_RXFIFO_OVF)
            stats.rx_fifo_ovf++;
        if (why & (UART_INTR_FRAM_ERR | UART_INTR_PARITY_ERR))
            stats.rx_line_err++;
        uint32_t n = uart_ll_get_rxfifo_len(hw);
        if (n > sizeof tmp)
            n = sizeof tmp;
        uart_ll_read_rxfifo(hw, tmp, n);
        uint32_t h = atomic_load_explicit(&rx_head, memory_order_relaxed);
        const uint32_t space = BOARD_UART_RX_RING -
                               (h - atomic_load_explicit(&rx_tail, memory_order_acquire));
        if (n > space) { /* HDLC drops the damaged frame */
            stats.rx_ring_full += n - space;
            n = space;
        }
        for (uint32_t k = 0; k < n; k++)
            rx_ring[h++ & (BOARD_UART_RX_RING - 1u)] = tmp[k];
        stats.rx_bytes += n;
        atomic_store_explicit(&rx_head, h, memory_order_release);
        /* Cleared after reading: the FIFO is below its threshold only now. */
        uart_ll_clr_intsts_mask(hw, why & RX_INTS);
        if (n && reader)
            vTaskNotifyGiveFromISR(reader, &yield);
    }
    if (why & UART_INTR_TXFIFO_EMPTY) {
        uint32_t t = atomic_load_explicit(&tx_tail, memory_order_relaxed);
        const uint32_t have = atomic_load_explicit(&tx_head, memory_order_acquire) - t;
        const uint32_t space = uart_ll_get_txfifo_len(hw); /* free places, despite the name */
        uint32_t n = have < space ? have : space;
        if (n > sizeof tmp)
            n = sizeof tmp;
        for (uint32_t k = 0; k < n; k++)
            tmp[k] = tx_ring[t++ & (BOARD_UART_TX_RING - 1u)];
        uart_ll_write_txfifo(hw, tmp, n);
        stats.tx_bytes += n;
        atomic_store_explicit(&tx_tail, t, memory_order_release);
        uart_ll_clr_intsts_mask(hw, UART_INTR_TXFIFO_EMPTY);
        if (n == have) {
            portENTER_CRITICAL_ISR(&lock);
            /* The writer enables it again after advancing tx_head, under the same lock. */
            if (atomic_load_explicit(&tx_head, memory_order_acquire) == t)
                uart_ll_disable_intr_mask(hw, UART_INTR_TXFIFO_EMPTY);
            portEXIT_CRITICAL_ISR(&lock);
        }
    }
    if (yield)
        portYIELD_FROM_ISR();
}

bool board_uart_start(TaskHandle_t wake)
{
    const uart_config_t cfg = {
        .baud_rate = CONFIG_BOARD_UART_BAUD,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    reader = wake;
    /* What the ROM printed at 115200 must be out before the speed changes. */
    esp_rom_output_tx_wait_idle(0);
    if (uart_param_config(UART_NUM_0, &cfg) != ESP_OK ||
        uart_set_pin(UART_NUM_0, BOARD_UART_TX_GPIO, BOARD_UART_RX_GPIO, UART_PIN_NO_CHANGE,
                     UART_PIN_NO_CHANGE) != ESP_OK)
        return false;
    uart_dev_t *const hw = HW;
    uart_ll_disable_intr_mask(hw, UINT32_MAX);
    uart_ll_rxfifo_rst(hw);
    uart_ll_set_rxfifo_full_thr(hw, RX_FULL);
    uart_ll_set_txfifo_empty_thr(hw, TX_EMPTY);
    uart_ll_set_rx_tout(hw, 4 * 10); /* in bit times on the S3 */
    uart_ll_clr_intsts_mask(hw, UINT32_MAX);
    if (esp_intr_alloc(ETS_UART0_INTR_SOURCE, ESP_INTR_FLAG_IRAM | ESP_INTR_FLAG_LEVEL3, isr, NULL,
                       &handle) != ESP_OK)
        return false;
    uart_ll_ena_intr_mask(hw, RX_INTS);
    return true;
}

size_t board_uart_read(uint8_t *dst, size_t cap)
{
    uint32_t t = atomic_load_explicit(&rx_tail, memory_order_relaxed);
    const uint32_t have = atomic_load_explicit(&rx_head, memory_order_acquire) - t;
    const size_t n = have < cap ? have : cap;
    for (size_t k = 0; k < n; k++)
        dst[k] = rx_ring[t++ & (BOARD_UART_RX_RING - 1u)];
    atomic_store_explicit(&rx_tail, t, memory_order_release);
    return n;
}

bool board_uart_write(void *ctx, const uint8_t *data, size_t len, bool solicited)
{
    (void)ctx;
    uint32_t h = atomic_load_explicit(&tx_head, memory_order_relaxed);
    const uint32_t space = BOARD_UART_TX_RING -
                           (h - atomic_load_explicit(&tx_tail, memory_order_acquire));
    if (len + (solicited ? 0u : BOARD_UART_TX_RESERVE) > space) {
        stats.tx_refused++;
        return false;
    }
    for (size_t k = 0; k < len; k++)
        tx_ring[h++ & (BOARD_UART_TX_RING - 1u)] = data[k];
    portENTER_CRITICAL(&lock);
    atomic_store_explicit(&tx_head, h, memory_order_release);
    uart_ll_ena_intr_mask(HW, UART_INTR_TXFIFO_EMPTY);
    portEXIT_CRITICAL(&lock);
    return true;
}

void board_uart_flush(uint32_t ms)
{
    const TickType_t begin = xTaskGetTickCount();
    while (atomic_load(&tx_head) != atomic_load(&tx_tail) || !uart_ll_is_tx_idle(HW)) {
        if (xTaskGetTickCount() - begin > pdMS_TO_TICKS(ms))
            return;
        vTaskDelay(1);
    }
}

void board_uart_get_stats(board_uart_stats_t *out) { *out = stats; }
