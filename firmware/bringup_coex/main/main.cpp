// M2: does the Wi-Fi driver coexist with the SDR receive path? Line commands on UART0, 115200 8N1.
// Transmits only what the Wi-Fi driver itself sends (probe requests in active scans, SoftAP beacons).
// No 802.15.4 transmission: the TX path of zrx.h is not linked. No network is ever joined.
// SPDX-License-Identifier: AGPL-3.0-or-later
// Links esp_sdr GPL-3.0-or-later and sdr_os AGPL-3.0-or-later.
#include <stdio.h>
#include <stdlib.h>
#include <functional>
#include "driver/uart.h"
#include "driver/uart_vfs.h"
#include "esp_app_desc.h"
#include "esp_debug_helpers.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_idf_version.h"
#include "esp_mac.h"
#include "esp_phy_init.h"
#include "esp_private/wifi.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdr_os.h"
#include "coex.h"

static int64_t now() { return esp_timer_get_time(); }
static QueueHandle_t commands;

// ---- Wi-Fi side. init/start/stop run on core 0 so that its interrupt never lands on the radio core.
static std::function<void()> job;
static SemaphoreHandle_t jobGo, jobDone, scanSem;
static void worker(void *) {
    for (;;) { xSemaphoreTake(jobGo, portMAX_DELAY); job(); xSemaphoreGive(jobDone); }
}
static void onCore0(std::function<void()> f) { job = f; xSemaphoreGive(jobGo); xSemaphoreTake(jobDone, portMAX_DELAY); }
static bool wifiUp = false;
static uint8_t myMac[6];
static unsigned heapFree() { return heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT); }
static void mem(const char *tag) {
    printf("heap[%s] free=%u min=%u largest=%u integrity=%d\n", tag, heapFree(),
           heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
           heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT), heap_caps_check_integrity_all(true));
}

struct Air { // everything the Wi-Fi receiver delivers, counted in promiscuous mode
    volatile unsigned beacons, probeToUs, mgmt, other, bad;
    volatile int64_t rssi;
};
static Air air;
static uint8_t target[6];
static volatile int64_t targetAt;
static volatile unsigned targetHits;
static void sniff(void *p, wifi_promiscuous_pkt_type_t type) {
    auto k = static_cast<wifi_promiscuous_pkt_t *>(p);
    if (k->rx_ctrl.rx_state) { air.bad = air.bad + 1; return; }
    if (type != WIFI_PKT_MGMT) { air.other = air.other + 1; return; }
    air.mgmt = air.mgmt + 1;
    if (k->payload[0] == 0x80) {
        air.beacons = air.beacons + 1;
        air.rssi = air.rssi + k->rx_ctrl.rssi;
        if (!memcmp(k->payload + 16, target, 6)) { targetAt = now(); targetHits = targetHits + 1; }
    } else if (k->payload[0] == 0x50 && !memcmp(k->payload + 4, myMac, 6))
        air.probeToUs = air.probeToUs + 1; // proves that our probe request was transmitted and heard
}
static Air airTake() { Air a = air; memset(static_cast<void *>(&air), 0, sizeof air); return a; }

static constexpr int maxAp = 64, conds = 5;
struct Ap { uint16_t id; uint8_t ch; uint16_t n[conds]; int32_t rssi[conds]; };
static Ap aps[maxAp];
static int apCount, cond = 0;
static wifi_ap_record_t *records;
static volatile bool scanLoop = false;
static bool scanPassive = false;
static volatile unsigned scansDone, apsSeen;
static int scanChannel = 0, scanMs = 0, lastFound;
static uint8_t bestMac[6]; static int bestRssi, bestCh, wantCh;
static esp_err_t scanStart() {
    wifi_scan_config_t c = {};
    c.channel = uint8_t(scanChannel);
    c.show_hidden = true;
    c.scan_type = scanPassive ? WIFI_SCAN_TYPE_PASSIVE : WIFI_SCAN_TYPE_ACTIVE;
    if (scanMs) c.scan_time.passive = uint32_t(scanMs), c.scan_time.active.min = uint32_t(scanMs), c.scan_time.active.max = uint32_t(scanMs);
    return esp_wifi_scan_start(&c, false);
}
static void onScanDone(void *, esp_event_base_t, int32_t, void *) {
    uint16_t n = 32;
    if (esp_wifi_scan_get_ap_records(&n, records)) n = 0;
    lastFound = n;
    apsSeen = apsSeen + n;
    for (int k = 0; k < n; k++) {
        auto &r = records[k];
        uint16_t id = uint16_t(r.bssid[5] * 251 + r.bssid[4] * 241 + r.bssid[3] * 239 + r.bssid[0] * 7); // not reversible
        int j = 0;
        while (j < apCount && aps[j].id != id) j++;
        if (j == maxAp) continue;
        if (j == apCount) aps[apCount++] = Ap{id, r.primary, {}, {}};
        aps[j].n[cond]++, aps[j].rssi[cond] += r.rssi;
        if (r.rssi > bestRssi && (!wantCh || r.primary == wantCh)) bestRssi = r.rssi, bestCh = r.primary, memcpy(bestMac, r.bssid, 6);
    }
    scansDone = scansDone + 1;
    if (scanLoop) scanStart();
    else xSemaphoreGive(scanSem);
}
// One complete scan with the SDR idle. Returns the time in us, or -1.
static int64_t scanOnce(int channel, bool passive, int ms) {
    scanChannel = channel, scanPassive = passive, scanMs = ms, lastFound = 0;
    xSemaphoreTake(scanSem, 0);
    int64_t t = now();
    esp_err_t e = scanStart();
    if (e) { printf("scan_start: %s\n", esp_err_to_name(e)); return -1; }
    if (!xSemaphoreTake(scanSem, pdMS_TO_TICKS(20000))) { printf("scan: no SCAN_DONE in 20 s\n"); esp_wifi_scan_stop(); return -1; }
    return now() - t;
}
static void sniffOn(bool on, bool badToo = false) {
    wifi_promiscuous_filter_t f = {uint32_t(WIFI_PROMIS_FILTER_MASK_MGMT | WIFI_PROMIS_FILTER_MASK_DATA | (badToo ? WIFI_PROMIS_FILTER_MASK_FCSFAIL : 0))};
    esp_wifi_set_promiscuous_filter(&f);
    esp_wifi_set_promiscuous_rx_cb(sniff);
    printf("promiscuous=%d err=%s\n", on, esp_err_to_name(esp_wifi_set_promiscuous(on)));
}
static void wifi(bool on) {
    esp_err_t e = 0;
    int64_t t = now(), ti = 0;
    unsigned before = heapFree();
    onCore0([&] {
        if (on) {
            wifi_init_config_t c = WIFI_INIT_CONFIG_DEFAULT();
            c.nvs_enable = 0;
            if ((e = esp_wifi_init(&c))) return;
            ti = now() - t;
            esp_wifi_set_storage(WIFI_STORAGE_RAM);
            if ((e = esp_wifi_set_mode(WIFI_MODE_STA))) return;
            if ((e = esp_wifi_start())) return;
            esp_wifi_set_ps(WIFI_PS_NONE);
            esp_wifi_get_mac(WIFI_IF_STA, myMac);
        } else {
            e = esp_wifi_stop();
            esp_err_t d = esp_wifi_deinit();
            if (!e) e = d;
        }
    });
    if (!e) wifiUp = on;
    printf("wifi %s: %s init=%lldus total=%lldus heap %u -> %u\n", on ? "up" : "down", esp_err_to_name(e), ti, now() - t, before, heapFree());
}
static void softAp(int ch) { // beacons only; random passphrase, never printed
    esp_err_t e = 0;
    onCore0([&] {
        if (!ch) { e = esp_wifi_set_mode(WIFI_MODE_STA); return; }
        wifi_config_t c = {};
        strcpy(reinterpret_cast<char *>(c.ap.ssid), "zbcoex-test");
        c.ap.ssid_len = 11;
        for (int k = 0; k < 32; k++) c.ap.password[k] = uint8_t('a' + esp_random() % 26);
        c.ap.channel = uint8_t(ch), c.ap.authmode = WIFI_AUTH_WPA2_PSK, c.ap.max_connection = 1, c.ap.beacon_interval = 100;
        if ((e = esp_wifi_set_mode(WIFI_MODE_APSTA))) return;
        e = esp_wifi_set_config(WIFI_IF_AP, &c);
        if (!e) e = esp_wifi_set_bandwidth(WIFI_IF_AP, WIFI_BW20);
    });
    printf("softap ch=%d: %s\n", ch, esp_err_to_name(e));
}

// Exact comparison, for values that are set and not computed: a scale not measured yet, a typed number.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wfloat-equal"
static inline bool same(float a, float b) { return a == b; }
#pragma GCC diagnostic pop
static inline bool on(float v) { return !same(v, 0); } // a typed switch: anything but 0
// ---- SDR side
static bool sdrUp = false;
static float pllA = 0, pllB = 0;
static float loMhz() { return !same(pllB, 0) ? pllA + pllB * float(cx::pllWord()) : 0; }
static bool onLo(float mhz) { return fabsf(loMhz() - mhz) < 0.6f; }
static int toSdr(int mhz) { return esp_sdr_set_freq(uint32_t(mhz)); } // full RX set-up, forced gain included
static void toWifi() { force_rx_gain(0, 40, 0); }           // give the gain back to the AGC; LO is Wi-Fi's job
static void sdr() {
    int64_t t = now();
    int e = esp_sdr_init();
    printf("esp_sdr_init err=%d %lldus\n", e, now() - t);
    if (e) return;
    if (!sdrUp) cx::init();
    sdrUp = true;
    e = esp_sdr_rx_set_gain(64);
    uint32_t w1, w2;
    esp_sdr_set_freq(2405), w1 = cx::pllWord();
    esp_sdr_set_freq(2480), w2 = cx::pllWord();
    pllB = 75.0f / float(int32_t(w2 - w1)), pllA = 2405 - pllB * float(w1);
    printf("gain err=%d; PLL word 2405=%06lx 2480=%06lx; LO readback check:", e, static_cast<unsigned long>(w1), static_cast<unsigned long>(w2));
    for (int f = 2410; f <= 2475; f += 13) { esp_sdr_set_freq(uint32_t(f)); printf(" %d=%.2f", f, double(loMhz())); }
    printf("\n");
    esp_sdr_set_freq(2480);
}
static float db(float p) { return 10 * log10f(p > 1e-3f ? p : 1e-3f); }
static void out(const char *tag, double secs) {
    auto &s = cx::s;
    auto &z = zrx::st;
    unsigned b = s.blocks ? s.blocks : 1;
    printf("%s t=%.2f air=%.2f win=%u blk=%u miss=%u stall=%u cost=%lu/%lu lag=%lu aa=%u ok=%u inv=%u badcrc=%u badlen=%u "
           "pwr=%.1f gain=%.1f[%u..%u] loud=%u zb_sfd=%u zb_ok=%u zb_bad=%u lo=%.2f\n",
           tag, secs, s.blocks * 64e-6, s.windows, s.blocks, s.misses, s.stalls, static_cast<unsigned long>(s.cost / b), static_cast<unsigned long>(s.costMax),
           static_cast<unsigned long>(s.lag), s.aa, s.ok, s.okInv, s.badCrc, s.badLen, double(db(float(s.power) / float(b))), double(float(s.gsum) / float(b)), s.gmin, s.gmax,
           s.loud, z.headers, z.valid, z.badCrc, double(loMhz()));
}
static void outAir(const char *tag, double secs) {
    Air a = airTake();
    printf("%s wifi t=%.2f beacons=%u (%.1f/s) mgmt=%u data=%u fcsbad=%u probe_resp_to_us=%u rssi=%.1f\n", tag, secs, a.beacons,
           a.beacons / secs, a.mgmt, a.other, a.bad, a.probeToUs, a.beacons ? double(a.rssi) / a.beacons : 0);
}
static void clr() { cx::clear(); memset(&zrx::st, 0, sizeof zrx::st); airTake(); }
static void listen(cx::Mode m, double secs, int windowUs = 50000) {
    int64_t end = int64_t(double(now()) + secs * 1e6);
    while (now() < end) cx::window(m, windowUs);
}
static void printAps() {
    printf("AP table: id ch then n/mean RSSI per condition\n");
    for (int k = 0; k < apCount; k++) {
        printf("AP %04x ch=%d", aps[k].id, aps[k].ch);
        for (int c = 0; c < conds; c++) printf(" %u/%.0f", aps[k].n[c], aps[k].n[c] ? double(float(aps[k].rssi[c]) / aps[k].n[c]) : 0);
        printf("\n");
    }
}

// (a) Wi-Fi scanning and the SDR on Zigbee channel 26 (2480 MHz), interleaved conditions:
// A SDR alone, B Wi-Fi scan alone, C both, SDR tuned once, D both, SDR retunes before every 50 ms window.
static void sim(int rounds, int secs, bool passive) {
    cx::whitening(39);
    zrx::dcReset();
    for (int r = 0; r < rounds; r++)
        for (int c = 0; c < 4; c++) {
            char tag[8] = {'S', 'I', 'M', char('A' + c), 0};
            cond = c;
            bool useScan = c > 0, useSdr = c != 1;
            if (useSdr) toSdr(2480); else toWifi();
            clr();
            unsigned lost = 0, windows = 0;
            unsigned d0 = scansDone, a0 = apsSeen;
            int64_t t = now();
            if (useScan) { scanChannel = 0, scanMs = 0, scanPassive = passive; scanLoop = true; esp_err_t e = scanStart(); if (e) printf("scan_start: %s\n", esp_err_to_name(e)); }
            while (now() - t < secs * 1000000LL) {
                if (!useSdr) { vTaskDelay(20); continue; }
                if (c == 3) toSdr(2480);
                bool a = onLo(2480);
                cx::window(cx::BLE, 50000);
                bool b = onLo(2480);
                ++windows, lost += !(a && b);
            }
            if (useScan) { // let the running scan finish; the SDR stays idle
                xSemaphoreTake(scanSem, 0);
                scanLoop = false;
                if (!xSemaphoreTake(scanSem, pdMS_TO_TICKS(15000))) printf("scan did not finish\n");
            }
            double el = double(now() - t) / 1e6;
            out(tag, el);
            outAir(tag, el);
            unsigned n = scansDone - d0;
            printf("%s round=%d scans=%u aps=%u per_scan=%.1f windows=%u lo_not_2480=%u\n", tag, r, n, apsSeen - a0, n ? double(float(apsSeen - a0) / float(n)) : 0, windows, lost);
        }
    cond = 0;
    printAps();
}
// Where is the LO during one scan? Samples the PLL word every 250 us.
static void loTrace(bool passive) {
    toSdr(2480);
    xSemaphoreTake(scanSem, 0);
    scanChannel = 0, scanMs = 0, scanPassive = passive;
    struct E { int32_t us; int16_t mhz; };
    static E e[128];
    int n = 0;
    unsigned samples = 0, on = 0;
    int64_t t = now();
    printf("before scan lo=%.2f scan_start=%s\n", double(loMhz()), esp_err_to_name(scanStart()));
    int last = 0;
    while (!uxSemaphoreGetCount(scanSem) && now() - t < 20000000) {
        int f = lroundf(loMhz());
        ++samples, on += f == 2480;
        if (f != last && n < 128) e[n++] = {int32_t(now() - t), int16_t(f)}, last = f;
        esp_rom_delay_us(250);
    }
    printf("LOTRACE total=%lldus samples=%u on_2480=%u aps=%d\nLOTRACE", now() - t, samples, on, lastFound);
    for (int k = 0; k < n; k++) printf(" %d@%ld", e[k].mhz, static_cast<long>(e[k].us));
    printf("\nafter scan lo=%.2f\n", double(loMhz()));
}
// (a') Shared LO: Wi-Fi parked in promiscuous mode on channel 3 (2422 MHz), BLE on 2426 MHz seen at +4 MHz.
// W Wi-Fi alone; S both, Wi-Fi AGC; F both, gain forced to 64; N SDR alone tuned to 2426, gain 64;
// O SDR alone, LO on 2422, gain 64, digital shift (cost of the shift itself); P as S with the opposite shift (control).
// With another park channel the BLE count is meaningless and only the Wi-Fi side counts.
static void park(int ch) { // make sure the driver really retunes: go through another channel
    esp_wifi_set_channel(ch == 1 ? 6 : 1, WIFI_SECOND_CHAN_NONE);
    esp_err_t e = esp_wifi_set_channel(uint8_t(ch), WIFI_SECOND_CHAN_NONE);
    if (e) printf("set_channel: %s\n", esp_err_to_name(e));
}
static void share(int rounds, int secs, int ch, const char *which) {
    cx::whitening(38);
    for (int r = 0; r < rounds; r++)
        for (const char *c = which; *c; c++) {
            char tag[8] = {'S', 'H', 'R', *c, 0};
            zrx::dcReset();
            if (*c == 'N') toSdr(2426);
            else if (*c == 'O') toSdr(2422);
            else { toWifi(); park(ch); if (*c == 'F') force_rx_gain(1, 64, 0); }
            vTaskDelay(20);
            clr();
            int64_t t = now();
            if (*c == 'W') vTaskDelay(pdMS_TO_TICKS(secs * 1000));
            else listen(*c == 'N' ? cx::BLE : *c == 'P' ? cx::BLE_P4 : cx::BLE_M4, secs);
            double el = double(now() - t) / 1e6;
            out(tag, el);
            outAir(tag, el);
        }
    toWifi();
}
// Zigbee channel 13 (2415 MHz): N SDR alone on 2415; P / M shared LO, Wi-Fi parked on channel 2 (2417 MHz),
// digital shift +-2 MHz, Wi-Fi AGC; Q as P with gain 64; O SDR alone with LO on 2417, gain 64.
static void zigbee(int rounds, int secs, const char *which) {
    for (int r = 0; r < rounds; r++)
        for (const char *c = which; *c; c++) {
            char tag[8] = {'Z', 'G', 'B', *c, 0};
            zrx::dcReset();
            zrx::channel = 13;
            if (*c == 'N') toSdr(2415);
            else if (*c == 'O' || *c == 'o') toSdr(2417);
            else { toWifi(); park(2); if (*c == 'Q') force_rx_gain(1, 64, 0); }
            clr();
            int64_t t = now();
            listen(*c == 'N' ? cx::ZB : (*c == 'M' || *c == 'o') ? cx::ZB_M2 : cx::ZB_P2, secs, 100000);
            double el = double(now() - t) / 1e6;
            printf("(mode %c)\n", *c);
            out(tag, el);
            outAir(tag, el);
        }
    toWifi();
}
#pragma GCC diagnostic push
// %.1f could print a double of 300 digits; this one is db() of a float, at most 5 characters, and the rest fits.
#pragma GCC diagnostic ignored "-Wformat-truncation"
static void bleRow(char *o, int size) {
    snprintf(o, size_t(size), "ok=%u aa=%u blk=%u miss=%u pwr=%.1f g=%u..%u", cx::s.ok, cx::s.aa, cx::s.blocks, cx::s.misses,
             double(db(float(cx::s.power) / float(cx::s.blocks ? cx::s.blocks : 1))), cx::s.gmin, cx::s.gmax);
}
#pragma GCC diagnostic pop
// (b) time slices. Odd cycles are controls: same listening time, no Wi-Fi.
// kind 0: driver stays started, one channel is scanned per slice. kind 1: esp_wifi_start/scan/stop per slice.
// kind 2: as 0, but Wi-Fi is first told its own channel again. Without that it does not notice that the LO was moved.
static void slice(int cycles, int kind, int listenMs, int ms, bool passive) {
    static const int chs[3] = {1, 6, 11};
    cx::whitening(39);
    zrx::dcReset();
    if (kind == 1) onCore0([] { esp_wifi_stop(); esp_phy_enable(PHY_MODEM_WIFI); phy_wifi_enable_set(1); });
    toSdr(2480);
    for (int n = 0; n < cycles * 2; n++) {
        bool control = n & 1;
        int64_t start = 0, scan = 0, stop = 0, back = 0, total = now();
        int found = -1, err = 0;
        esp_err_t e1 = 0, e2 = 0;
        airTake();
        if (!control) {
            int64_t t = now();
            toWifi();
            if (kind == 2) { uint8_t ch; wifi_second_chan_t sc; esp_wifi_get_channel(&ch, &sc); e1 = esp_wifi_set_channel(ch, sc); }
            if (kind == 1) onCore0([&] { e1 = esp_wifi_start(); });
            start = now() - t;
            scan = scanOnce(chs[(n / 2) % 3], passive, ms);
            found = lastFound;
            t = now();
            if (kind == 1) onCore0([&] { e2 = esp_wifi_stop(); });
            stop = now() - t;
            t = now();
            if (kind == 1) onCore0([] { esp_phy_enable(PHY_MODEM_WIFI); phy_wifi_enable_set(1); });
            err = toSdr(2480);
            back = now() - t;
        }
        total = now() - total;
        unsigned probes = air.probeToUs;
        clr();
        float lo = loMhz();
        listen(cx::BLE, listenMs / 1000.0, 50000);
        char row[128];
        bleRow(row, sizeof row);
        printf("CYC n=%d kind=%d ctl=%d ch=%d aps=%d probe=%u give=%lld scan=%lld stop=%lld take=%lld deaf=%lld err=%d/%d/%d lo=%.2f %s heap=%u ok_heap=%d\n",
               n / 2, kind, control, control ? 0 : chs[(n / 2) % 3], found, probes, start, scan, stop, back, control ? 0 : total, err, e1, e2, double(lo),
               row, heapFree(), heap_caps_check_integrity_all(true));
    }
    if (kind == 1) onCore0([] { esp_wifi_start(); });
}
// Wi-Fi side reference for slice(): the same single-channel scans with the SDR never touching the radio.
static void scanOnly(int cycles, int ms, bool passive) {
    static const int chs[3] = {1, 6, 11};
    toWifi(), park(6);
    for (int n = 0; n < cycles; n++) {
        airTake();
        int64_t t = scanOnce(chs[n % 3], passive, ms);
        printf("REF n=%d ch=%d aps=%d probe=%u scan=%lld beacons=%u\n", n, chs[n % 3], lastFound, air.probeToUs, t, air.beacons);
    }
}
// How is the radio handed back to a parked Wi-Fi receiver? 1 nothing, 2 set_channel(same), 3 via another channel.
static void handback(int ch) {
    for (int m = 0; m < 4; m++) {
        toWifi(); park(ch); vTaskDelay(50);
        if (m) { toSdr(2480); toWifi(); }
        int64_t t = now();
        if (m == 2) esp_wifi_set_channel(uint8_t(ch), WIFI_SECOND_CHAN_NONE);
        if (m == 3) park(ch);
        t = now() - t;
        airTake();
        float lo = loMhz();
        vTaskDelay(pdMS_TO_TICKS(5000));
        printf("HANDBACK m=%d cost=%lldus lo=%.2f\n", m, t, double(lo));
        outAir("HANDBACK", 5);
    }
}
// Emulates the power-save rhythm of a connected station without joining anything: give the LO to Wi-Fi just before
// each beacon of the strongest AP, take it back once the beacon arrived (or after `late` us).
static void beaconWake(int wakes, int lead, int late, int ch, bool useFast) {
    wantCh = ch, bestRssi = -127;
    for (int k = 0; k < 3; k++) scanOnce(ch, true, 300);
    if (bestRssi == -127) { printf("no AP\n"); return; }
    int wch = bestCh;
    memcpy(target, bestMac, 6);
    toWifi(); park(wch);
    int64_t first = 0, last = 0;
    targetHits = 0; targetAt = 0;
    for (int64_t t = now(); now() - t < 5000000;) { if (targetAt && !first) first = targetAt; vTaskDelay(1); }
    last = targetAt;
    printf("WAKE ap ch=%d rssi=%d beacons in 5 s=%u span=%.2f intervals of 102.4 ms\n", wch, bestRssi, targetHits, double(last - first) / 102400.0);
    if (targetHits < 20) return;
    cx::whitening(39);
    esp_sdr_fastlock_reset();
    esp_sdr_fastlock_enable(useFast);
    zrx::dcReset();
    toSdr(2480);
    clr();
    int64_t ref = last, deaf = 0, giveSum = 0, takeSum = 0, takeMax = 0, giveMax = 0, deafMax = 0, begin = now(), listenUs = 0;
    int hits = 0, done = 0, badLo = 0, skipped = 0;
    for (; done < wakes; done++) {
        int64_t next = ref + ((now() - ref + lead + 3000) / 102400 + 1) * 102400;
        int us = int(next - lead - now());
        if (us > 640) { cx::window(cx::BLE, us); listenUs += us; } else ++skipped;
        int64_t t0 = now();
        toWifi();
        targetAt = 0;
        esp_wifi_set_channel(wch == 1 ? 2 : 1, WIFI_SECOND_CHAN_NONE);
        esp_wifi_set_channel(uint8_t(wch), WIFI_SECOND_CHAN_NONE);
        int64_t t1 = now();
        badLo += !onLo(float(2407 + 5 * wch));
        while (!targetAt && now() < next + late) esp_rom_delay_us(20);
        if (targetAt) ++hits, ref = targetAt;
        int64_t t2 = now();
        toSdr(2480);
        int64_t t3 = now();
        badLo += !onLo(2480);
        deaf += t3 - t0, giveSum += t1 - t0, takeSum += t3 - t2;
        if (t3 - t2 > takeMax) takeMax = t3 - t2;
        if (t1 - t0 > giveMax) giveMax = t1 - t0;
        if (t3 - t0 > deafMax) deafMax = t3 - t0;
    }
    double el = double(now() - begin) / 1e6;
    printf("WAKE fast=%d lead=%d late=%d wakes=%d beacons=%d skipped=%d bad_lo=%d give=%lld(max %lld) take=%lld(max %lld) deaf=%lld(max %lld)us per wake, listening %.2f of %.2f s\n",
           useFast, lead, late, done, hits, skipped, badLo, giveSum / done, giveMax, takeSum / done, takeMax, deaf / done, deafMax, double(listenUs) / 1e6, el);
    out("WAKE", el);
    clr();
    listen(cx::BLE, el);
    out("WAKEREF", el);
    esp_sdr_fastlock_enable(false);
}
// Does the Wi-Fi driver ever write into the radio's 192 KiB?
static void canary(int scans) {
    auto p = reinterpret_cast<volatile uint32_t *>(0x3fcb0000);
    for (int k = 0; k < 49152; k++) p[k] = uint32_t(0x5A000000 + k);
    toWifi();
    for (int k = 0; k < scans; k++) scanOnce(0, false, 0);
    int bad = 0;
    for (int k = 0; k < 49152; k++) bad += p[k] != 0x5A000000u + uint32_t(k);
    printf("CANARY scans=%d last_found=%d changed_words=%d of 49152\n", scans, lastFound, bad);
}
static void execute(char *line) {
    char cmd[12] = "", w[12] = "";
    float a[6] = {};
    int n = sscanf(line, "%11s %f %f %f %f %f %f", cmd, a, a + 1, a + 2, a + 3, a + 4, a + 5) - 1;
    auto is = [&](const char *s) { return !strcmp(cmd, s); };
    auto arg = [&](int k, float d) { return n > k ? a[k] : d; };
    char *sp = strrchr(line, ' ');
    if (sp) strncpy(w, sp + 1, 11);
    if (is("mem")) mem("now");
    else if (is("wifi")) wifi(on(arg(0, 1)));
    else if (is("sdr")) sdr();
    else if (is("scan")) { // scan N passive
        cond = int(arg(2, 0));
        for (int k = 0; float(k) < arg(0, 1); k++) {
            airTake();
            int64_t t = scanOnce(0, on(arg(1, 0)), 0);
            printf("SCAN k=%d t=%lldus aps=%d probe_resp_to_us=%u lo=%.2f\n", k, t, lastFound, air.probeToUs, double(loMhz()));
        }
    }
    else if (is("aps")) printAps();
    else if (is("clraps")) { apCount = 0; memset(aps, 0, sizeof aps); }
    else if (is("sniff")) sniffOn(on(arg(0, 1)), on(arg(1, 0)));
    else if (is("softap")) softAp(int(arg(0, 3)));
    else if (is("sim")) sim(int(arg(0, 3)), int(arg(1, 10)), on(arg(2, 0)));
    else if (is("lotrace")) loTrace(on(arg(0, 0)));
    else if (is("share")) share(int(arg(0, 3)), int(arg(1, 10)), int(arg(2, 3)), w);
    else if (is("zb")) zigbee(int(arg(0, 1)), int(arg(1, 60)), w);
    else if (is("slice")) slice(int(arg(0, 10)), int(arg(1, 0)), int(arg(2, 300)), int(arg(3, 30)), on(arg(4, 0)));
    else if (is("scanonly")) scanOnly(int(arg(0, 100)), int(arg(1, 110)), on(arg(2, 1)));
    else if (is("handback")) handback(int(arg(0, 1)));
    else if (is("wake")) beaconWake(int(arg(0, 100)), int(arg(1, 3000)), int(arg(2, 8000)), int(arg(3, 0)), on(arg(4, 0)));
    else if (is("canary")) canary(int(arg(0, 3)));
    else if (is("tune")) { int64_t t = now(); int e = toSdr(int(arg(0, 2480))); t = now() - t; printf("tune err=%d %lldus lo=%.2f\n", e, t, double(loMhz())); }
    else if (is("ble")) { // ble SECONDS CHANNEL: SDR as it stands
        cx::whitening(int(arg(1, 39))); zrx::dcReset(); clr(); listen(cx::BLE, arg(0, 5)); out("BLE", arg(0, 5));
    }
    else if (is("stop")) { onCore0([] { printf("wifi stop %s\n", esp_err_to_name(esp_wifi_stop())); }); printf("lo=%.2f\n", double(loMhz())); }
    else if (is("start")) onCore0([] { printf("wifi start %s\n", esp_err_to_name(esp_wifi_start())); });
    else if (is("phy")) onCore0([] { esp_phy_enable(PHY_MODEM_WIFI); phy_wifi_enable_set(1); });
    else if (is("loud")) cx::loudAt = uint32_t(arg(0, 20000));
    else if (is("reboot")) esp_restart();
    else printf("? see main.cpp\n");
    printf("ok %s\n", cmd);
}
static void radioTask(void *) {
    char line[80];
    printf("ready\n");
    for (;;) if (xQueueReceive(commands, line, portMAX_DELAY)) execute(line);
}
static void printFrames() {
    unsigned t = zrx::ringTail.load(std::memory_order_relaxed);
    while (t != zrx::ringHead.load(std::memory_order_acquire)) {
        zrx::Rx &r = zrx::ring[t % zrx::ringSize]; // header only: type, sequence number
        printf("F t=%lld len=%u q=%d gain=%u crc=%s fc=%02x%02x seq=%u\n", r.us, r.len, r.quality, r.gain, r.crcOk ? "ok" : "BAD", r.data[1], r.data[0], r.data[2]);
        zrx::ringTail.store(++t, std::memory_order_release);
    }
}
extern "C" void app_main(); // called by ESP-IDF; no header declares it for C++
extern "C" void app_main() {
    ESP_ERROR_CHECK(uart_driver_install(UART_NUM_0, 1024, 4096, 0, nullptr, 0));
    uart_vfs_dev_use_driver(UART_NUM_0);
    printf("\nM2 coexistence, idf %s, app elf %s, reset reason %d\n", esp_get_idf_version(), esp_app_get_elf_sha256_str(), esp_reset_reason());
    mem("boot");
    sdr_os_init();
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_SCAN_DONE, onScanDone, nullptr));
    records = (wifi_ap_record_t *)malloc(32 * sizeof(wifi_ap_record_t));
    jobGo = xSemaphoreCreateBinary(); jobDone = xSemaphoreCreateBinary(), scanSem = xSemaphoreCreateBinary();
    xTaskCreatePinnedToCore(worker, "worker", 4096, nullptr, 5, nullptr, 0);
    commands = xQueueCreate(24, 80);
    zrx::keepBad = true;
    xTaskCreatePinnedToCore(radioTask, "radio", 6144, nullptr, 20, nullptr, 1);
    char line[80];
    int n = 0;
    for (;;) {
        uint8_t c;
        while (uart_read_bytes(UART_NUM_0, &c, 1, pdMS_TO_TICKS(5)) == 1) {
            if (c == '\n' || c == '\r') {
                line[n] = 0;
                if (n && line[0] == '!') esp_backtrace_print_all_tasks(12); // where is everybody? answered by core 0
                else if (n) xQueueSend(commands, line, portMAX_DELAY);
                n = 0;
            } else if (n < 79)
                line[n++] = c;
        }
        printFrames();
    }
}
