// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * main() for a fuzz target without libFuzzer: runs it once over every file named, and over every file in every
 * directory named. A crash ends the process as it does in the fuzzer; the last line printed names the file.
 * Exit code 2 if a file cannot be read or there is none at all, so that an empty corpus is noticed.
 */
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "fuzz.h"

static unsigned files;

static int by_name(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

static void die(const char *path)
{
    perror(path);
    exit(2);
}

static void run_file(const char *path, size_t size)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        die(path);
    uint8_t *data = fuzz_alloc(size);
    if (fread(data, 1, size, f) != size)
        die(path);
    fclose(f);
    printf("%s (%zu octets)\n", path, size);
    fflush(stdout);
    (void)LLVMFuzzerTestOneInput(data, size);
    free(data);
    files++;
}

static void run_path(const char *path)
{
    struct stat st;
    if (stat(path, &st) != 0)
        die(path);
    if (!S_ISDIR(st.st_mode)) {
        run_file(path, (size_t)st.st_size);
        return;
    }
    DIR *d = opendir(path);
    if (!d)
        die(path);
    /* Counted first, so that the list is one block: GCC's analyzer loses the names over a realloc(). */
    size_t cap = 0;
    while (readdir(d))
        cap++;
    rewinddir(d);
    char **names = (char **)fuzz_alloc(cap * sizeof *names);
    size_t n = 0;
    while (n < cap) {
        const struct dirent *e = readdir(d);
        if (!e)
            break;
        if (e->d_name[0] == '.')
            continue;
        const size_t dir = strlen(path), name = strlen(e->d_name);
        names[n] = fuzz_alloc(dir + name + 2);
        /* Not snprintf(): GCC cannot see that the block is long enough and reports a cut-off string. */
        memcpy(names[n], path, dir + 1);
        names[n][dir] = '/';
        memcpy(names[n] + dir + 1, e->d_name, name + 1);
        n++;
    }
    closedir(d);
    if (n)
        qsort((void *)names, n, sizeof *names, by_name);
    for (size_t i = 0; i < n; i++) {
        run_path(names[i]);
        free(names[i]);
    }
    free((void *)names);
}

int main(int argc, char **argv)
{
    static const uint8_t nothing[1];
    (void)LLVMFuzzerTestOneInput(nothing, 0);
    for (int i = 1; i < argc; i++)
        run_path(argv[i]);
    printf("%u file(s) replayed\n", files);
    return files ? 0 : 2;
}
