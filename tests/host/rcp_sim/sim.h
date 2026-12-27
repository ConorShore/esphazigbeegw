// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * sim.h - internal interfaces of rcp_sim: the RCP firmware with a simulated radio.
 *
 *   transport.c  TCP / PTY <-> bytes                        main.c   options, main loop
 *   radio.c      rcp_radio_ops_t on top of zb_mac           core.c   clock, events, log, random
 *   air.c        who transmits what; default frame-level PHY
 *   air_wave.c   optional PHY through zb_mod and zb_demod (-DRCP_SIM_WAVEFORM=ON)
 *   peer.c       simulated devices                          script.c script files, expectations
 *
 * One thread. Events change the radio side only; spinel runs from the main loop, like the host
 * task on the target. A synchronous radio op advances simulated time from inside (radio.c).
 */
#ifndef RCP_SIM_H
#define RCP_SIM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "rcp_radio.h"
#include "zb_demod.h"

/* ---- core.c ---- */

typedef void (*sim_fn_t)(void *ctx, uint64_t arg);

extern uint64_t sim_now; /* us since start; also the radio clock */
extern bool sim_quit;
extern unsigned sim_failures; /* expectations not met; makes the exit code 1 */

void sim_at(uint64_t at_us, sim_fn_t fn, void *ctx, uint64_t arg);
bool sim_next(uint64_t *at_us); /* time of the next event */
bool sim_step(void);            /* run the next event; false if there is none */
void sim_reset(void); /* time 0, no events, first seed: for a process that simulates many times (fuzz/) */
void sim_seed(uint32_t seed);
uint32_t sim_rand(void);
double sim_gauss(void);
bool sim_log_open(const char *path);
void sim_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
/* Hexadecimal text in one of a few static buffers. */
const char *sim_hex(const uint8_t *d, size_t n);

/* ---- air.c ---- */

#define SRC_RCP (-1)
#define SRC_NOISE (-2) /* interference: energy, no frame */

typedef struct air_tx {
    struct air_tx *next;
    uint64_t start_us, end_us;
    int src;         /* SRC_* or peer index */
    uint8_t channel;
    double dbm;      /* at the RCP; for SRC_RCP the transmit power */
    uint8_t len;     /* 0 for noise */
    uint8_t psdu[ZB_PSDU_MAX];
    uint32_t *words; /* waveform PHY only */
    uint32_t word_count;
} air_tx_t;

/* The PHY model: what a receiver makes of what is on air. */
typedef struct {
    const char *name;
    void (*air_start)(air_tx_t *tx); /* something begins to be on air now */
    void (*listen)(int channel);     /* RCP receiver restarted on a channel; -1 = off */
    bool (*in_frame)(void);
    double (*energy)(uint8_t channel, uint64_t from_us, uint64_t to_us); /* mean dBm at the RCP */
    bool (*peer_hears)(const air_tx_t *tx, int peer); /* good FCS at a peer? */
} sim_phy_t;

extern const sim_phy_t *phy;
extern const sim_phy_t phy_ideal;
#ifdef RCP_SIM_WAVEFORM
extern const sim_phy_t phy_wave;
void phy_wave_config(double cfo_hz, bool invert, unsigned seam_garbage);
#endif
extern double air_noise_dbm;
extern air_tx_t *air_list; /* on air now or during the last 10 ms */

/* Put a frame on air now (len 0: noise for duration_us). Returns its end time. */
uint64_t air_send(int src, uint8_t channel, double dbm, const uint8_t *psdu, uint8_t len,
                  uint64_t duration_us);
void air_reset(void); /* forget all; only after sim_reset(), because events refer to what is on air */
double air_level(const air_tx_t *tx, int receiver); /* dBm at a peer or SRC_RCP */
int air_last_peer(uint64_t end_us); /* peer whose frame ended closest to a time, or -1 */

/* ---- radio.c ---- */

extern unsigned sim_ack_delay_us;
void radio_init(rcp_radio_t *out);
void radio_rx_event(const zb_demod_event_t *ev); /* from the PHY model */
void radio_log_stats(void);

/* ---- peer.c ---- */

#define PEERS_MAX 32
typedef struct {
    char name[16];
    uint16_t short_addr;
    uint64_t ext_addr;
    int rssi;
    uint8_t channel;
    bool ack;
    unsigned ack_delay;
    double cfo;
    uint16_t pan;
    bool beacon; /* answers Beacon Requests, like a router that permits joining */
} peer_cfg_t;

int peer_add(const peer_cfg_t *cfg); /* index, or -1 */
void peers_reset(void); /* no peers; only after sim_reset() */
int peer_find(const char *name);
peer_cfg_t *peer_cfg(int peer);
void peer_send(int peer, const uint8_t *psdu_no_fcs, uint8_t len, unsigned retries);
void peer_poll(int peer, uint16_t pan, bool ext_src, uint64_t every_us);
void peer_join(int peer, uint8_t capability);
void peers_air_end(const air_tx_t *tx);

/* ---- script.c ---- */

bool script_load(const char *path);
/* Things a script can expect. a, b: peer index or SRC_RCP. */
void script_saw_ack(int from, int to, bool fp);
void script_saw_tx(const uint8_t *psdu, size_t len);
void script_saw_host(const uint8_t *payload, size_t len);
void script_saw_peer(int peer, const char *event); /* acked noack data nodata joined joinfail */

/* ---- main.c: bytes for spinel, consumed by the main loop only ---- */
void host_inject(const uint8_t *payload, size_t len); /* one Spinel payload */

/* ---- transport.c ---- */

typedef void (*transport_rx_t)(const uint8_t *data, size_t len);
typedef void (*transport_event_t)(void);

bool transport_open_tcp(uint16_t port);
bool transport_open_pty(const char *path);
bool transport_active(void); /* at least one was opened */
/* Wait up to timeout_us for input, hand it to rx, and flush output. */
void transport_poll(int64_t timeout_us, transport_rx_t rx, transport_event_t connected);
bool transport_write(const uint8_t *data, size_t len, bool solicited);
void transport_close(void);

#endif /* RCP_SIM_H */
