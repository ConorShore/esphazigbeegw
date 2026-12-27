// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * zbtest.h - minimal test framework. One executable per test_*.c.
 *
 *     #include "zbtest.h"
 *     TEST(name) { CHECK(cond); CHECK_EQ(actual, expected); CHECK_MEM(actual, expected, n); }
 *     ZBTEST_MAIN()
 *
 * A failed CHECK is reported and the test goes on; REQUIRE leaves the test function. Exit code 1
 * if anything failed. Arguments: substrings of test names to run (default: all).
 * TRACE(...) is a printf shown only with ZBTEST_VERBOSE=1 in the environment.
 */
#ifndef ZBTEST_H
#define ZBTEST_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct zbtest_case {
    const char *name;
    void (*fn)(void);
    struct zbtest_case *next;
} zbtest_case_t;

static zbtest_case_t *zbtest_first;
static zbtest_case_t **zbtest_last = &zbtest_first;
static unsigned zbtest_failures;
static unsigned long zbtest_checks;

/* TEST() registers its test through a constructor on purpose; clang's -Wglobal-constructors reports
 * every one. Switched off for that function alone. GCC has no such warning and no such pragma. */
#if defined(__clang__)
#define ZBTEST_CONSTRUCTOR_BEGIN                                                                   \
    _Pragma("clang diagnostic push") _Pragma("clang diagnostic ignored \"-Wglobal-constructors\"")
#define ZBTEST_CONSTRUCTOR_END _Pragma("clang diagnostic pop")
#else
#define ZBTEST_CONSTRUCTOR_BEGIN
#define ZBTEST_CONSTRUCTOR_END
#endif

#define TEST(id)                                                                                   \
    static void test_##id(void);                                                                   \
    ZBTEST_CONSTRUCTOR_BEGIN                                                                       \
    __attribute__((constructor)) static void zbtest_reg_##id(void)                                 \
    {                                                                                              \
        static zbtest_case_t c = {#id, test_##id, NULL};                                           \
        *zbtest_last = &c;                                                                         \
        zbtest_last = &c.next;                                                                     \
    }                                                                                              \
    ZBTEST_CONSTRUCTOR_END                                                                         \
    static void test_##id(void)

static inline bool zbtest_report(bool ok, const char *file, int line, const char *expr)
{
    zbtest_checks++;
    if (!ok) {
        zbtest_failures++;
        printf("%s:%d: FAILED: %s\n", file, line, expr);
    }
    return ok;
}

/* CHECK_EQ widens any integer to long long. By function, not by cast: -Wbad-function-cast reports a
 * cast of a call. Only the 64-bit unsigned types change their sign on the way. */
static inline long long zbtest_wide(long long v) { return v; }
static inline long long zbtest_wide_u(unsigned long long v) { return (long long)v; }
#define ZBTEST_WIDE(x)                                                                             \
    _Generic((x), unsigned long: zbtest_wide_u, unsigned long long: zbtest_wide_u,                 \
             default: zbtest_wide)(x)

static inline void zbtest_eq(long long a, long long b, const char *file, int line, const char *expr)
{
    if (!zbtest_report(a == b, file, line, expr))
        printf("    got %lld (0x%llx), expected %lld (0x%llx)\n", a, (unsigned long long)a, b,
               (unsigned long long)b);
}

static inline void zbtest_mem(const void *a, const void *b, size_t n, const char *file, int line,
                              const char *expr)
{
    if (zbtest_report(n == 0 || memcmp(a, b, n) == 0, file, line, expr))
        return;
    for (int k = 0; k < 2; k++) {
        const uint8_t *p = k ? b : a;
        printf(k ? "    expected" : "    got     ");
        for (size_t i = 0; i < n && i < 64; i++)
            printf(" %02x", p[i]);
        printf("\n");
    }
}

#define CHECK(c) ((void)zbtest_report((c), __FILE__, __LINE__, #c))
#define CHECK_EQ(a, b)                                                                             \
    zbtest_eq(ZBTEST_WIDE(a), ZBTEST_WIDE(b), __FILE__, __LINE__, #a " == " #b)
#define CHECK_MEM(a, b, n) zbtest_mem((a), (b), (n), __FILE__, __LINE__, #a " == " #b)
/** |a - b| <= tol, for any arithmetic type. */
#define CHECK_NEAR(a, b, tol)                                                                      \
    CHECK((double)(a) - (double)(b) <= (double)(tol) && (double)(b) - (double)(a) <= (double)(tol))
#define REQUIRE(c)                                                                                 \
    do {                                                                                           \
        if (!zbtest_report((c), __FILE__, __LINE__, #c))                                           \
            return;                                                                                \
    } while (0)
#define TRACE(...) ((void)(getenv("ZBTEST_VERBOSE") && printf(__VA_ARGS__)))

/** Deterministic pseudo-random numbers for tests (xorshift32); seed must be non-zero. */
static inline uint32_t zbtest_rand(uint32_t *seed)
{
    uint32_t x = *seed;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    return *seed = x;
}

static inline int zbtest_run(int argc, char **argv)
{
    unsigned run = 0;
    for (zbtest_case_t *c = zbtest_first; c; c = c->next) {
        bool want = argc < 2;
        for (int i = 1; i < argc; i++)
            want = want || strstr(c->name, argv[i]);
        if (!want)
            continue;
        const unsigned before = zbtest_failures;
        c->fn();
        printf("%-4s %s\n", zbtest_failures == before ? "ok" : "FAIL", c->name);
        run++;
    }
    printf("%u tests, %lu checks, %u failures\n", run, zbtest_checks, zbtest_failures);
    return zbtest_failures || run == 0;
}

#define ZBTEST_MAIN()                                                                              \
    int main(int argc, char **argv) { return zbtest_run(argc, argv); }

#endif /* ZBTEST_H */
