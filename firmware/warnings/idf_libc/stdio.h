/* SPDX-License-Identifier: AGPL-3.0-or-later
 * In front of ESP-IDF's wrapper of the same name, to silence what it reports: see README.md here.
 * No include guard: the wrapper and the C library have their own. */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"        /* #include_next, here and in the wrapper */
#pragma GCC diagnostic ignored "-Wredundant-decls" /* flockfile, funlockfile */
#include_next <stdio.h>
#pragma GCC diagnostic pop
