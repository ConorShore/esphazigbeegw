/* Fake ESP-IDF, FreeRTOS, esp_sdr and dump engine for host_test. Force-included everywhere.
 * SPDX-License-Identifier: AGPL-3.0-or-later */
#pragma once
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

/* sdkconfig */
#define CONFIG_SDR_RADIO_RX_GAIN 64
#define CONFIG_SDR_RADIO_TX_STEP_MAX 7
#ifndef CONFIG_SDR_RADIO_RX_WINDOW_MS
#define CONFIG_SDR_RADIO_RX_WINDOW_MS 1000
#endif
#define CONFIG_SDR_RADIO_RSSI_OFFSET_DB (-113)
#define CONFIG_SDR_RADIO_ACK_TRIM_CYCLES 0
#ifndef CONFIG_SDR_RADIO_RETRY_GAP_US
#define CONFIG_SDR_RADIO_RETRY_GAP_US 0
#endif

/* memory and registers */
extern uint32_t mock_banks[3 * 16384];
#define SDR_BANKS mock_banks
#define BIT(n) (1u << (n))
#define SENSITIVE_INTERNAL_SRAM_USAGE_3_REG 0x600c1000u
#define SENSITIVE_INTERNAL_SRAM_MAC_DUMP_USAGE_S 4
#define SENSITIVE_INTERNAL_SRAM_MAC_DUMP_USAGE_M (0xfu << 4)
uint32_t mock_reg_read(uint32_t reg);
void mock_reg_write(uint32_t reg, uint32_t v);
#define REG_READ(r) mock_reg_read(r)
#define REG_WRITE(r, v) mock_reg_write((r), (v))

/* CPU */
#define XCHAL_EXCM_LEVEL 3
uint32_t mock_intlevel(uint32_t level);
#define XTOS_SET_INTLEVEL(l) mock_intlevel(l)
#define XTOS_RESTORE_INTLEVEL(l) ((void)mock_intlevel(l))
uint32_t esp_cpu_get_cycle_count(void);
void esp_rom_delay_us(uint32_t us);
int64_t esp_timer_get_time(void);
uint32_t esp_random(void);

/* FreeRTOS */
typedef struct mock_task *TaskHandle_t;
typedef uint32_t TickType_t;
typedef int BaseType_t;
#define pdTRUE 1
#define pdFALSE 0
#define pdPASS 1
#define portMAX_DELAY 0xffffffffu
#define configMAX_PRIORITIES 25
#define pdMS_TO_TICKS(ms) (ms)
enum { eSetValueWithOverwrite = 3 };
uint32_t ulTaskNotifyTake(int clear, TickType_t ticks);
int xTaskNotifyWait(uint32_t a, uint32_t b, uint32_t *v, TickType_t ticks);
int xTaskNotify(TaskHandle_t t, uint32_t v, int how);
void vTaskNotifyGiveFromISR(TaskHandle_t t, BaseType_t *w);
int xTaskNotifyGive(TaskHandle_t t);
void vTaskDelay(TickType_t ticks);
void vTaskDelete(TaskHandle_t t);
TaskHandle_t xTaskGetCurrentTaskHandle(void);
int xTaskCreatePinnedToCore(void (*fn)(void *), const char *name, uint32_t stack, void *arg, int prio,
                            TaskHandle_t *out, int core);

/* others */
#define ESP_OK 0
#define ESP_LOGE(tag, ...) (printf("E %s: ", tag), printf(__VA_ARGS__), printf("\n"))
int esp_efuse_mac_get_default(uint8_t *mac);
void esp_restart(void);

/* driver */
enum esp_sdr_rate { ESP_SDR_RATE_40MSPS = 2 };
#define ESP_SDR_SEAM_CYCLES 84U
typedef int sdr_mutex_t;
static inline void sdr_mutex_lock(sdr_mutex_t *m) { ++*m; }
static inline void sdr_os_init(void) {}
int esp_sdr_init(void);
int esp_sdr_set_freq(uint32_t mhz);
int esp_sdr_rx_set_gain(int g);
int esp_sdr_tx_set_gain(int g);

/* cost of the real computations, charged to the caller's clock */
void mock_spend(uint32_t cycles);
