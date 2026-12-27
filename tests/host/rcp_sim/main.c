// SPDX-License-Identifier: AGPL-3.0-or-later
/* rcp_sim: the RCP with a simulated air. Options, main loop, host side. See README.md. */
#include <getopt.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "sim.h"
#include "spinel_hdlc.h"
#include "spinel_rcp.h"

#define IDLE_POLL_US 50000
#define LAG_WARN_US 20000u

static spinel_rcp_t rcp;
static bool announce;

/* ---- host bytes: queued by events and sockets, fed to spinel by the main loop only ----------- */

static uint8_t in_buf[65536];
static size_t in_len;

static void host_bytes(const uint8_t *d, size_t n)
{
    if (n > sizeof in_buf - in_len) {
        sim_log("host  input overflow, %zu octets lost", n);
        return;
    }
    /* cppcheck-suppress uninitvar ; host_inject(): hdlc_encode() fills the n octets first */
    memcpy(in_buf + in_len, d, n);
    in_len += n;
}

void host_inject(const uint8_t *payload, size_t len)
{
    uint8_t wire[HDLC_ENCODED_MAX(200)];
    host_bytes(wire, hdlc_encode(wire, sizeof wire, payload, len));
}

/* Decode a copy of each direction for the log and the script. */
static void watch(hdlc_decoder_t *d, const uint8_t *data, size_t n, const char *arrow, bool out)
{
    for (size_t i = 0; i < n; i++) {
        const hdlc_result_t res = hdlc_decoder_push(d, data[i]);
        if (res == HDLC_FRAME) {
            sim_log("%s %s", arrow, sim_hex(d->buf, d->frame_len));
            if (out)
                script_saw_host(d->buf, d->frame_len);
        } else if (res != HDLC_NONE) {
            sim_log("%s damaged frame (%d)", arrow, (int)res);
        }
    }
}

static hdlc_decoder_t watch_in, watch_out;
static uint8_t watch_in_buf[SPINEL_RX_FRAME_MAX + 2], watch_out_buf[SPINEL_TX_FRAME_MAX + 2];

static bool write_host(void *ctx, const uint8_t *data, size_t len, bool solicited)
{
    (void)ctx;
    if (!transport_write(data, len, solicited)) {
        sim_log("host  output full, frame refused");
        return false;
    }
    watch(&watch_out, data, len, "host  <--", true);
    return true;
}

static void on_connect(void)
{
    in_len = 0;
    if (announce)
        spinel_rcp_start(&rcp, RCP_RESET_POWER_ON);
}

static void host_task(void)
{
    /* spinel may advance the clock (synchronous ops), which may queue more input: loop */
    while (in_len) {
        static uint8_t chunk[sizeof in_buf];
        const size_t n = in_len;
        memcpy(chunk, in_buf, n);
        in_len = 0;
        for (size_t i = 0; i < n; i++) { /* octet by octet, so that the log is in order */
            watch(&watch_in, &chunk[i], 1, "host  -->", false);
            spinel_rcp_rx(&rcp, &chunk[i], 1);
        }
    }
    spinel_rcp_poll(&rcp);
}

/* ---- main ------------------------------------------------------------------------------------- */

static uint64_t wall_us(void)
{
    static struct timespec t0;
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    if (t0.tv_sec == 0)
        t0 = t;
    return (uint64_t)(t.tv_sec - t0.tv_sec) * 1000000u + (uint64_t)(t.tv_nsec / 1000) -
           (uint64_t)(t0.tv_nsec / 1000);
}

static void run_fast(void)
{
    unsigned n = 0;
    while (!sim_quit) {
        host_task();
        if (transport_active() && (n++ % 64u == 0))
            transport_poll(0, host_bytes, on_connect);
        if (!sim_step()) {
            if (in_len)
                continue;
            if (!transport_active())
                break;
            transport_poll(IDLE_POLL_US, host_bytes, on_connect);
        }
    }
}

static void run_real_time(void)
{
    uint64_t warned = 0;
    while (!sim_quit) {
        const uint64_t wall = wall_us();
        uint64_t next;
        if (sim_now > wall + 1000u) { /* the host task was blocked in a radio op */
            const struct timespec d = {.tv_nsec = (long)((sim_now - wall) % 1000000u) * 1000};
            nanosleep(&d, NULL);
            continue;
        }
        if (sim_next(&next) && next <= wall) {
            if (wall - next > LAG_WARN_US && wall > warned + 1000000u) {
                sim_log("warn  simulation is %llu us behind", (unsigned long long)(wall - next));
                warned = wall;
            }
            (void)sim_step();
        } else {
            int64_t wait = IDLE_POLL_US;
            if (wall > sim_now)
                sim_now = wall;
            if (sim_next(&next) && (int64_t)(next - wall) < wait)
                wait = (int64_t)(next - wall);
            /* poll has 1 ms resolution: for less, only look */
            transport_poll(in_len ? 0 : wait < 1000 ? 0 : wait - 999, host_bytes, on_connect);
        }
        host_task();
    }
}

static void on_signal(int sig)
{
    (void)sig;
    sim_quit = true;
}

static int usage(void)
{
    fprintf(stderr,
            "usage: rcp_sim [--tcp PORT] [--pty PATH] [--script FILE] [--seed N] [--noise DBM]\n"
            "               [--ack-delay US] [--announce] [--fast] [--ideal-phy] [--log FILE]\n"
#ifdef RCP_SIM_WAVEFORM
            "               [--wave] [--cfo HZ] [--invert] [--seam-garbage N]\n"
#endif
            "PORT 0 picks a free one. See tests/host/rcp_sim/README.md.\n");
    return 2;
}

int main(int argc, char **argv)
{
    enum { TCP = 1, PTY, SCRIPT, SEED, NOISE, ACK_DELAY, ANNOUNCE, FAST, IDEAL, LOG, WAVE, CFO,
           INVERT, SEAM };
    static const struct option options[] = {
        {"tcp", required_argument, NULL, TCP},       {"pty", required_argument, NULL, PTY},
        {"script", required_argument, NULL, SCRIPT}, {"seed", required_argument, NULL, SEED},
        {"noise", required_argument, NULL, NOISE},   {"ack-delay", required_argument, NULL, ACK_DELAY},
        {"announce", no_argument, NULL, ANNOUNCE},   {"fast", no_argument, NULL, FAST},
        {"ideal-phy", no_argument, NULL, IDEAL},     {"log", required_argument, NULL, LOG},
#ifdef RCP_SIM_WAVEFORM
        {"wave", no_argument, NULL, WAVE},           {"cfo", required_argument, NULL, CFO},
        {"invert", no_argument, NULL, INVERT},       {"seam-garbage", required_argument, NULL, SEAM},
#endif
        {0}};
    const char *script = NULL, *log = NULL, *pty = NULL;
    int tcp = -1;
    bool fast = false;
#ifdef RCP_SIM_WAVEFORM
    double cfo = 0;
    bool invert = false;
    unsigned seam = 0;
#endif
    for (int c; (c = getopt_long(argc, argv, "", options, NULL)) != -1;) {
        switch (c) {
        case TCP: tcp = atoi(optarg); break;
        case PTY: pty = optarg; break;
        case SCRIPT: script = optarg; break;
        case SEED: sim_seed((uint32_t)strtoul(optarg, NULL, 0)); break;
        case NOISE: air_noise_dbm = atof(optarg); break;
        case ACK_DELAY: sim_ack_delay_us = (unsigned)atoi(optarg); break;
        case ANNOUNCE: announce = true; break;
        case FAST: fast = true; break;
        case IDEAL: phy = &phy_ideal; break;
        case LOG: log = optarg; break;
#ifdef RCP_SIM_WAVEFORM
        case WAVE: phy = &phy_wave; break;
        case CFO: cfo = atof(optarg); break;
        case INVERT: invert = true; break;
        case SEAM: seam = (unsigned)atoi(optarg); break;
#endif
        default: return usage();
        }
    }
    if (optind != argc || tcp > 65535 || (tcp < 0 && !pty && !(fast && script)))
        return usage();
#ifdef RCP_SIM_WAVEFORM
    phy_wave_config(cfo, invert, seam);
#endif
    if (!sim_log_open(log)) {
        perror(log);
        return 2;
    }
    if (script && !script_load(script))
        return 2;
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    hdlc_decoder_init(&watch_in, watch_in_buf, sizeof watch_in_buf);
    hdlc_decoder_init(&watch_out, watch_out_buf, sizeof watch_out_buf);
    rcp_radio_t radio;
    radio_init(&radio);
    spinel_rcp_init(&rcp, &radio, write_host, NULL, "ESPHAZIGBEEGW-SIM/0.1.0; HOST");
    sim_log("start rcp_sim, %s PHY", phy->name);
    if ((tcp >= 0 && !transport_open_tcp((uint16_t)tcp)) || (pty && !transport_open_pty(pty))) {
        transport_close();
        return 2;
    }
    if (fast)
        run_fast();
    else
        run_real_time();
    transport_close();
    radio_log_stats();
    if (sim_failures)
        fprintf(stderr, "%u expectation(s) failed\n", sim_failures);
    return sim_failures ? 1 : 0;
}
