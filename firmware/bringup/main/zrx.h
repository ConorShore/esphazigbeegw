// Receiver and beacon-request transmitter for the M1 bring-up.
// Adapted from daniloc/esp32s3-zigbee-sdr @ c87432a (live.h, uplink.h, radio.h).
// SPDX-License-Identifier: AGPL-3.0-or-later AND MIT
// See third_party/esp32s3-zigbee-sdr/LICENSE.
//
// Changes: no Arduino; runtime channel; decoder hot path in IRAM (HOT); frames go to a ring that
// core 0 prints; optional "continuous" window that keeps decoding after a frame; RSSI and carrier
// offset estimates per frame; cost statistics. The auto-ACK path is left out: M1 must not transmit ACKs.
#pragma once
#include <atomic>
#include <math.h>
#include <string.h>
#include "esp_attr.h"
#include "esp_cpu.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "soc/sensitive_reg.h"
#include "soc/soc.h"
#include <xtensa/xtruntime.h>
#include <esp_sdr/esp_sdr.h>
#include "phy.h"
#include "zdem.h"

extern "C" {
extern bool esp_sdr_turn_retune;
extern uint32_t esp_sdr_turn_settle_us;
int esp_sdr_dac_begin(enum esp_sdr_rate);
void esp_sdr_dac_end(void);
bool esp_sdr_rx_gain_refresh(void);
}

#ifdef HOT_IN_FLASH
#define HOT
#else
#define HOT IRAM_ATTR
#endif

namespace zrx {
static constexpr uint32_t ctrl = 0x60033d5c, idx = ctrl + 4, dac = ctrl + 8;
static constexpr uint32_t usage = SENSITIVE_INTERNAL_SRAM_USAGE_3_REG;
static constexpr uint32_t mask = SENSITIVE_INTERNAL_SRAM_MAC_DUMP_USAGE_M;
static constexpr int shift = SENSITIVE_INTERNAL_SRAM_MAC_DUMP_USAGE_S;
static constexpr int block = 1024;
static inline uint32_t *bank(int n) { return reinterpret_cast<uint32_t *>(0x3fcb0000U + unsigned(n * 65536)); }

struct Rx {
    int64_t us;
    uint8_t len, gain, channel, polarity;
    int16_t quality;
    uint32_t power; // mean I^2+Q^2, last 64 samples, 16 MHz wide (noise included, DC removed)
    bool crcOk, coherent; // coherent: received by zb_demod
    uint8_t data[127];
};
static constexpr unsigned ringSize = 32;
static Rx ring[ringSize];
static std::atomic<unsigned> ringHead, ringTail;
static unsigned ringDropped;
static Rx zRing[ringSize]; // frames from zb_demod; separate because both cores may produce
static std::atomic<unsigned> zHead, zTail;

struct Stats {
    unsigned windows, blocks, lag, misses, syncs, headers, badLen, badCrc, valid, acks;
    uint32_t peak;
    uint64_t cycles;
    unsigned hist[17]; // block cost, 1024-cycle bins
    uint32_t gapPeak;
    uint64_t gapSum;
};
static Stats st;
static uint32_t code[16];
static uint8_t pop[256], prefix[4096];
static uint32_t lut[16][640];
static int16_t pulse[40];
static uint8_t channel;
static bool keepBad;
// A/B switches against the reference (both off = reference behaviour).
static bool dcRemove = false; // subtract the receiver's DC offset, learned per gain index
static int step = 2;          // 2: every other sample as in the reference; 1: all samples
static bool seamFix = false;  // move the samples written before a bank switch to where they belong
static DRAM_ATTR int32_t dcI[128], dcQ[128]; // mean of one sample, Q8
static DRAM_ATTR uint8_t dcSeen[128];
static inline void dcReset() { memset(dcSeen, 0, sizeof dcSeen); }

inline void init() {
    for (int k = 0; k < 40; k++)
        pulse[k] = int16_t(lround(230 * sin(M_PI * k / 40)));
    esp_sdr_turn_retune = false;
    esp_sdr_turn_settle_us = 25;
    for (int k = 0; k < 256; k++)
        pop[k] = uint8_t(__builtin_popcount(unsigned(k)));
    for (int s = 0; s < 16; s++) {
        code[s] = phy::transitions(s);
        auto sign = [&](int c) { return (phy::chips(s) & (0x80000000U >> c)) ? 1 : -1; };
        for (int k = 0; k < 640; k++) {
            int i = sign(k / 40 * 2) * pulse[k % 40];
            int q = k < 20 ? 0 : sign((k - 20) / 40 * 2 + 1) * pulse[(k - 20) % 40];
            lut[s][k] = esp_sdr_tx_word(int16_t(i), int16_t(q));
        }
    }
    for (int i = 0; i < 4096; i++) {
        int d = __builtin_popcount((uint32_t(i) ^ code[0]) & 4095);
        prefix[i] = (d <= 2 || d >= 10);
    }
}
static inline __attribute__((always_inline)) int distance(uint32_t x) {
    return pop[x & 255] + pop[(x >> 8) & 255] + pop[(x >> 16) & 255] + pop[(x >> 24) & 127];
}
namespace { // internal linkage: IRAM_ATTR members must not be COMDAT
struct Stream {
    uint32_t reg[2] = {}, polarity = 0;
    int pos = 0, next = 0, nibble = -4, zeros = 0, phase = 0, oldI = 0, oldQ = 0, midI = 0, midQ = 0;
    int tailI = 0, tailQ = 0;
    const uint32_t *base = nullptr, *cur = nullptr;
    bool stopOnFrame = true, emit = true;
    uint8_t lo = 0;
    uint16_t crc = 0;
    int len = 0, quality = 0;
    uint8_t buf[127];
    inline __attribute__((always_inline)) void reset() {
        next = 0;
        zeros = 0;
        nibble = -4;
        crc = 0;
        quality = 0;
    }
    HOT __attribute__((noinline)) void push(bool ok) {
        unsigned h = ringHead.load(std::memory_order_relaxed);
        if (h - ringTail.load(std::memory_order_acquire) >= ringSize) {
            ++ringDropped;
            return;
        }
        Rx &r = ring[h % ringSize];
        r.us = esp_timer_get_time();
        r.len = uint8_t(len);
        r.crcOk = ok;
        r.coherent = false;
        r.quality = int16_t(quality);
        r.channel = channel;
        r.polarity = polarity & 1;
        const uint32_t *p = cur - 64 < base ? base : cur - 64;
        uint32_t sum = 0;
        r.gain = (p[32] >> 20) & 127;
        int oi = dcSeen[r.gain] ? dcI[r.gain] >> 8 : 0, oq = dcSeen[r.gain] ? dcQ[r.gain] >> 8 : 0;
        for (int k = 0; k < 64; k++) {
            int i = esp_sdr_rx_i(p[k]) - oi, q = esp_sdr_rx_q(p[k]) - oq;
            sum += uint32_t(i * i + q * q);
        }
        r.power = sum >> 6;
        for (int k = 0; k < len; k++)
            r.data[k] = buf[k];
        ringHead.store(h + 1, std::memory_order_release);
    }
    HOT __attribute__((noinline)) bool consume() {
        if (!next) {
            int a = distance(reg[0] ^ code[0]), b = distance(reg[1] ^ code[0]);
            int ea = a > 15 ? 31 - a : a, eb = b > 15 ? 31 - b : b;
            if (ea > 4 && eb > 4)
                return false;
            phase = eb < ea;
            polarity = (phase ? b : a) > 15 ? ~0U : 0;
            next = pos + 32;
            zeros = 1;
            ++st.syncs;
            return false;
        }
        auto w = reg[phase] ^ polarity;
        next += 32;
        int d = distance(w ^ code[0]);
        if (nibble == -4 && d <= 8 && zeros <= 8) {
            if (distance(reg[1 - phase] ^ polarity ^ code[0]) < d)
                phase = 1 - phase;
            ++zeros;
            return false;
        }
        int best = 0;
        for (int s = 1; s < 16; s++) {
            int e = distance(w ^ code[s]);
            if (e < d) {
                d = e;
                best = s;
            }
        }
        if (nibble == -4 && (zeros < 2 || best != 7 || d > 7)) {
            reset();
            return false;
        }
        if (nibble == -3 && (best != 10 || d > 7)) {
            reset();
            return false;
        }
        if (nibble == -3)
            ++st.headers;
        if ((nibble & 1) == 0)
            lo = uint8_t(best);
        uint8_t byte = uint8_t(lo + (best << 4));
        if (nibble == -1) {
            len = byte;
            if (len < 5 || len > 127) {
                ++st.badLen;
                reset();
                return false;
            }
        }
        if (nibble >= 0) {
            quality += d;
            if (nibble & 1) {
                buf[nibble / 2] = byte;
                crc ^= byte;
                for (int i = 0; i < 8; i++)
                    crc = (crc >> 1) ^ ((crc & 1) ? 0x8408 : 0);
                if (nibble + 1 == 2 * len) {
                    bool ok = !crc, ack = ok && len == 5 && (buf[0] & 7) == 2;
                    if (!ok)
                        ++st.badCrc;
                    else {
                        ++st.valid;
                        if (ack)
                            ++st.acks;
                    }
                    if (emit && (ok || keepBad))
                        push(ok);
                    reset();
                    return ok && !ack && stopOnFrame;
                }
            }
        }
        ++nibble;
        return false;
    }
    HOT __attribute__((noinline)) bool feed(const uint32_t *data) {
        if (!dcRemove)
            return step == 1 ? run<1, false>(data) : run<2, false>(data);
        // The offset is learned from 64 samples per block, kept per gain index.
        unsigned g = (data[64] >> 20) & 127, gEnd = (data[block - 1] >> 20) & 127;
        if (g == gEnd) {
            int sumI = 0, sumQ = 0;
            for (int k = 8; k < block; k += 16) {
                sumI += esp_sdr_rx_i(data[k]);
                sumQ += esp_sdr_rx_q(data[k]);
            }
            sumI *= 4, sumQ *= 4; // Q8 means
            if (!dcSeen[g]) {
                dcI[g] = sumI, dcQ[g] = sumQ;
                dcSeen[g] = 1;
            } else {
                dcI[g] += (sumI - dcI[g]) >> 5;
                dcQ[g] += (sumQ - dcQ[g]) >> 5;
            }
        }
        offI = dcSeen[g] ? (dcI[g] * (8 / step) + 128) >> 8 : 0; // one-chip integral
        offQ = dcSeen[g] ? (dcQ[g] * (8 / step) + 128) >> 8 : 0;
        return step == 1 ? run<1, true>(data) : run<2, true>(data);
    }
    int offI = 0, offQ = 0;
    template <int S, bool DC> HOT __attribute__((noinline)) bool run(const uint32_t *data) {
        base = data;
        const int oI = offI, oQ = offQ;
        for (int k = 0; k < block; k += 8) {
            int a = 0, b = 0, c = 0, d = 0;
#pragma GCC unroll 4
            for (int j = 0; j < 4; j += S) {
                uint32_t x = data[k + j], y = data[k + j + 4];
                a += esp_sdr_rx_i(x);
                b += esp_sdr_rx_q(x);
                c += esp_sdr_rx_i(y);
                d += esp_sdr_rx_q(y);
            }
            int i = a + c, q = b + d, u = a + tailI, v = b + tailQ;
            if (DC)
                i -= oI, q -= oQ, u -= oI, v -= oQ;
            reg[0] = reg[0] * 2 + (oldI * q > oldQ * i);
            reg[1] = reg[1] * 2 + (midI * v > midQ * u);
            oldI = i;
            oldQ = q;
            midI = u;
            midQ = v;
            tailI = c;
            tailQ = d;
            ++pos;
            if (next ? pos == next : (prefix[reg[0] & 4095] | prefix[reg[1] & 4095])) {
                cur = data + k + 8;
                if (consume())
                    return true;
            }
        }
        return false;
    }
};
} // namespace
static DRAM_ATTR Stream stream;

// Tap: instead of decoding, keep the live loop's own blocks (across bank switches) around a burst
// of energy, so the seam handling can be checked offline against real packets.
static constexpr int tapBlocks = 8;
static uint32_t *tap;
static int tapNext, tapLeft; // tapLeft < 0: still waiting for the trigger
static uint32_t tapThreshold;
static bool tapSfd; // decode as usual and trigger on the start-of-frame delimiter instead
static IRAM_ATTR bool tapBlock(const uint32_t *data) {
    memcpy(tap + (tapNext++ % tapBlocks) * block, data, block * 4);
    if (tapSfd) {
        unsigned before = st.headers;
        stream.feed(data);
        if (tapLeft < 0) {
            if (st.headers != before)
                tapLeft = tapBlocks - 4; // 3 to 4 blocks up to the SFD, 4 after
            return false;
        }
        return --tapLeft == 0;
    }
    if (tapLeft < 0) {
        int sum = 0, sI = 0, sQ = 0;
        for (int k = 0; k < block; k += 8) {
            int i = esp_sdr_rx_i(data[k]), q = esp_sdr_rx_q(data[k]);
            sum += i * i + q * q, sI += i, sQ += q;
        }
        sI >>= 7, sQ >>= 7;
        if (uint32_t(sum >> 7) - uint32_t(sI * sI + sQ * sQ) > tapThreshold && tapNext > 1)
            tapLeft = tapBlocks - 2;
        return false;
    }
    return --tapLeft == 0;
}
// The bank switch lands a few samples after the block boundary. The reference leaves those samples
// in the old bank and decodes stale words in their place. Here the old bank's tail is marked one
// visit ahead, so the exact split is visible; the words are carried into the next block.
static constexpr uint32_t sentinel = 0xa5a0055a; // samples never set bits 31:28
static constexpr int seamMark = 48;
static DRAM_ATTR uint32_t carry[block / 2];
static unsigned seamWords, seamBad;
static inline __attribute__((always_inline)) int seam(uint32_t *b, uint32_t from, int carried, int late, bool marked) {
    for (int k = 0; k < carried; k++)
        b[from + uint32_t(k)] = carry[k];
    uint32_t *end = b + ((from + block) & 16383);
    int n = late;
    if (marked && late < seamMark) {
        for (n = 0; n < seamMark && end[n] != sentinel; n++)
            ;
        if (n > late || n + 3 < late)
            ++seamBad; // the split should be within a few samples of the index read after the switch
    }
    for (int k = 0; k < n; k++)
        carry[k] = end[k];
    end = b + ((from + 3 * block) & 16383);
    for (int k = 0; k < seamMark; k++)
        end[k] = sentinel;
    seamWords += unsigned(n);
    return n;
}
static IRAM_ATTR bool listen(int us) {
    uint32_t saved = REG_READ(usage), base = saved & ~mask;
    REG_WRITE(ctrl, 0);
    REG_WRITE(0x60033d90, 0xc2040);
    REG_WRITE(usage, base | (4u << shift));
    constexpr uint32_t run = BIT(31) | BIT(17) | BIT(16) | BIT(14);
    uint32_t t = esp_cpu_get_cycle_count();
    REG_WRITE(ctrl, run);
    int active = 2;
    uint32_t from = ((REG_READ(idx) & 16383) / block) * block;
    bool found = false;
    int carried = 0;
    ++st.windows;
    for (int i = 0; i < us / 64; i++) {
        while (((REG_READ(idx) - from) & 16383) < block) {
            if (esp_cpu_get_cycle_count() - t > uint32_t(us + 300) * 240)
                goto finish;
        }
        int next = 3 - active;
        REG_WRITE(usage, base | (1u << (shift + next)));
        uint32_t now = esp_cpu_get_cycle_count();
        uint32_t late = (REG_READ(idx) - from - block) & 16383;
        if (late > st.lag)
            st.lag = late;
        if (late > block / 2) {
            ++st.misses;
            break;
        }
        if (seamFix)
            carried = seam(bank(active), from, carried, int(late), i >= 2);
        found = tap ? tapBlock(bank(active) + from) : stream.feed(bank(active) + from);
        uint32_t cost = esp_cpu_get_cycle_count() - now;
        if (cost > st.peak)
            st.peak = cost;
        st.cycles += cost;
        ++st.blocks;
        ++st.hist[cost / 1024 < 16 ? cost / 1024 : 16];
        if (found)
            break;
        active = next;
        from = (from + block) & 16383;
    }
finish:
    REG_WRITE(ctrl, 0);
    REG_WRITE(usage, saved);
    return found;
}
// ---- zb_demod in the same capture engine -------------------------------------------------------
// Difference from listen(): the block handed over is exactly what was written to the bank, from one
// switch to the next, so nothing is copied and no sample is lost however late the switch comes (the
// bank keeps filling; it holds 1024 us). A late block makes the next one shorter or, if more than
// 64 us behind, longer. dcRemove and seamFix are not used: zb_demod removes DC itself, and exact run
// lengths take the place of the seam repair.
static bool coherent = false;   // receiver choice: zb_demod instead of Stream
static int cutAtEnd = 0; // 1: end a block 2 us after the predicted frame end (ACK path); 2: and use
                         // blocks of 256 samples from the PHR on: the last one then takes less time.
                         // (Shrinking has to start early: decoding a block takes 3/4 of its length.)
static constexpr uint32_t splitTypical = 1; // index read after the switch minus the real split: 0 to 2
static DRAM_ATTR unsigned splitHist[9], unmarked, cuts, behind[8]; // behind: lateness, 128-sample bins
static DRAM_ATTR uint32_t zPos;
static DRAM_ATTR const uint32_t *zBank;
static DRAM_ATTR Rx *zSelf; // self-test: keep the frame here instead of printing it
static DRAM_ATTR unsigned zSelfCount;
static IRAM_ATTR uint32_t zNow() { return zPos + ((REG_READ(idx) - zPos) & 16383); }
extern "C" void zdem_on_frame(const uint8_t *psdu, unsigned len, bool ok, unsigned err, uint32_t end); // zdem.h
extern "C" IRAM_ATTR void zdem_on_frame(const uint8_t *psdu, unsigned len, bool ok, unsigned err, uint32_t end) {
    Rx *r = zSelf;
    unsigned h = 0;
    if (!r) {
        if (!ok && !keepBad)
            return;
        h = zHead.load(std::memory_order_relaxed);
        if (h - zTail.load(std::memory_order_acquire) >= ringSize) {
            ++ringDropped;
            return;
        }
        r = &zRing[h % ringSize];
    } else
        ++zSelfCount;
    r->us = esp_timer_get_time();
    r->len = uint8_t(len);
    r->crcOk = ok;
    r->coherent = true;
    r->quality = int16_t(err);
    r->channel = channel;
    r->polarity = 0;
    r->power = 0;
    r->gain = 0;
    for (unsigned k = 0; k < len; k++)
        r->data[k] = psdu[k];
    if (zSelf)
        return;
    // Mean power of 64 samples before the frame end; they may lie in the other bank, then none.
    if (int32_t(end - 80 - zPos) >= 0) {
        int sum = 0, si = 0, sq = 0;
        for (int k = 0; k < 64; k++) {
            uint32_t w = zBank[(end - 80 + uint32_t(k)) & 16383];
            int i = esp_sdr_rx_i(w), q = esp_sdr_rx_q(w);
            sum += i * i + q * q, si += i, sq += q;
            r->gain = (w >> 20) & 127;
        }
        int p = (sum >> 6) - ((si / 64) * (si / 64) + (sq / 64) * (sq / 64));
        r->power = uint32_t(p > 0 ? p : 0);
    }
    zHead.store(h + 1, std::memory_order_release);
}
// Paired comparison: core 0 copies each block out of the bank while core 1 runs zb_demod on it, then
// runs the bring-up decoder on the copy. Both receivers see the same samples.
static bool paired = false;
static constexpr uint32_t copySize = 4096; // samples, power of two
static uint32_t *copyRing; // from the heap, only while pairing
static DRAM_ATTR std::atomic<uint32_t> jobSeq, jobTaken, pairStop;
static DRAM_ATTR const uint32_t *volatile jobBank;
static DRAM_ATTR volatile uint32_t jobFrom, jobCount;
static DRAM_ATTR unsigned pairLost; // copies that overran the decoder on core 0
static DRAM_ATTR unsigned pairBlocks;
static TaskHandle_t pairHandle;
static std::atomic<int> pairState; // 0 idle, 1 asked, 2 running
// Runs on core 0 for one window.
static IRAM_ATTR void pairWindow() {
    uint32_t seen = jobSeq.load(), head = 0, tail = 0;
    while (!pairStop.load(std::memory_order_acquire)) {
        uint32_t s = jobSeq.load(std::memory_order_acquire);
        if (s != seen) {
            seen = s;
            const uint32_t *b = jobBank;
            uint32_t at = jobFrom & 16383, n = jobCount;
            while (n) { // both rings wrap
                uint32_t to = head & (copySize - 1), m = n;
                m = m < copySize - to ? m : copySize - to;
                m = m < 16384 - at ? m : 16384 - at;
                memcpy(copyRing + to, b + at, m * 4);
                head += m, n -= m, at = (at + m) & 16383;
            }
            if (head - tail > copySize) { // start afresh with the next whole block
                ++pairLost;
                tail = (head + block - 1) & ~uint32_t(block - 1);
                stream.reset();
            }
            jobTaken.store(s, std::memory_order_release);
        }
        if (int32_t(head - tail) >= block) {
            stream.feed(copyRing + (tail & (copySize - 1)));
            tail += block;
            ++pairBlocks;
        }
    }
}
[[maybe_unused]] static void pairTask(void *) {
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        pairState = 2;
        pairWindow();
        pairState = 0;
    }
}
static IRAM_ATTR void stopCoherent(uint32_t saved) {
    zdem_now = nullptr;
    REG_WRITE(ctrl, 0);
    REG_WRITE(usage, saved);
}
static IRAM_ATTR void listenCoherent(int us) {
    uint32_t saved = REG_READ(usage), base = saved & ~mask;
    REG_WRITE(ctrl, 0);
    REG_WRITE(0x60033d90, 0xc2040);
    REG_WRITE(usage, base | (4u << shift));
    uint32_t t = esp_cpu_get_cycle_count();
    REG_WRITE(ctrl, BIT(31) | BIT(17) | BIT(16) | BIT(14));
    int active = 2;
    zPos = (REG_READ(idx) & 16383) + 8; // the first few words may still be stale
    uint32_t grid = (zPos & ~1023u) + 1024, markedAt[3] = {1, 1, 1}; // 1: never a block boundary
    while (((REG_READ(idx) - zPos) & 16383) > 8192) {} // until the start position has been reached
    zdem_reset();
    zdem_now = zNow;
    ++st.windows;
    while (esp_cpu_get_cycle_count() - t < uint32_t(us) * 240) {
        uint32_t target = grid, end;
        if (cutAtEnd && zdem_frame_end(&end)) {
            int32_t rest = int32_t(end + 32 - zPos);
            if (rest > 0 && int32_t(end + 32 - grid) < 0)
                target = end + 32, ++cuts;
            if (cutAtEnd == 2 && rest > 384 && int32_t(zPos + 256 - grid) < 0)
                target = zPos + 256;
        }
        while (((REG_READ(idx) - zPos) & 16383) < target - zPos)
            if (esp_cpu_get_cycle_count() - t > uint32_t(us + 300) * 240)
                { stopCoherent(saved); return; } // capture stopped
        // The other core must have copied the previous block before its bank is given back.
        while (paired && jobTaken.load(std::memory_order_acquire) != jobSeq.load(std::memory_order_relaxed)) {}
        int next = 3 - active;
        REG_WRITE(usage, base | (1u << (shift + next)));
        uint32_t now = esp_cpu_get_cycle_count(), seen = zNow(), late = seen - target;
        if (late > st.lag)
            st.lag = late;
        ++behind[late / 128 < 7 ? late / 128 : 7];
        if (seen - zPos > 14 * 1024) { // the bank is about to wrap onto itself
            ++st.misses;
            stopCoherent(saved);
            return;
        }
        uint32_t *b = bank(active), split = seen - splitTypical;
        if (markedAt[active] == target && late < seamMark) {
            uint32_t n = 0;
            while (n < seamMark && b[(target + n) & 16383] != sentinel)
                ++n;
            split = target + n;
            uint32_t d = seen - split;
            ++splitHist[d < 8 ? d : 8];
        } else
            ++unmarked;
        while (int32_t(grid - split) <= 0)
            grid += 1024;
        markedAt[active] = grid + 1024; // where this bank's next turn should end
        for (int k = 0; k < seamMark; k++)
            b[(grid + 1024 + uint32_t(k)) & 16383] = sentinel;
        zBank = b;
        uint32_t n = split - zPos, at = zPos & 16383, first = 16384 - at;
        if (paired) {
            jobBank = b;
            jobFrom = zPos;
            jobCount = n;
            jobSeq.fetch_add(1, std::memory_order_release);
        }
        if (n <= first)
            zdem_feed(b + at, n, zPos);
        else {
            zdem_feed(b + at, first, zPos);
            zdem_feed(b, n - first, zPos + first);
        }
        zPos = split;
        uint32_t cost = esp_cpu_get_cycle_count() - now;
        if (cost > st.peak)
            st.peak = cost;
        st.cycles += cost;
        ++st.blocks;
        ++st.hist[cost / 1024 < 16 ? cost / 1024 : 16];
        active = next;
    }
    stopCoherent(saved);
}
static uint32_t lastEnd;
static bool lastValid;
[[maybe_unused]] static bool receive(int us, bool stopOnFrame) {
    esp_sdr_rx_gain_refresh();
    stream = Stream{};
    stream.stopOnFrame = stopOnFrame;
    if (paired) {
        vTaskDelay(2); // lets core 0 print
        stream.stopOnFrame = false;
        jobTaken = jobSeq.load();
        pairStop = 0;
        pairState = 1;
        xTaskNotifyGive(pairHandle);
        while (pairState != 2) {}
        esp_rom_delay_us(5);
    }
    auto key = XTOS_SET_INTLEVEL(XCHAL_EXCM_LEVEL);
    if (lastValid) {
        uint32_t gap = esp_cpu_get_cycle_count() - lastEnd;
        st.gapSum += gap;
        if (gap > st.gapPeak)
            st.gapPeak = gap;
    }
    bool ok = false;
    if (coherent && !tap)
        listenCoherent(us);
    else
        ok = listen(us);
    lastEnd = esp_cpu_get_cycle_count();
    lastValid = true;
    XTOS_RESTORE_INTLEVEL(key);
    pairStop = 1;
    while (paired && pairState) {}
    return ok;
}

// Transmit: uplink.h's bank-refill sender. M1 calls it only for beacon requests.
static uint8_t packet[133];
static int lengths[13], prev[12], nr;
static uint32_t txBegin, txEnd; // front-end switch cost, cycles
static inline int symbol(int n) { return (packet[n / 2] >> ((n & 1) * 4)) & 15; }
static void fill(int k, int symbols) {
    uint32_t *dst = bank(2 - k % 3);
    int sign = prev[k], gap = k ? ESP_SDR_SEAM_CYCLES / 6 : 0;
    int end = 24 * k + 24 < symbols ? 24 * k + 24 : symbols;
    for (int j = 24 * k; j < end; j++) {
        int s = symbol(j);
        memcpy(dst, lut[s] + gap, size_t((640 - gap) * 4));
        for (int t = gap; t < 20; t++)
            dst[t - gap] |= esp_sdr_tx_word(0, int16_t(sign * pulse[t + 20]));
        sign = (phy::chips(s) & 1) ? 1 : -1;
        dst += 640 - gap;
        gap = 0;
    }
    if (k == nr - 1) {
        for (int t = 0; t < 20; t++)
            dst[t] = esp_sdr_tx_word(0, int16_t(sign * pulse[t + 20]));
        memset(dst + 20, 0, 80);
    }
}
// Beacon Request (IEEE 802.15.4 MAC command 7), the only frame this firmware can send.
[[maybe_unused]] static IRAM_ATTR bool sendBeaconRequest(uint8_t seq, int gain) {
    const uint8_t body[8] = {0x03, 0x08, seq, 0xff, 0xff, 0xff, 0xff, 0x07};
    constexpr int len = sizeof(body), symbols = 2 * (len + 8);
    memset(packet, 0, 4);
    packet[4] = 0xa7;
    packet[5] = len + 2;
    memcpy(packet + 6, body, len);
    uint16_t crc = phy::fcs(body, len);
    packet[len + 6] = uint8_t(crc);
    packet[len + 7] = uint8_t(crc >> 8);
    nr = (symbols + 23) / 24; // 2 banks, so no refill while playing
    for (int k = 0; k < nr; k++) {
        lengths[k] = int(unsigned((symbols - 24 * k < 24 ? symbols - 24 * k : 24) * 640) -
                         (k ? ESP_SDR_SEAM_CYCLES / 6 : 0) + (k == nr - 1 ? 40 : 0));
        prev[k] = k ? ((phy::chips(symbol(24 * k - 1)) & 1) ? 1 : -1) : 0;
        fill(k, symbols);
    }
    esp_sdr_tx_set_gain(gain);
    uint32_t c0 = esp_cpu_get_cycle_count();
    if (esp_sdr_dac_begin(ESP_SDR_RATE_40MSPS))
        return false;
    txBegin = esp_cpu_get_cycle_count() - c0;
    uint32_t base = REG_READ(usage) & ~mask;
    auto irq = XTOS_SET_INTLEVEL(XCHAL_EXCM_LEVEL);
    bool ok = true;
    uint32_t mode = BIT(31) | uint32_t(lengths[0]);
    REG_WRITE(usage, base | (4u << shift));
    REG_WRITE(dac, 0);
    REG_WRITE(dac, mode);
    for (int k = 0; k < nr; k++) {
        uint32_t started = esp_cpu_get_cycle_count();
        esp_rom_delay_us(20);
        REG_WRITE(dac, mode | BIT(19));
        REG_WRITE(dac, mode);
        uint32_t next = base | (1u << (shift + 2 - (k + 1) % 3));
        mode = BIT(31) | uint32_t(lengths[k + 1]);
        while (!(REG_READ(dac) & BIT(18))) {
            if (esp_cpu_get_cycle_count() - started > 130000) {
                ok = false;
                break;
            }
        }
        if (!ok || k + 1 == nr)
            break;
        REG_WRITE(usage, next);
        REG_WRITE(dac, 0);
        REG_WRITE(dac, mode);
    }
    XTOS_RESTORE_INTLEVEL(irq);
    c0 = esp_cpu_get_cycle_count();
    esp_sdr_dac_end();
    txEnd = esp_cpu_get_cycle_count() - c0;
    return ok;
}
} // namespace zrx
