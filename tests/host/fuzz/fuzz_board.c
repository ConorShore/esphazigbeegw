// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * The board component: octets from the serial port through FIFO, interrupt handler and ring, frames the other way,
 * and log text through its ring. What the host sends arrives here first, at any speed and with line errors.
 *
 * Input: operations, see LLVMFuzzerTestOneInput().
 *
 * Checks: the sanitizers; what is read is what was taken from the FIFO, in order, less what the ring had no room for,
 * and the counters say how much that was; a write is accepted exactly if it leaves the room that spinel_rcp.h asks
 * for, and what was accepted leaves the pin complete and in order; the interrupt handler comes to an end; a log
 * line is a string that fits, without control characters, and text that finds the log ring full makes room for the next.
 * Not shown: interrupts inside a sequence of plain instructions. They are taken between critical sections only.
 */
#include "board.h"
#include "fuzz.h"

static struct {
    /* received: what the ring must hold */
    uint8_t held[BOARD_UART_RX_RING];
    uint32_t from, to;
    board_uart_stats_t want;
    /* sent: octet n of the stream is octet(n), so that only two numbers have to be kept */
    uint32_t accepted, left;
} m;

static uint8_t octet(uint32_t n) { return (uint8_t)(n * 167u + (n >> 8)); }

uint32_t ulTaskNotifyTake(int clear, TickType_t ticks) { return (uint32_t)clear * ticks; } /* not used by board */

void sim_on_taken(const uint8_t *d, uint32_t n)
{
    m.want.rx_bytes += n;
    for (uint32_t k = 0; k < n; k++) {
        if (m.to - m.from == BOARD_UART_RX_RING) {
            m.want.rx_ring_full += n - k;
            m.want.rx_bytes -= n - k;
            return;
        }
        m.held[m.to++ % BOARD_UART_RX_RING] = d[k];
    }
}
void sim_on_sent(uint8_t c)
{
    FUZZ_CHECK(m.left != m.accepted && c == octet(m.left));
    m.left++;
}

static void read_some(size_t cap)
{
    uint8_t *dst = fuzz_alloc(cap);
    const uint32_t have = m.to - m.from;
    const size_t n = board_uart_read(dst, cap);
    FUZZ_CHECK(n == (have < cap ? have : cap));
    for (size_t k = 0; k < n; k++)
        FUZZ_CHECK(dst[k] == m.held[m.from++ % BOARD_UART_RX_RING]);
    free(dst);
}

static void write_some(size_t n, bool solicited)
{
    uint8_t *src = fuzz_alloc(n);
    for (size_t k = 0; k < n; k++)
        src[k] = octet(m.accepted + (uint32_t)k);
    /* What the handler has moved to the FIFO is out of the ring. */
    const uint32_t space = BOARD_UART_TX_RING - (m.accepted - m.left - sim_uart.tx_n);
    const bool fits = n + (solicited ? 0u : BOARD_UART_TX_RESERVE) <= space;
    if (fits)
        m.accepted += (uint32_t)n; /* before the call: the first octets leave during it */
    else
        m.want.tx_refused++;
    FUZZ_CHECK(board_uart_write(NULL, src, n, solicited) == fits);
    free(src);
}

static bool read_line(size_t cap)
{
    char *dst = fuzz_alloc(cap);
    const bool some = board_log_line(dst, cap);
    size_t n = 0;
    for (; n < cap && dst[n]; n++)
        FUZZ_CHECK((unsigned char)dst[n] >= ' ');
    FUZZ_CHECK(n < cap);
    free(dst);
    return some;
}

static void print(fuzz_in_t *in, uint8_t how)
{
    char text[256];
    const size_t n = fuzz_u8(in);
    const char fill = (char)fuzz_u8(in);
    const size_t chosen = fuzz_u8(in) & 15u;
    for (size_t k = 0; k < n; k++)
        text[k] = k < chosen ? (char)fuzz_u8(in) : fill;
    text[n] = 0;
    if (how & 1u)
        for (size_t k = 0; k < n; k++)
            sim_putc(text[k]);
    else
        sim_log(text, how & 2u);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    fuzz_in_t in = {data, size};
    memset(&m, 0, sizeof m);
    sim_idf_reset();
    board_parts_forget();
    board_log_start();
    FUZZ_CHECK(board_uart_start(xTaskGetCurrentTaskHandle()));

    while (in.left) {
        const uint8_t op = fuzz_u8(&in), how = op >> 4;
        switch (op & 7u) {
        case 0: { /* octets as they are; how: bit 0 the interrupt comes late, bit 1 many times the same */
            uint8_t chunk[255];
            const uint32_t n = fuzz_u8(&in), times = how & 2u ? 1u + (fuzz_u8(&in) & 31u) : 1u;
            fuzz_bytes(&in, chunk, n);
            for (uint32_t k = 0; k < times; k++) {
                for (uint32_t at = 0; at < n; at += 48u) {
                    sim_uart_arrive(chunk + at, n - at < 48u ? n - at : 48u);
                    if (!(how & 1u))
                        sim_uart_interrupts();
                }
            }
            break;
        }
        case 1: read_some(how ? how * 17u : fuzz_u16(&in) % 5000u); break;
        case 2: write_some(fuzz_u8(&in), how & 1u); break;
        case 3: write_some(fuzz_u16(&in) % 5000u, how & 1u); break;
        case 4: sim_uart_send(1u + fuzz_u8(&in) * (how + 1u)); break;
        case 5:
            if (how & 1u) {
                sim_tx_blocked = how & 2u;
                const int64_t begin = sim_time_us;
                board_uart_flush(fuzz_u8(&in));
                FUZZ_CHECK(sim_time_us - begin <= 257 * 1000);
                sim_tx_blocked = false;
            } else {
                sim_uart_error(how & 2u ? UART_INTR_FRAM_ERR : UART_INTR_PARITY_ERR);
                m.want.rx_line_err++;
                sim_uart_interrupts();
            }
            break;
        case 6: print(&in, how); break;
        default: (void)read_line(1u + fuzz_u8(&in)); break;
        }
    }

    sim_uart_interrupts();
    read_some(BOARD_UART_RX_RING);
    FUZZ_CHECK(m.to == m.from);
    sim_uart_send(UINT32_MAX);
    FUZZ_CHECK(m.left == m.accepted && !(sim_uart.enabled & UART_INTR_TXFIFO_EMPTY));
    board_uart_stats_t now;
    board_uart_get_stats(&now);
    FUZZ_CHECK(now.rx_bytes == m.want.rx_bytes && now.rx_ring_full == m.want.rx_ring_full);
    FUZZ_CHECK(now.tx_bytes == m.accepted && now.tx_refused == m.want.tx_refused);
    FUZZ_CHECK(now.rx_line_err <= m.want.rx_line_err); /* two at once count as one */
    /* What is left may have no line end and leave no room for the next line; but then only one is lost. */
    for (unsigned k = 0; k < 2u; k++) {
        for (unsigned pieces = 0; read_line(200); pieces++)
            FUZZ_CHECK(pieces <= 2048u);
        const uint32_t dropped = board_log_dropped();
        sim_log("still there", true);
        FUZZ_CHECK(k == 0 || (board_log_dropped() == dropped && read_line(200)));
    }
    return 0;
}
