// M1 radio bring-up for the Waveshare ESP32-S3-LCD-1.28. Line commands on UART0, 115200 8N1.
// SPDX-License-Identifier: AGPL-3.0-or-later AND MIT
// Links esp_sdr GPL-3.0-or-later and sdr_os AGPL-3.0-or-later.
// The self-test waveform generator is adapted from daniloc/esp32s3-zigbee-sdr src/radio.h
// (MIT, Copyright (c) 2026 Danilo Campos); see third_party/esp32s3-zigbee-sdr/LICENSE.
#include <stdio.h>
#include <stdlib.h>
#include "driver/uart.h"
#include "driver/uart_vfs.h"
#include "esp_app_desc.h"
#include "esp_chip_info.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_idf_version.h"
#include "esp_mac.h"
#include "esp_random.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "sdr_os.h"
#include "zrx.h"

static QueueHandle_t commands;
static int channel = 15, gainIndex = -1, lpf = -1, windowUs = 11520;
static bool running = false, continuous = false;
// "improved 1" turns on what M1 found necessary; "improved 0" is the reference receiver.
static void improved(bool on) {
    zrx::dcRemove = zrx::seamFix = continuous = on;
    windowUs = on ? 100000 : 11520;
    gainIndex = on ? 64 : -1; // the Wi-Fi AGC hunts inside packets
    esp_sdr_rx_set_gain(gainIndex);
    zrx::dcReset();
}
static int mhzOf(int ch) { return 2405 + 5 * (ch - 11); }
// Exact comparison, for values that are set and not computed: a table entry never written, a typed number.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wfloat-equal"
static inline bool same(float a, float b) { return a == b; }
#pragma GCC diagnostic pop
static inline bool on(float v) { return !same(v, 0); } // a typed switch: anything but 0

static void info() {
    esp_chip_info_t c;
    esp_chip_info(&c);
    uint32_t id = 0, size = 0;
    esp_flash_read_id(nullptr, &id);
    esp_flash_get_physical_size(nullptr, &size);
    uint8_t mac[6];
    esp_efuse_mac_get_default(mac);
    printf("hello: ESP32-S3 rev v%d.%d, %d cores, flash id 0x%06lx %lu MB, mac %02x:%02x:%02x:%02x:%02x:%02x\n",
           c.revision / 100, c.revision % 100, c.cores, static_cast<unsigned long>(id), size >> 20,
           mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    printf("idf %s, app elf %s, reset reason %d\n", esp_get_idf_version(), esp_app_get_elf_sha256_str(),
           esp_reset_reason());
}
static void mem() {
    printf("heap free=%u min=%u largest=%u (internal 8-bit)\n",
           heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
           heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
           heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    zrx::Stream *s = &zrx::stream;
    auto feed = &zrx::Stream::feed;
    auto consume = &zrx::Stream::consume;
#pragma GCC diagnostic push
// A member function's address as a plain pointer is a GCC extension ("Bound member functions"). It is wanted
// here: the line shows where the linker put the decoder.
#pragma GCC diagnostic ignored "-Wpedantic"
    printf("feed=%p consume=%p listen=%p stream=%p\n", reinterpret_cast<void *>(s->*feed),
           reinterpret_cast<void *>(s->*consume),
           reinterpret_cast<void *>(reinterpret_cast<uintptr_t>(zrx::listen)), static_cast<void *>(s));
#pragma GCC diagnostic pop
}
static int tune(int ch, bool print) {
    int64_t t = esp_timer_get_time();
    int err = esp_sdr_set_freq(uint32_t(mhzOf(ch)));
    t = esp_timer_get_time() - t;
    if (!err || err == -ERANGE)
        channel = zrx::channel = uint8_t(ch), zrx::dcReset();
    if (print || err)
        printf("tune ch=%d %d MHz err=%d time=%lld us\n", ch, mhzOf(ch), err, t);
    return err;
}

struct Burst {
    float i = 0, q = 0, wide = 0, narrow = 0, peakBlock = 0, gain = 0;
    int peak = 0, clip = 0, gmin = 255, gmax = 0, n = 0;
};
// Statistics over raw bursts. "narrow" is an 8-sample boxcar (first null at +-2 MHz), a crude
// single-channel energy; "peakBlock" is the strongest 128 us of it.
static bool measure(int bursts, Burst &o) {
    int64_t si = 0, sq = 0, sw = 0, sg = 0;
    double sn = 0;
    for (int b = 0; b < bursts; b++) {
        esp_sdr_rx_burst r{};
        uint64_t t0;
        int err = esp_sdr_rx_capture_at(ESP_SDR_RATE_16MSPS, 16380, &r, 0, 0, &t0);
        if (err) {
            printf("capture err=%d\n", err);
            return false;
        }
        int ai = 0, aq = 0, nn = 0;
        int64_t blk = 0;
        for (size_t k = 0; k < r.count; k++) {
            uint32_t w = r.words[k];
            int i = esp_sdr_rx_i(w), q = esp_sdr_rx_q(w), g = (w >> 20) & 255;
            int m = abs(i) > abs(q) ? abs(i) : abs(q);
            si += i, sq += q, sg += g;
            sw += i * i + q * q;
            if (m > o.peak) o.peak = m;
            if (m >= 511) o.clip++;
            if (g < o.gmin) o.gmin = g;
            if (g > o.gmax) o.gmax = g;
            ai += i, aq += q;
            if ((k & 7) == 7) {
                blk += int64_t(ai) * ai + int64_t(aq) * aq;
                ai = aq = 0;
                if (++nn == 256) {
                    float p = float(blk) / (256.0f * 64);
                    if (p > o.peakBlock) o.peakBlock = p;
                    sn += double(blk);
                    blk = nn = 0;
                }
            }
        }
        sn += double(blk);
        o.n = int(size_t(o.n) + r.count);
        if (bursts > 1)
            vTaskDelay(pdMS_TO_TICKS(7)); // decorrelate from periodic traffic
    }
    o.i = float(si) / float(o.n);
    o.q = float(sq) / float(o.n);
    float dc = o.i * o.i + o.q * o.q;
    o.wide = float(sw) / float(o.n) - dc;
    o.narrow = float(sn / (o.n / 8) / 64 - double(dc));
    o.peakBlock -= dc;
    o.gain = float(sg) / float(o.n);
    return true;
}
static float db(float p) { return 10 * log10f(p > 1e-3f ? p : 1e-3f); }
static void scan(int bursts) {
    int back = channel;
    printf("scan bursts=%d gain=%d lpf=%d (dB re 1 LSB^2, long-term DC removed)\n", bursts, gainIndex, lpf);
    for (int ch = 11; ch <= 26; ch++) {
        int64_t t = esp_timer_get_time();
        int err = tune(ch, false);
        t = esp_timer_get_time() - t;
        Burst b;
        if (!measure(bursts, b)) break;
        printf("E ch=%d mhz=%d err=%d tune=%lldus dc=%.1f,%.1f wide=%.1fdB narrow=%.1fdB max128us=%.1fdB "
               "peak=%d clip=%d gain=%.1f[%d..%d]\n",
               ch, mhzOf(ch), err, t, double(b.i), double(b.q), double(db(b.wide)), double(db(b.narrow)), double(db(b.peakBlock)), b.peak, b.clip,
               double(b.gain), b.gmin, b.gmax);
    }
    tune(back, false);
}
static void gains(int bursts) {
    printf("gain sweep ch=%d bursts=%d\n", channel, bursts);
    for (int g = 0; g <= 82; g += 2) {
        if (esp_sdr_rx_set_gain(g)) { printf("G index=%d refused\n", g); break; }
        Burst b;
        if (!measure(bursts, b)) break;
        printf("G index=%d wide=%.1fdB narrow=%.1fdB dc=%.1f,%.1f peak=%d clip=%d word_gain=%d..%d\n", g,
               double(db(b.wide)), double(db(b.narrow)), double(b.i), double(b.q), b.peak, b.clip, b.gmin, b.gmax);
    }
    esp_sdr_rx_set_gain(gainIndex);
}
static void clearStats() {
    memset(&zrx::st, 0, sizeof zrx::st);
    zrx::ringDropped = zrx::seamWords = zrx::seamBad = 0;
    zrx::lastValid = false;
    zdem_clear();
    memset(zrx::splitHist, 0, sizeof zrx::splitHist);
    memset(zrx::behind, 0, sizeof zrx::behind);
    zrx::unmarked = zrx::cuts = zrx::pairBlocks = zrx::pairLost = 0;
}
static void report(const char *tag) {
    auto &s = zrx::st;
    if (zrx::paired) // both decoders on the same samples; the second line is zb_demod
        printf("PAIR bringup sync=%u sfd=%u badlen=%u badcrc=%u valid=%u blocks=%u overruns=%u\n", s.syncs, s.headers,
               s.badLen, s.badCrc, s.valid, zrx::pairBlocks, zrx::pairLost);
    if (zrx::coherent) {
        zdem_stats_t z;
        zdem_stats(&z);
        s.syncs = z.sync, s.headers = z.sfd, s.valid = z.good, s.badCrc = z.bad, s.badLen = z.aborted;
    }
    printf("rx=%s ", zrx::coherent ? "zb_demod" : "bringup");
    printf("%s ch=%d gain=%d windows=%u blocks=%u lag=%u cost_max=%lu cost_avg=%lu/15360 misses=%u sync=%u "
           "sfd=%u badlen=%u badcrc=%u valid=%u acks=%u dropped=%u gap_avg=%luus gap_max=%luus seam=%u/%u\n",
           tag, channel, gainIndex, s.windows, s.blocks, s.lag, static_cast<unsigned long>(s.peak),
           static_cast<unsigned long>(s.blocks ? s.cycles / s.blocks : 0), s.misses, s.syncs, s.headers, s.badLen,
           s.badCrc, s.valid, s.acks, zrx::ringDropped,
           static_cast<unsigned long>(s.windows > 1 ? s.gapSum / (s.windows - 1) / 240 : 0), static_cast<unsigned long>(s.gapPeak) / 240, zrx::seamWords, zrx::seamBad);
}
static void hist() {
    printf("cost histogram (1024-cycle bins):");
    for (unsigned v : zrx::st.hist) printf(" %u", v);
    printf("\n");
}
static void zcost() {
    int taps, phases;
    zdem_config(&taps, &phases);
    static const char *const names[] = {"search", "train", "data"};
    for (int k = 0; k < ZDEM_KINDS; k++) {
        auto &c = zdem_cost[k];
        printf("ZC %s taps=%d phases=%d n=%lu avg=%lu avg1024=%lu max=%lu over=%lu hist512:", names[k], taps, phases,
               static_cast<unsigned long>(c.n), static_cast<unsigned long>(c.n ? c.cycles / c.n : 0),
               static_cast<unsigned long>(c.samples ? c.cycles * 1024 / c.samples : 0), static_cast<unsigned long>(c.max), static_cast<unsigned long>(c.over));
        for (int b = 0; b < ZDEM_BINS; b++)
            if (c.hist[b]) printf(" %d:%lu", b * 512, static_cast<unsigned long>(c.hist[b]));
        printf("\n");
    }
    zdem_stats_t z;
    zdem_stats(&z);
    printf("ZL ends=%lu end_to_callback samples min=%lu avg=%lu max=%lu (16 per us) cuts=%u unmarked=%u split:", static_cast<unsigned long>(z.ends),
           z.ends ? z.late_min : 0, static_cast<unsigned long>(z.ends ? z.late_sum / z.ends : 0), static_cast<unsigned long>(z.late_max), zrx::cuts, zrx::unmarked);
    for (unsigned v : zrx::splitHist) printf(" %u", v);
    printf(" behind128:");
    for (unsigned v : zrx::behind) printf(" %u", v);
    printf("\n");
}
static void listenFor(int ms) {
    int64_t end = esp_timer_get_time() + ms * 1000LL;
    while (esp_timer_get_time() < end)
        zrx::receive(windowUs, !continuous);
}
static void sweep(int ms, int rounds) {
    int back = channel;
    for (int r = 0; r < rounds; r++)
        for (int ch = 11; ch <= 26; ch++) {
            tune(ch, false);
            clearStats();
            listenFor(ms);
            report("S");
        }
    tune(back, false);
}
// Receivers in turn on one channel, in the order bringup, zb_demod, zb_demod, bringup.
static void ab(int ms, int slots) {
    bool back = zrx::coherent;
    for (int n = 0; n < slots; n++) {
        zrx::coherent = (n & 3) == 1 || (n & 3) == 2;
        clearStats();
        int64_t t = esp_timer_get_time();
        listenFor(ms);
        printf("AB t0=%lld t1=%lld ", t, esp_timer_get_time());
        report("slot");
        if (zrx::coherent) zcost();
    }
    zrx::coherent = back;
}
// Decoder self-test with synthetic samples: no radio involved. Shows that the ported decoder works
// on target and what a block costs while it is decoding.
static float gauss() {
    float u = (float(esp_random()) + 1.0f) / 4294967297.0f, v = float(esp_random()) / 4294967296.0f;
    return sqrtf(-2 * logf(u)) * cosf(6.2831853f * v);
}
static int8_t noiseTab[8192]; // unit variance = 32
static float sinTab[1024];
static inline float tsin(float turns) { return sinTab[int(turns * 1024) & 1023]; }
static zrx::Rx zselfFrame;
static void self(int frames, int len, float snr, float khz, int amp, int dc) {
    if (len < 2 || len > 127) { printf("self: length 2..127 only\n"); return; } // the frame buffer holds no more
    int64_t t0 = esp_timer_get_time();
    if (same(sinTab[256], 0)) {
        for (int k = 0; k < 1024; k++) sinTab[k] = sinf(6.2831853f * float(k) / 1024);
        for (auto &x : noiseTab) { float g = gauss() * 32; x = int8_t(g > 127 ? 127 : g < -127 ? -127 : g); }
    }
    static float half[16];
    for (int k = 0; k < 16; k++) half[k] = sinf(3.14159265f * float(k) / 16);
    zrx::dcReset();
    zdem_clear();
    static uint32_t zAt;
    auto keep = zrx::st;
    bool wasContinuous = continuous;
    memset(&zrx::st, 0, sizeof zrx::st);
    uint32_t *buf = zrx::bank(1);
    // SNR is defined in a 2 MHz bandwidth; the simulated noise is white over 16 MHz.
    float sigma = float(amp) * powf(10, -snr / 20) * sqrtf(8) / sqrtf(2);
    unsigned match = 0;
    for (int f = 0; f < frames; f++) {
        uint8_t pkt[133] = {0, 0, 0, 0, 0xa7, uint8_t(len)};
        esp_fill_random(pkt + 6, size_t(len - 2));
        pkt[6] = 0x41;
        uint16_t crc = phy::fcs(pkt + 6, len - 2);
        pkt[len + 4] = uint8_t(crc);
        pkt[len + 5] = uint8_t(crc >> 8);
        int nchips = (len + 6) * 64, lead = int(200 + esp_random() % 1024);
        int total = nchips * 8 + 8 + lead;
        zrx::stream = zrx::Stream{};
        zrx::stream.emit = false;
        zrx::zSelf = &zselfFrame;
        zrx::zSelfCount = 0;
        zrx::stream.stopOnFrame = true;
        auto chip = [&](int j) {
            if (j < 0 || j >= nchips) return 0;
            int s = (pkt[j / 64] >> ((j & 32) ? 4 : 0)) & 15;
            return int((phy::chips(s) >> (31 - j % 32)) & 1) * 2 - 1;
        };
        float dphi = khz / 16000, phi = float(esp_random() & 1023) / 1024.0f;
        uint32_t seed = esp_random();
        for (int at = 0; at < total + zrx::block; at += zrx::block) {
            for (int k = 0; k < zrx::block; k++, phi += dphi) {
                if (phi >= 1) phi -= 1;
                if (phi < 0) phi += 1;
                int t = at + k - lead;
                float i = t >= 0 ? float(chip(t / 16 * 2)) * half[t % 16] : 0;
                float q = t >= 8 ? float(chip((t - 8) / 16 * 2 + 1)) * half[(t - 8) % 16] : 0;
                float c = tsin(phi + .25f), s = tsin(phi);
                seed = seed * 1664525 + 1013904223;
                int a = lroundf(float(amp) * (i * c - q * s) + sigma / 32 * noiseTab[seed >> 19]) + dc;
                int b = lroundf(float(amp) * (i * s + q * c) + sigma / 32 * noiseTab[(seed >> 6) & 8191]) + dc;
                a = a < -512 ? -512 : a > 511 ? 511 : a;
                b = b < -512 ? -512 : b > 511 ? 511 : b;
                buf[k] = (uint32_t(a & 1023) << 10) | (b & 1023);
            }
            auto key = XTOS_SET_INTLEVEL(XCHAL_EXCM_LEVEL);
            uint32_t c0 = esp_cpu_get_cycle_count();
            bool found = false;
            if (zrx::coherent) {
                zdem_feed(buf, zrx::block, zAt);
                zAt += zrx::block;
            } else
                found = zrx::stream.feed(buf);
            c0 = esp_cpu_get_cycle_count() - c0;
            XTOS_RESTORE_INTLEVEL(key);
            zrx::st.cycles += c0;
            zrx::st.blocks++;
            if (c0 > zrx::st.peak) zrx::st.peak = c0;
            if (zrx::coherent) {
                if (!zrx::zSelfCount) continue;
                if (zselfFrame.crcOk && zselfFrame.len == len && !memcmp(zselfFrame.data, pkt + 6, size_t(len))) match++;
                break;
            }
            if (found) {
                if (zrx::stream.len == len && !memcmp(zrx::stream.buf, pkt + 6, size_t(len))) match++;
                break;
            }
        }
    }
    printf("SELF step=%d dcrm=%d dc=%d t=%lldms frames=%d len=%d snr=%.1f khz=%.0f amp=%d -> match=%u sfd=%u badcrc=%u cost_max=%lu cost_avg=%lu\n",
           zrx::step, zrx::dcRemove, dc, (esp_timer_get_time() - t0) / 1000, frames, len, double(snr), double(khz), amp, match, zrx::st.headers, zrx::st.badCrc, static_cast<unsigned long>(zrx::st.peak),
           static_cast<unsigned long>(zrx::st.cycles / zrx::st.blocks));
    zrx::zSelf = nullptr;
    if (zrx::coherent) zcost();
    zdem_clear();
    zrx::st = keep;
    continuous = wasContinuous;
}
// Dump one raw burst as hex. With a threshold (dB, single-channel), keep capturing for up to 5 s
// until a 128 us block exceeds it while the first and last 64 us are 10 dB weaker (a whole packet).
static void dump(int count, float threshold) {
    esp_sdr_rx_burst r{};
    uint64_t t0;
    if (count < 2048 || count > 16380) count = 16380;
    int64_t until = esp_timer_get_time() + 5000000;
    for (;;) {
        int err = esp_sdr_rx_capture_at(ESP_SDR_RATE_16MSPS, size_t(count), &r, 0, 0, &t0);
        if (err) { printf("capture err=%d\n", err); return; }
        if (threshold <= 0) break;
        auto power = [&](int from, int n) {
            int64_t e = 0, si = 0, sq = 0;
            for (int k = from; k + 8 <= from + n; k += 8) {
                int i = 0, q = 0;
                for (int j = k; j < k + 8; j++) i += esp_sdr_rx_i(r.words[j]), q += esp_sdr_rx_q(r.words[j]);
                e += i * i + q * q, si += i, sq += q;
            }
            float m = float(n / 8);
            return db((float(e) / m - (float(si) / m) * (float(si) / m) - (float(sq) / m) * (float(sq) / m)) / 64);
        };
        float best = -99;
        for (int k = 0; k + 2048 <= count; k += 1024) best = MAX(best, power(k, 2048));
        if (best > threshold && power(0, 1024) < best - 10 && power(count - 1024, 1024) < best - 10) break;
        if (esp_timer_get_time() > until) { printf("dump: no trigger\n"); return; }
    }
    printf("DUMP ch=%d count=%d gain=%d\n", channel, count, gainIndex);
    for (int k = 0; k < count; k += 16) {
        for (int j = k; j < k + 16 && j < count; j++) printf("%07lx", r.words[j] & 0xfffffff);
        printf("\n");
    }
    printf("DUMP end\n");
}
static void liveDump(float threshold, bool sfd, int seconds) {
    zrx::tapSfd = sfd;
    zrx::tap = static_cast<uint32_t *>(heap_caps_malloc(zrx::tapBlocks * zrx::block * 4, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    if (!zrx::tap) { printf("tap: no memory\n"); return; }
    zrx::tapThreshold = uint32_t(powf(10, threshold / 10));
    bool ok = false;
    for (int n = 0; n < seconds * 10 && !ok; n++) {
        zrx::tapNext = 0, zrx::tapLeft = -1;
        ok = zrx::receive(100000, true);
    }
    int n = zrx::tapBlocks * zrx::block, at = (zrx::tapNext % zrx::tapBlocks) * zrx::block;
    if (ok) {
        printf("DUMP ch=%d count=%d gain=%d live lag=%u seam=%d %u/%u\n", channel, n, gainIndex, zrx::st.lag, zrx::seamFix, zrx::seamWords, zrx::seamBad);
        for (int k = 0; k < n; k++)
            printf(k % 16 == 15 ? "%07lx\n" : "%07lx", zrx::tap[(at + k) % n] & 0xfffffff);
        printf("DUMP end\n");
    } else
        printf("tap: no trigger\n");
    free(zrx::tap);
    zrx::tap = nullptr;
}
// Beacon requests: capped at 20 per channel per boot and at the reference's gain step 7.
static uint8_t sentOn[27];
static void beaconRequest(int gain, int count, int listenMs) {
    static uint8_t seq = uint8_t(esp_random());
    if (gain < 0 || gain > 7) { printf("br: gain step 0..7 only\n"); return; }
    for (int n = 0; n < count; n++) {
        if (sentOn[channel] >= 20) { printf("br: limit of 20 reached on ch %d\n", channel); return; }
        sentOn[channel]++;
        clearStats();
        int64_t t = esp_timer_get_time();
        bool ok = zrx::sendBeaconRequest(++seq, gain);
        t = esp_timer_get_time() - t;
        int64_t end = esp_timer_get_time() + listenMs * 1000LL;
        while (esp_timer_get_time() < end)
            zrx::receive(windowUs, false);
        printf("BR ch=%d seq=%u gain=%d ok=%d total=%lldus to_tx=%luus to_rx=%luus\n", channel, seq, gain, ok, t,
               static_cast<unsigned long>(zrx::txBegin) / 240, static_cast<unsigned long>(zrx::txEnd) / 240);
        report("BRX");
    }
}
static void execute(char *line) {
    char cmd[12] = "";
    float a[6] = {};
    int n = sscanf(line, "%11s %f %f %f %f %f %f", cmd, a, a + 1, a + 2, a + 3, a + 4, a + 5) - 1;
    auto is = [&](const char *s) { return !strcmp(cmd, s); };
    auto arg = [&](int k, float d) { return n > k ? a[k] : d; };
    if (is("info")) info(), mem();
    else if (is("ch")) { if (n > 0 && a[0] >= 11 && a[0] <= 26) tune(int(a[0]), true); clearStats(); }
    else if (is("tunes")) { int b = channel; for (int c = 11; c <= 26; c++) tune(c, true); tune(b, false); }
    else if (is("gain")) {
        int err = esp_sdr_rx_set_gain(int(arg(0, -1)));
        if (!err) gainIndex = int(arg(0, -1));
        zrx::dcReset();
        printf("gain=%d err=%d\n", gainIndex, err);
    }
    else if (is("lpf")) { lpf = int(arg(0, -1)); printf("lpf=%d err=%d\n", lpf, esp_sdr_rx_set_lpf(lpf)); }
    else if (is("win")) { int w = int(arg(0, 11520)); windowUs = w < 640 ? 640 : w > 200000 ? 200000 : w; printf("window=%d us\n", windowUs); }
    else if (is("cont")) { continuous = on(arg(0, 1)); printf("continuous=%d\n", continuous); }
    else if (is("dc")) { zrx::dcRemove = on(arg(0, 1)); zrx::dcReset(); printf("dc removal=%d\n", zrx::dcRemove); }
    else if (is("seam")) { zrx::seamFix = on(arg(0, 1)); printf("seam fix=%d\n", zrx::seamFix); }
    else if (is("improved")) { improved(on(arg(0, 1))); printf("improved=%d\n", int(arg(0, 1))); }
    else if (is("step")) { zrx::step = same(arg(0, 2), 1) ? 1 : 2; printf("step=%d\n", zrx::step); }
    else if (is("bad")) { zrx::keepBad = on(arg(0, 1)); printf("log bad crc=%d\n", zrx::keepBad); }
    else if (is("run")) { running = on(arg(0, 1)); clearStats(); printf("run=%d\n", running); }
    else if (is("stats")) { report("STAT"); hist(); if (zrx::coherent) zcost(); if (n > 0) clearStats(); }
    else if (is("scan")) scan(int(arg(0, 8)));
    else if (is("gains")) gains(int(arg(0, 4)));
    else if (is("rx")) { zrx::coherent = on(arg(0, 1)); clearStats(); printf("receiver=%s\n", zrx::coherent ? "zb_demod" : "bringup"); }
    else if (is("cut")) { zrx::cutAtEnd = int(arg(0, 1)); printf("cut at frame end=%d\n", zrx::cutAtEnd); }
    else if (is("pair")) { zrx::paired = on(arg(0, 1));
        if (zrx::paired && !zrx::copyRing) zrx::copyRing = static_cast<uint32_t *>(heap_caps_malloc(zrx::copySize * 4, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        if (!zrx::copyRing) zrx::paired = false;
        if (zrx::paired) zrx::coherent = true;
        clearStats(); printf("paired=%d\n", zrx::paired); }
    else if (is("ab")) ab(int(arg(0, 2000)), int(arg(1, 8)));
    else if (is("sweep")) sweep(int(arg(0, 3000)), int(arg(1, 1)));
    else if (is("self")) self(int(arg(0, 20)), int(arg(1, 127)), arg(2, 30), arg(3, 0), int(arg(4, 100)), int(arg(5, 0)));
    else if (is("dump")) dump(int(arg(0, 16380)), arg(1, 0));
    else if (is("ldump")) liveDump(arg(0, 25), false, 6);
    else if (is("sdump")) liveDump(0, true, int(arg(0, 60)));
    else if (is("br")) beaconRequest(int(arg(0, 7)), int(arg(1, 1)), int(arg(2, 200)));
    else if (is("reboot")) esp_restart();
    else printf("? info ch tunes gain lpf improved win cont dc seam step bad run stats scan gains rx pair cut ab sweep self dump ldump sdump br reboot\n");
    printf("ok %s\n", cmd);
}
static void radioTask(void *) {
    int64_t t = esp_timer_get_time();
    int err = esp_sdr_init();
    t = esp_timer_get_time() - t;
    printf("esp_sdr_init err=%d time=%lld us\n", err, t);
    if (err) vTaskDelete(nullptr);
    zrx::init();
    zdem_init();
    improved(true);
    tune(channel, true);
    mem();
    printf("ready\n");
    char line[80];
    for (;;) {
        if (xQueueReceive(commands, line, running ? 0 : portMAX_DELAY))
            execute(line);
        if (running)
            zrx::receive(windowUs, !continuous);
    }
}
static void printRing(zrx::Rx *ring, std::atomic<unsigned> &head, std::atomic<unsigned> &tail) {
    unsigned t = tail.load(std::memory_order_relaxed);
    while (t != head.load(std::memory_order_acquire)) {
        zrx::Rx &r = ring[t % zrx::ringSize];
        char hex[255];
        for (int k = 0; k < r.len; k++) sprintf(hex + 2 * k, "%02x", r.data[k]);
        hex[2 * r.len] = 0;
        printf("F t=%lld ch=%u len=%u rx=%c q=%d pol=%u pwr=%.1fdB gain=%u crc=%s %s\n", r.us, r.channel, r.len, r.coherent ? 'Z' : 'B', r.quality,
               r.polarity, double(db(float(r.power))), r.gain, r.crcOk ? "ok" : "BAD", hex);
        tail.store(++t, std::memory_order_release);
    }
}
static void printFrames() {
    printRing(zrx::ring, zrx::ringHead, zrx::ringTail);
    printRing(zrx::zRing, zrx::zHead, zrx::zTail);
}
// "rxtest BYTES BAUD": host-to-device link test (see scripts/uart_rxtest.py). Runs on core 0.
static uint8_t pattern(int k) { return uint8_t(k * 7 + (k >> 8) * 13 + 5); }
static void rxTest(int bytes, int baud) {
    static uint8_t buf[256];
    printf("rxtest go %d %d\n", bytes, baud);
    fflush(stdout);
    uart_wait_tx_done(UART_NUM_0, portMAX_DELAY);
    uart_set_baudrate(UART_NUM_0, uint32_t(baud));
    vTaskDelay(pdMS_TO_TICKS(20));
    uart_flush_input(UART_NUM_0);
    int got = 0, bad = 0, first = -1;
    for (int n; (n = uart_read_bytes(UART_NUM_0, buf, sizeof buf, pdMS_TO_TICKS(got ? 200 : 2000))) > 0;)
        for (int k = 0; k < n; k++, got++)
            if (buf[k] != pattern(got) && bad++ == 0) first = got;
    uart_set_baudrate(UART_NUM_0, 115200);
    vTaskDelay(pdMS_TO_TICKS(200));
    printf("rxtest baud=%d sent=%d got=%d bad=%d first_bad=%d\n", baud, bytes, got, bad, first);
}
extern "C" void app_main(); // called by ESP-IDF; no header declares it for C++
extern "C" void app_main() {
    // Installed from core 0, so the UART interrupt stays off the radio core.
    ESP_ERROR_CHECK(uart_driver_install(UART_NUM_0, 4096, 8192, 0, nullptr, 0));
    uart_vfs_dev_use_driver(UART_NUM_0);
    printf("\n");
    info();
    sdr_os_init();
    commands = xQueueCreate(16, 80);
    xTaskCreatePinnedToCore(zrx::pairTask, "pair", 4096, nullptr, 19, &zrx::pairHandle, 0);
    xTaskCreatePinnedToCore(radioTask, "radio", 8192, nullptr, 20, nullptr, 1);
    char line[80];
    int n = 0;
    for (;;) {
        uint8_t c;
        while (uart_read_bytes(UART_NUM_0, &c, 1, pdMS_TO_TICKS(5)) == 1) {
            if (c == '\n' || c == '\r') {
                line[n] = 0;
                int bytes, baud;
                if (sscanf(line, "rxtest %d %d", &bytes, &baud) == 2) rxTest(bytes, baud);
                else if (n) xQueueSend(commands, line, portMAX_DELAY);
                n = 0;
            } else if (n < 79)
                line[n++] = c;
        }
        printFrames();
    }
}
