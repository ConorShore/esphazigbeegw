/*
 * sdr_exp.c - link experiment: records to text. Core 0, in flash. Compiled only with the option on.
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include <inttypes.h>
#include <stdio.h>

#include "esp_timer.h"

#include "sdr_exp.h"
#include "sdr_radio.h"

#define XP_PERIOD_US 30000000LL

sdr_exp_t sdr_exp;
static const char *version = "?";
static int64_t announce_at; /* 0: at once */

void sdr_exp_start(const char *ver)
{
    version = ver;
    announce_at = 0;
}

/* The line is cut at the end of the buffer on purpose: n counts what would have been written, so the
 * first piece that does not fit ends the line. GCC reports every such piece
 * (firmware/warnings/README.md, "Exceptions"). */
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-truncation"
#endif
static void announce(char *dst, size_t cap, int64_t now)
{
    size_t n = (size_t)snprintf(dst, cap, "XP mode=%d trim=%d arms=", CONFIG_SDR_RADIO_LINK_EXP_MODE,
                                CONFIG_SDR_RADIO_ACK_TRIM_CYCLES);
    for (unsigned k = 0; k < XP_ARMS && n < cap; k++)
        n += (size_t)snprintf(dst + n, cap - n, "%s%d:%u:%u", k ? "," : "", sdr_exp_arms[k].off_us,
                              (unsigned)sdr_exp_arms[k].step, (unsigned)sdr_exp_arms[k].flags);
    for (unsigned k = 0; k < XP_GAPS && n < cap; k++)
        n += (size_t)snprintf(dst + n, cap - n, "%s%u", k ? "," : " gaps=", (unsigned)sdr_exp_gaps[k]);
    if (n < cap)
        (void)snprintf(dst + n, cap - n, " ver=%s up=%" PRIu32 " refused=%" PRIu32, version,
                       (uint32_t)(now / 1000000), sdr_exp.refused);
}
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif

bool sdr_exp_line(char *dst, size_t cap)
{
    const int64_t now = esp_timer_get_time();
    if (now >= announce_at) {
        announce_at = now + XP_PERIOD_US;
        announce(dst, cap, now);
        return true;
    }
    uint32_t i;
    if (!zb_spsc_can_pop(&sdr_exp.ring, &i))
        return false;
    const xp_rec_t r = sdr_exp.slot[i];
    zb_spsc_pop(&sdr_exp.ring);
    switch (r.kind) {
    case 'A':
        (void)snprintf(dst, cap, "XA n=%u t=%" PRIu32 " a=%04x q=%u l=%u f=%04x m=%u k=%d e=%" PRId32 " w=%" PRIu32
                       " d=%d i=%d v=%u c=%d p=%d x=%u", r.n, r.t_us, r.addr, r.seq, r.len, r.fcs, r.arm,
                       r.slack_us, r.late, r.done, r.delay_us, r.rssi, r.lqi, r.cfo_khz, r.energy, r.flags);
        break;
    case 'D':
        (void)snprintf(dst, cap, "XD n=%u t=%" PRIu32 " a=%04x q=%u l=%u r=%d m=%u y=%c u=%" PRId32 " j=%" PRIu32
                       " p=%d g=%d i=%d v=%u h=%u", r.n, r.t_us, r.addr, r.seq, r.len, r.slack_us, r.arm, r.flags,
                       r.late, r.done, r.energy, r.delay_us, r.rssi, r.lqi, r.fcs);
        break;
    case 'B':
        (void)snprintf(dst, cap, "XB n=%u t=%" PRIu32 " l=%u v=%u", r.n, r.t_us, r.len, r.lqi);
        break;
    default:
        (void)snprintf(dst, cap, "XF n=%u t=%" PRIu32 " a=%04x q=%u l=%u r=%u i=%d", r.n, r.t_us, r.addr, r.seq,
                       r.len, r.flags, r.rssi);
        break;
    }
    return true;
}
