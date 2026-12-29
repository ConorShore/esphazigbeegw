/*
 * board_log.c - log text into a RAM ring; the application sends it as Spinel STREAM_DEBUG.
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include <stdarg.h>
#include <stdio.h>

#include "esp_attr.h"
#include "esp_log.h"
#include "esp_rom_sys.h"

#include "board.h"

#define RING 2048u

static char ring[RING];
static uint32_t head, tail; /* free running, under lock */
static uint32_t dropped, lines;
static bool refused; /* text was dropped since the reader last took some */
static portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;

/* Any core, any context: the PHY library prints from core 1 with interrupts masked. */
static IRAM_ATTR void put(const char *s, size_t n)
{
    portENTER_CRITICAL_SAFE(&lock);
    if (n > RING - (head - tail)) {
        dropped++;
        refused = true;
    } else {
        for (size_t k = 0; k < n; k++) {
            ring[head++ & (RING - 1u)] = s[k];
            lines += s[k] == '\n';
        }
    }
    portEXIT_CRITICAL_SAFE(&lock);
}

static IRAM_ATTR void put_char(char c) { put(&c, 1); }

static int log_vprintf(const char *format, va_list ap)
{
    char text[200];
    int n = vsnprintf(text, sizeof text, format, ap);
    if (n > (int)sizeof text - 1) {
        n = sizeof text - 1;
        text[n - 1] = '\n';
    }
    if (n > 0)
        put(text, (size_t)n);
    return n;
}

void board_log_start(void)
{
    esp_rom_install_channel_putc(1, put_char);
    esp_rom_install_channel_putc(2, NULL);
    (void)esp_log_set_vprintf(log_vprintf);
}

bool board_log_line(char *dst, size_t cap)
{
    size_t n = 0;
    bool done = false, escape = false;
    portENTER_CRITICAL(&lock);
    /* A ring without a line end that has no room for more is handed out as it is, or it would stay like that for ever. */
    if (lines || refused || head - tail == RING) {
        refused = false;
        while (tail != head && !done && n + 1u < cap) {
            const char c = ring[tail++ & (RING - 1u)];
            if (c == '\n') {
                lines--;
                done = true;
            } else if (c == '\033') {
                escape = true;
            } else if (escape) {
                escape = c != 'm';
            } else if (c >= ' ') {
                dst[n++] = c;
            }
        }
        done = true;
    }
    portEXIT_CRITICAL(&lock);
    dst[n] = 0;
    return done;
}

uint32_t board_log_dropped(void) { return dropped; }
