// Receive loop for the M2 coexistence experiment. SPDX-License-Identifier: AGPL-3.0-or-later AND MIT
// run() and init() are adapted from daniloc/esp32s3-zigbee-sdr src/live.h (MIT, Copyright (c) 2026
// Danilo Campos); see third_party/esp32s3-zigbee-sdr/LICENSE.
// - BLE advertising decoder (LE 1M, CRC-24): passive, frequent, real traffic, so the receiver's health
//   can be counted in seconds instead of hours. Addresses and payloads are never stored or printed.
// - "Shared LO" modes: the Wi-Fi driver keeps the LO on its own channel and the wanted signal is
//   shifted digitally (BLE +-fs/4 = +-4 MHz, 802.15.4 +-fs/8 = +-2 MHz).
#pragma once
#include "zrx.h"
extern "C" {
unsigned rom_chip_i2c_readReg(unsigned, unsigned, unsigned);
void regi2c_enter_critical(void);
void regi2c_exit_critical(void);
void force_rx_gain(unsigned force, unsigned index, unsigned bt);
}
namespace cx {
enum Mode { BLE, BLE_P4, BLE_M4, ZB, ZB_P2, ZB_M2 };
struct Stats {
    unsigned windows, blocks, misses, stalls, aa, badLen, badCrc, ok, okInv;
    uint32_t costMax, lag;
    uint64_t cost;
    int64_t power;      // sum of per-block mean |x|^2 (DC included)
    unsigned gmin, gmax;
    uint64_t gsum;
    unsigned loud;      // blocks above the "loud" threshold
};
static DRAM_ATTR Stats s;
static DRAM_ATTR uint32_t crcTab[256];
static DRAM_ATTR uint8_t white[48];
static DRAM_ATTR uint32_t aaBits;
static uint32_t loudAt = 20000;
static void clear() { memset(&s, 0, sizeof s); s.gmin = 255; }

static void init() { // the parts of zrx::init() that receive needs; no TX table, so 40 KiB stay free
    zrx::dcRemove = zrx::seamFix = true; // M1's settings; without them the ZB mode hears next to nothing
    esp_sdr_turn_retune = false;
    esp_sdr_turn_settle_us = 25;
    for (int k = 0; k < 256; k++) zrx::pop[k] = uint8_t(__builtin_popcount(unsigned(k)));
    for (int k = 0; k < 16; k++) zrx::code[k] = phy::transitions(k);
    for (int i = 0; i < 4096; i++) {
        int d = __builtin_popcount((uint32_t(i) ^ zrx::code[0]) & 4095);
        zrx::prefix[i] = (d <= 2 || d >= 10);
    }
    for (int k = 0; k < 256; k++) {
        uint32_t c = uint32_t(k);
        for (int b = 0; b < 8; b++) c = (c & 1) ? (c >> 1) ^ 0xDA6000 : c >> 1;
        crcTab[k] = c;
    }
    aaBits = 0;
    for (int k = 0; k < 32; k++) aaBits = aaBits * 2 + ((0x8E89BED6u >> k) & 1);
}
static void whitening(int ch) {
    int r[7] = {1};
    for (int k = 0; k < 6; k++) r[k + 1] = (ch >> (5 - k)) & 1;
    memset(white, 0, sizeof white);
    for (int b = 0; b < 48 * 8; b++) {
        int o = r[6];
        white[b / 8] |= uint8_t(o << (b & 7));
        int n[7] = {o, r[0], r[1], r[2], r[3] ^ o, r[4], r[5]};
        memcpy(r, n, sizeof r);
    }
}
namespace { // internal linkage: IRAM_ATTR members must not be COMDAT
struct Ble {
    uint32_t reg[2], crc;
    int oi[2], oq[2], phase, bits, need;
    uint32_t inv, byte;
    void reset() { memset(this, 0, sizeof *this); phase = -1; }
    IRAM_ATTR __attribute__((noinline)) void bit() { // one more bit on the locked phase
        byte = (byte >> 1) | (((reg[phase] ^ inv) & 1) << 7);
        if (++bits & 7) return;
        int n = bits / 8 - 1;
        uint32_t v = (byte ^ white[n]) & 255;
        if (n == 1) {
            if (v > 37) { ++s.badLen; phase = -1; return; }
            need = int(v + 5);
        }
        if (n >= need - 3) { // CRC-24, LSB first: compare byte by byte
            if (v != (crc & 255)) { ++s.badCrc; phase = -1; return; }
            crc >>= 8;
            if (n == need - 1) { ++s.ok; if (inv) ++s.okInv; phase = -1; }
            return;
        }
        crc = (crc >> 8) ^ crcTab[(crc ^ v) & 255];
    }
    template <int R> IRAM_ATTR __attribute__((noinline)) void feed(const uint32_t *d, int offI, int offQ) {
        for (int k = 0, p = 0; k < zrx::block; k += 8, p ^= 1) {
            int a = 0, b = 0;
#pragma GCC unroll 2
            for (int j = 0; j < 8; j += 4) { // barriers: otherwise the scheduler spills half of it
                auto add = [&](int n, int si, int sq, bool swap) __attribute__((always_inline)) {
                    uint32_t x = d[k + j + n];
                    int i = esp_sdr_rx_i(x), q = esp_sdr_rx_q(x);
                    if (swap) { int t = i; i = q, q = t; }
                    if (si > 0) a += i; else a -= i;
                    if (sq > 0) b += q; else b -= q;
                    asm("" : "+r"(a), "+r"(b));
                };
                if (R == 0) add(0, 1, 1, false), add(1, 1, 1, false), add(2, 1, 1, false), add(3, 1, 1, false);
                else // multiply by (R*j)^n
                    add(0, 1, 1, false), add(1, -R, R, true), add(2, -1, -1, false), add(3, R, -R, true);
            }
            if (R == 0) a -= offI, b -= offQ;
            uint32_t r = reg[p] = reg[p] * 2 + (oi[p] * b > oq[p] * a);
            oi[p] = a, oq[p] = b;
            if (phase >= 0) {
                if (phase == p) bit();
                continue;
            }
            uint32_t e = r ^ aaBits;
            int q = zrx::pop[e & 255];
            if (q > 1 && q < 7) continue;
            q += zrx::pop[(e >> 8) & 255] + zrx::pop[(e >> 16) & 255] + zrx::pop[e >> 24];
            if (q > 1 && q < 31) continue;
            ++s.aa;
            phase = p, inv = q > 1 ? 1 : 0, bits = 0, byte = 0, need = 99, crc = 0xAAAAAA;
        }
    }
};
} // namespace
static DRAM_ATTR Ble ble;

// zrx's every-other-sample receiver with a shift of R*fs/8. A shift by one cycle per chip also removes DC.
template <int R> static IRAM_ATTR __attribute__((noinline)) bool feedShifted(zrx::Stream &t, const uint32_t *data) {
    t.base = data;
    for (int k = 0; k < zrx::block; k += 8) {
        uint32_t w = data[k], x = data[k + 2], y = data[k + 4], z = data[k + 6];
        int a = esp_sdr_rx_i(w) - R * esp_sdr_rx_q(x), b = esp_sdr_rx_q(w) + R * esp_sdr_rx_i(x);
        int c = -esp_sdr_rx_i(y) + R * esp_sdr_rx_q(z), d = -esp_sdr_rx_q(y) - R * esp_sdr_rx_i(z);
        int i = a + c, q = b + d, u = a + t.tailI, v = b + t.tailQ;
        t.reg[0] = t.reg[0] * 2 + (t.oldI * q > t.oldQ * i);
        t.reg[1] = t.reg[1] * 2 + (t.midI * v > t.midQ * u);
        t.oldI = i, t.oldQ = q, t.midI = u, t.midQ = v, t.tailI = c, t.tailQ = d;
        ++t.pos;
        if (t.next ? t.pos == t.next : (zrx::prefix[t.reg[0] & 4095] | zrx::prefix[t.reg[1] & 4095])) {
            t.cur = data + k + 8;
            t.consume();
        }
    }
    return false;
}
static inline __attribute__((always_inline)) void dispatch(Mode m, const uint32_t *d) {
    int si = 0, sq = 0;
    uint32_t pw = 0;
    for (int k = 8; k < zrx::block; k += 32) {
        int i = esp_sdr_rx_i(d[k]), q = esp_sdr_rx_q(d[k]);
        si += i, sq += q, pw += uint32_t(i * i + q * q);
    }
    pw >>= 5;
    unsigned g = (d[512] >> 20) & 127;
    s.power += pw;
    s.gsum += g;
    if (g < s.gmin) s.gmin = g;
    if (g > s.gmax) s.gmax = g;
    if (pw > loudAt) ++s.loud;
    if (m == ZB) { zrx::stream.feed(d); return; }
    if (m == ZB_P2) { feedShifted<1>(zrx::stream, d); return; }
    if (m == ZB_M2) { feedShifted<-1>(zrx::stream, d); return; }
    if (m == BLE_P4) { ble.feed<1>(d, 0, 0); return; }
    if (m == BLE_M4) { ble.feed<-1>(d, 0, 0); return; }
    si *= 8, sq *= 8; // Q8 means, tracked as in zrx
    if (!zrx::dcSeen[g]) zrx::dcI[g] = si, zrx::dcQ[g] = sq, zrx::dcSeen[g] = 1;
    else zrx::dcI[g] += (si - zrx::dcI[g]) >> 5, zrx::dcQ[g] += (sq - zrx::dcQ[g]) >> 5;
    ble.feed<0>(d, zrx::dcI[g] >> 5, zrx::dcQ[g] >> 5);
}
// zrx::listen() with the decoder selectable. Does not touch LO or gain.
static IRAM_ATTR __attribute__((noinline)) void run(Mode m, int us) {
    using namespace zrx;
    uint32_t saved = REG_READ(usage), base = saved & ~mask;
    REG_WRITE(ctrl, 0);
    REG_WRITE(0x60033d90, 0xc2040);
    REG_WRITE(usage, base | (4u << shift));
    uint32_t t = esp_cpu_get_cycle_count();
    REG_WRITE(ctrl, BIT(31) | BIT(17) | BIT(16) | BIT(14));
    int active = 2, carried = 0;
    uint32_t from = ((REG_READ(idx) & 16383) / block) * block;
    ++s.windows;
    for (int i = 0; i < us / 64; i++) {
        while (((REG_READ(idx) - from) & 16383) < block)
            if (esp_cpu_get_cycle_count() - t > uint32_t(us + 300) * 240) { ++s.stalls; goto finish; }
        int nxt = 3 - active;
        REG_WRITE(usage, base | (1u << (shift + nxt)));
        uint32_t now = esp_cpu_get_cycle_count();
        uint32_t late = (REG_READ(idx) - from - block) & 16383;
        if (late > s.lag) s.lag = late;
        if (late > block / 2) { ++s.misses; break; }
        carried = seam(bank(active), from, carried, int(late), i >= 2);
        dispatch(m, bank(active) + from);
        uint32_t cost = esp_cpu_get_cycle_count() - now;
        if (cost > s.costMax) s.costMax = cost;
        s.cost += cost;
        ++s.blocks;
        active = nxt;
        from = (from + block) & 16383;
    }
finish:
    REG_WRITE(ctrl, 0);
    REG_WRITE(usage, saved);
}
static void window(Mode m, int us) {
    zrx::stream = zrx::Stream{};
    zrx::stream.stopOnFrame = false;
    ble.reset();
    auto key = XTOS_SET_INTLEVEL(XCHAL_EXCM_LEVEL);
    run(m, us);
    XTOS_RESTORE_INTLEVEL(key);
}
// LO readback: the RF PLL's fractional word (I2C block 0x63, registers 3..5), whoever wrote it.
static uint32_t pllWord() {
    regi2c_enter_critical();
    uint32_t a = rom_chip_i2c_readReg(0x63, 1, 3), b = rom_chip_i2c_readReg(0x63, 1, 4), c = rom_chip_i2c_readReg(0x63, 1, 5);
    regi2c_exit_critical();
    return (a & 255) << 16 | (b & 255) << 8 | (c & 255);
}
} // namespace cx
