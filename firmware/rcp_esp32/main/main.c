/*
 * RCP firmware for the original ESP32: the program of the ESP32-S3 firmware, compiled as it is.
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * firmware/rcp/main/main.c names its chip in the version text it reports to the host. It is included here
 * unchanged, because a change to that file would change the S3 image, and the one call that formats the
 * version goes through the function below, which takes the "S3" out. When the two firmwares are merged the
 * name should come from the board component instead.
 */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

__attribute__((format(printf, 3, 4))) static int rcp_esp32_snprintf(char *dst, size_t cap, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    const int n = vsnprintf(dst, cap, fmt, ap);
    va_end(ap);
    char *at = cap ? strstr(dst, "; ESP32S3;") : NULL;
    if (!at)
        return n;
    at += sizeof "; ESP32" - 1u;
    memmove(at, at + 2, strlen(at + 2) + 1u);
    return n - 2;
}

#define snprintf rcp_esp32_snprintf
#include "../../rcp/main/main.c"
