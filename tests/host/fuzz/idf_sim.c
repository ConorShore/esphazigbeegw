// SPDX-License-Identifier: AGPL-3.0-or-later
/* idf_sim.c - see idf_sim.h. */
#include "idf_sim.h"

#include "fuzz.h"

int64_t sim_time_us;
bool sim_tx_blocked;
uint32_t sim_wakes;
uart_dev_t sim_uart;

static void (*handler)(void *);
static vprintf_like_t log_to;
static void (*put)(char c);
static const portMUX_TYPE *held;
static bool in_isr;

void sim_idf_reset(void)
{
    memset(&sim_uart, 0, sizeof sim_uart);
    handler = NULL;
    log_to = NULL;
    put = NULL;
    held = NULL;
    in_isr = false;
    sim_time_us = 0;
    sim_tx_blocked = false;
    sim_wakes = 0;
}

/* ---- FreeRTOS ---------------------------------------------------------------------------------- */

void sim_critical_enter(portMUX_TYPE *lock)
{
    FUZZ_CHECK(!held); /* on the chip a second one from the same core would go through, one from the other wait */
    held = lock;
}
void sim_critical_exit(portMUX_TYPE *lock, bool from_isr)
{
    FUZZ_CHECK(held == lock && from_isr == in_isr);
    held = NULL;
    if (!from_isr)
        sim_uart_interrupts();
}
void vTaskNotifyGiveFromISR(TaskHandle_t task, BaseType_t *woken)
{
    FUZZ_CHECK(in_isr && task == xTaskGetCurrentTaskHandle());
    sim_wakes++;
    *woken = pdTRUE;
}
TaskHandle_t xTaskGetCurrentTaskHandle(void)
{
    static max_align_t task; /* only its address counts */
    return (TaskHandle_t)(void *)&task;
}
TickType_t xTaskGetTickCount(void) { return (TickType_t)(sim_time_us / 1000); }
void vTaskDelay(TickType_t ticks)
{
    FUZZ_CHECK(!held && !in_isr);
    sim_time_us += (int64_t)ticks * 1000;
    if (!sim_tx_blocked)
        sim_uart_send(ticks > 100u ? 9200u : ticks * 92u); /* 921600 baud */
}

/* ---- system -------------------------------------------------------------------------------------- */

int64_t esp_timer_get_time(void) { return sim_time_us; }
const esp_app_desc_t *esp_app_get_description(void)
{
    static const esp_app_desc_t app = {.version = "9.8.7", .date = "Jan  1 2026"};
    return &app;
}
/* The CRC-32 of zlib, which the ROM computes with a table. */
uint32_t esp_rom_crc32_le(uint32_t crc, const uint8_t *data, uint32_t len)
{
    crc = ~crc;
    while (len--) {
        crc ^= *data++;
        for (unsigned k = 0; k < 8u; k++)
            crc = crc >> 1 ^ (crc & 1u ? 0xEDB88320u : 0u);
    }
    return ~crc;
}
size_t heap_caps_get_free_size(uint32_t caps) { return caps * 100000u; }
size_t heap_caps_get_largest_free_block(uint32_t caps) { return caps * 50000u; }

vprintf_like_t esp_log_set_vprintf(vprintf_like_t f)
{
    const vprintf_like_t old = log_to;
    log_to = f;
    return old;
}
void esp_rom_install_channel_putc(int channel, void (*f)(char c))
{
    if (channel == 1)
        put = f;
}
void sim_putc(char c)
{
    FUZZ_CHECK(put);
    put(c);
}
__attribute__((format(printf, 1, 2))) static void log_out(const char *format, ...)
{
    va_list ap;
    va_start(ap, format);
    FUZZ_CHECK(log_to);
    (void)log_to(format, ap);
    va_end(ap);
}
void sim_log(const char *text, bool line_end) { log_out("%s%s", text, line_end ? "\n" : ""); }
void sim_log_format(const char *tag, const char *format, ...)
{
    char text[600];
    va_list ap;
    va_start(ap, format);
    (void)vsnprintf(text, sizeof text, format, ap);
    va_end(ap);
    log_out("I (%u) %s: %s\n", (unsigned)(sim_time_us / 1000), tag, text);
}

/* ---- UART ------------------------------------------------------------------------------------------ */

int uart_param_config(int port, const uart_config_t *cfg)
{
    return port == UART_NUM_0 && cfg->baud_rate == CONFIG_BOARD_UART_BAUD ? ESP_OK : -1;
}
int uart_set_pin(int port, int tx, int rx, int rts, int cts)
{
    (void)rts, (void)cts;
    return port == UART_NUM_0 && tx != rx ? ESP_OK : -1;
}
int esp_intr_alloc(int source, int flags, void (*isr)(void *), void *arg, intr_handle_t *handle)
{
    FUZZ_CHECK(source == ETS_UART0_INTR_SOURCE && flags && !arg);
    handler = isr;
    *handle = &sim_uart;
    return ESP_OK;
}
void esp_rom_output_tx_wait_idle(uint8_t port) { (void)port; }

static uint32_t pending(const uart_dev_t *hw)
{
    uint32_t raw = hw->latched;
    if (hw->rx_n >= hw->rx_full)
        raw |= UART_INTR_RXFIFO_FULL;
    if (hw->tx_n < hw->tx_empty)
        raw |= UART_INTR_TXFIFO_EMPTY;
    return raw & hw->enabled;
}
uint32_t uart_ll_get_intsts_mask(uart_dev_t *hw) { return pending(hw); }
void uart_ll_clr_intsts_mask(uart_dev_t *hw, uint32_t mask) { hw->latched &= ~mask; }
void uart_ll_ena_intr_mask(uart_dev_t *hw, uint32_t mask) { hw->enabled |= mask; }
void uart_ll_disable_intr_mask(uart_dev_t *hw, uint32_t mask) { hw->enabled &= ~mask; }
uint32_t uart_ll_get_rxfifo_len(uart_dev_t *hw) { return hw->rx_n; }
uint32_t uart_ll_get_txfifo_len(uart_dev_t *hw) { return (uint32_t)sizeof hw->tx - hw->tx_n; }
void uart_ll_read_rxfifo(uart_dev_t *hw, uint8_t *dst, uint32_t n)
{
    FUZZ_CHECK(n <= hw->rx_n);
    memcpy(dst, hw->rx, n);
    hw->rx_n -= n;
    memmove(hw->rx, hw->rx + n, hw->rx_n);
    sim_on_taken(dst, n);
}
void uart_ll_write_txfifo(uart_dev_t *hw, const uint8_t *src, uint32_t n)
{
    FUZZ_CHECK(n <= sizeof hw->tx - hw->tx_n);
    memcpy(hw->tx + hw->tx_n, src, n);
    hw->tx_n += n;
}
void uart_ll_rxfifo_rst(uart_dev_t *hw) { hw->rx_n = 0; }
void uart_ll_set_rxfifo_full_thr(uart_dev_t *hw, uint32_t n) { hw->rx_full = n; }
void uart_ll_set_txfifo_empty_thr(uart_dev_t *hw, uint32_t n) { hw->tx_empty = n; }
void uart_ll_set_rx_tout(uart_dev_t *hw, uint32_t bits) { (void)hw, (void)bits; }
bool uart_ll_is_tx_idle(uart_dev_t *hw) { return hw->tx_n == 0; }

void sim_uart_arrive(const uint8_t *d, uint32_t n)
{
    while (n--) {
        if (sim_uart.rx_n == sizeof sim_uart.rx)
            sim_uart.latched |= UART_INTR_RXFIFO_OVF;
        else
            sim_uart.rx[sim_uart.rx_n++] = *d;
        d++;
    }
    sim_uart.latched |= UART_INTR_RXFIFO_TOUT; /* a pause follows */
}
void sim_uart_error(uint32_t interrupt) { sim_uart.latched |= interrupt; }

void sim_uart_interrupts(void)
{
    if (in_isr || held)
        return;
    for (unsigned k = 0; handler && pending(&sim_uart); k++) {
        FUZZ_CHECK(k < 16); /* or the chip would do nothing else any more */
        in_isr = true;
        handler(NULL);
        in_isr = false;
        FUZZ_CHECK(!held);
    }
}
void sim_uart_send(uint32_t n)
{
    sim_uart_interrupts();
    while (n-- && sim_uart.tx_n) {
        sim_on_sent(sim_uart.tx[0]);
        memmove(sim_uart.tx, sim_uart.tx + 1, --sim_uart.tx_n);
        sim_uart_interrupts();
    }
}
