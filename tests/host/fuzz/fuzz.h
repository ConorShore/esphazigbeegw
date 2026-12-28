// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * fuzz.h - what the fuzz targets share. A target is one file fuzz_<name>.c with the entry point of libFuzzer.
 * With ZB_FUZZ=ON it is linked with libFuzzer; otherwise with replay.c, which runs it over files.
 *
 * Every target takes its input apart with fuzz_u8() and friends, which return 0 at the end of the input, and
 * keeps no state from one input to the next, so that a file always gives the same run.
 */
#ifndef ZB_FUZZ_H
#define ZB_FUZZ_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

/** A rule of the code under test. A violation counts as a crash. */
#define FUZZ_CHECK(cond)                                                                           \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "%s:%d: rule violated: %s\n", __FILE__, __LINE__, #cond);              \
            abort();                                                                               \
        }                                                                                          \
    } while (0)

typedef struct {
    const uint8_t *p;
    size_t left;
} fuzz_in_t;

static inline uint8_t fuzz_u8(fuzz_in_t *in)
{
    if (in->left == 0)
        return 0;
    in->left--;
    return *in->p++;
}

static inline uint16_t fuzz_u16(fuzz_in_t *in)
{
    const uint16_t low = fuzz_u8(in);
    return (uint16_t)(low | fuzz_u8(in) << 8);
}

static inline uint64_t fuzz_u64(fuzz_in_t *in)
{
    uint64_t v = 0;
    for (unsigned i = 0; i < 8; i++)
        v |= (uint64_t)fuzz_u8(in) << (8 * i);
    return v;
}

/** n octets into out, zeros after the end of the input. */
static inline void fuzz_bytes(fuzz_in_t *in, uint8_t *out, size_t n)
{
    for (size_t i = 0; i < n; i++)
        out[i] = fuzz_u8(in);
}

/**
 * A heap block of exactly n octets, so that the address sanitizer sees an access one octet outside.
 * Apple's clang says of it that it "might be an allocator wrapper" and wants it marked for Apple's typed allocator.
 * It is one on purpose, and a test program; switched off for this function alone. No other compiler has the warning.
 */
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wallocator-wrappers"
#endif
static inline void *fuzz_alloc(size_t n)
{
    void *p = malloc(n ? n : 1);
    if (!p)
        abort();
    return p;
}
#if defined(__clang__)
#pragma clang diagnostic pop
#endif

#endif /* ZB_FUZZ_H */
