// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * idf_sim.h - the little of ESP-IDF and FreeRTOS that firmware/components/board and firmware/rcp use, for the board
 * and rcp_main targets: one task, a clock that moves only when somebody waits, and a UART whose interrupt handler
 * runs where the firmware may be interrupted between two of its critical sections. The build makes a header of each
 * ESP-IDF name that includes this one.
 */
#ifndef ZB_IDF_SIM_H
#define ZB_IDF_SIM_H

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

/* sdkconfig, as firmware/rcp has them */
#define CONFIG_BOARD_UART_BAUD 921600
#define CONFIG_RCP_DIAG_PERIOD_S 30

/* attributes and results */
#define IRAM_ATTR
#define RTC_NOINIT_ATTR
#define ESP_OK 0
#define ESP_INTR_FLAG_IRAM 1
#define ESP_INTR_FLAG_LEVEL3 2
#define ETS_UART0_INTR_SOURCE 27
#define MALLOC_CAP_INTERNAL 1u

/* FreeRTOS */
typedef struct sim_task *TaskHandle_t;
typedef uint32_t TickType_t;
typedef int BaseType_t;
typedef int portMUX_TYPE;
#define pdTRUE 1
#define pdFALSE 0
#define pdMS_TO_TICKS(ms) (ms)
#define portMUX_INITIALIZER_UNLOCKED 0
void sim_critical_enter(portMUX_TYPE *lock);
void sim_critical_exit(portMUX_TYPE *lock, bool from_isr);
#define portENTER_CRITICAL(l) sim_critical_enter(l)
#define portEXIT_CRITICAL(l) sim_critical_exit((l), false)
#define portENTER_CRITICAL_SAFE(l) sim_critical_enter(l)
#define portEXIT_CRITICAL_SAFE(l) sim_critical_exit((l), false)
#define portENTER_CRITICAL_ISR(l) sim_critical_enter(l)
#define portEXIT_CRITICAL_ISR(l) sim_critical_exit((l), true)
#define portYIELD_FROM_ISR() ((void)0)
void vTaskNotifyGiveFromISR(TaskHandle_t task, BaseType_t *woken);
uint32_t ulTaskNotifyTake(int clear, TickType_t ticks); /* each target has its own */
TaskHandle_t xTaskGetCurrentTaskHandle(void);
TickType_t xTaskGetTickCount(void);
void vTaskDelay(TickType_t ticks);

/* system */
typedef enum {
    ESP_RST_UNKNOWN, ESP_RST_POWERON, ESP_RST_EXT, ESP_RST_SW, ESP_RST_PANIC, ESP_RST_INT_WDT, ESP_RST_TASK_WDT,
    ESP_RST_WDT, ESP_RST_DEEPSLEEP, ESP_RST_BROWNOUT, ESP_RST_SDIO, ESP_RST_USB, ESP_RST_JTAG, ESP_RST_EFUSE,
    ESP_RST_PWR_GLITCH, ESP_RST_CPU_LOCKUP
} esp_reset_reason_t;
typedef struct {
    char version[32], date[16];
} esp_app_desc_t;
esp_reset_reason_t esp_reset_reason(void);
__attribute__((noreturn)) void esp_restart(void);
const esp_app_desc_t *esp_app_get_description(void);
int64_t esp_timer_get_time(void);
uint32_t esp_rom_crc32_le(uint32_t crc, const uint8_t *data, uint32_t len);
size_t heap_caps_get_free_size(uint32_t caps);
size_t heap_caps_get_largest_free_block(uint32_t caps);

/* log */
typedef int (*vprintf_like_t)(const char *format, va_list ap);
vprintf_like_t esp_log_set_vprintf(vprintf_like_t f);
void esp_rom_install_channel_putc(int channel, void (*f)(char c));
__attribute__((format(printf, 2, 3))) void sim_log_format(const char *tag, const char *format, ...);
#define ESP_LOGE(tag, ...) sim_log_format((tag), __VA_ARGS__)
#define ESP_LOGI(tag, ...) sim_log_format((tag), __VA_ARGS__)

/* UART */
typedef struct {
    uint32_t enabled, latched; /* interrupts; the levels of the FIFOs are added when somebody asks */
    uint8_t rx[128], tx[128];
    uint32_t rx_n, tx_n, rx_full, tx_empty;
} uart_dev_t;
typedef struct {
    int baud_rate, data_bits, parity, stop_bits, flow_ctrl, source_clk;
} uart_config_t;
typedef void *intr_handle_t;
#define UART_NUM_0 0
#define UART_LL_GET_HW(n) (&sim_uart)
#define UART_PIN_NO_CHANGE (-1)
#define UART_DATA_8_BITS 3
#define UART_PARITY_DISABLE 0
#define UART_STOP_BITS_1 1
#define UART_HW_FLOWCTRL_DISABLE 0
#define UART_SCLK_DEFAULT 1
#define UART_INTR_RXFIFO_FULL 1u
#define UART_INTR_TXFIFO_EMPTY 2u
#define UART_INTR_PARITY_ERR 4u
#define UART_INTR_FRAM_ERR 8u
#define UART_INTR_RXFIFO_OVF 16u
#define UART_INTR_RXFIFO_TOUT 256u
extern uart_dev_t sim_uart;
int uart_param_config(int port, const uart_config_t *cfg);
int uart_set_pin(int port, int tx, int rx, int rts, int cts);
int esp_intr_alloc(int source, int flags, void (*isr)(void *), void *arg, intr_handle_t *handle);
void esp_rom_output_tx_wait_idle(uint8_t port);
uint32_t uart_ll_get_intsts_mask(uart_dev_t *hw);
void uart_ll_clr_intsts_mask(uart_dev_t *hw, uint32_t mask);
void uart_ll_ena_intr_mask(uart_dev_t *hw, uint32_t mask);
void uart_ll_disable_intr_mask(uart_dev_t *hw, uint32_t mask);
uint32_t uart_ll_get_rxfifo_len(uart_dev_t *hw);
uint32_t uart_ll_get_txfifo_len(uart_dev_t *hw);
void uart_ll_read_rxfifo(uart_dev_t *hw, uint8_t *dst, uint32_t n);
void uart_ll_write_txfifo(uart_dev_t *hw, const uint8_t *src, uint32_t n);
void uart_ll_rxfifo_rst(uart_dev_t *hw);
void uart_ll_set_rxfifo_full_thr(uart_dev_t *hw, uint32_t n);
void uart_ll_set_txfifo_empty_thr(uart_dev_t *hw, uint32_t n);
void uart_ll_set_rx_tout(uart_dev_t *hw, uint32_t bits);
bool uart_ll_is_tx_idle(uart_dev_t *hw);

/* ---- for the targets ------------------------------------------------------------------------------ */

extern int64_t sim_time_us;
extern bool sim_tx_blocked; /**< Nothing leaves the UART while time passes. */
extern uint32_t sim_wakes;  /**< vTaskNotifyGiveFromISR so far. */

void sim_idf_reset(void);                             /**< As after a reset of the chip; the clock starts again. */
void sim_uart_arrive(const uint8_t *d, uint32_t n);   /**< Octets from the wire; no interrupt is taken yet. */
void sim_uart_error(uint32_t interrupt);              /**< A framing or parity error. */
void sim_uart_interrupts(void);                       /**< Take interrupts until none is pending. */
void sim_uart_send(uint32_t n);                       /**< Up to n octets leave the FIFO, with interrupts. */
void sim_log(const char *text, bool line_end);         /**< Text through esp_log's output function. */
void sim_putc(char c);                                /**< What the ROM and the PHY library print. */

/** Each target: octets that the interrupt handler takes from the FIFO, and octets that leave the pin. */
void sim_on_taken(const uint8_t *d, uint32_t n);
void sim_on_sent(uint8_t c);

/** board_parts.c: the state of board, cleared as by a reset. */
void board_parts_forget(void);

#endif /* ZB_IDF_SIM_H */
