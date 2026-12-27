# Two headers in front of ESP-IDF's C library wrappers

ESP-IDF's `esp_libc/platform_include` holds wrappers for C library headers. They must be found before the C library's own
headers, which the toolchain already names with `-isystem`, so that directory cannot become a system directory like the rest of
ESP-IDF ([`../README.md`, "Exceptions"](../README.md#exceptions)): the wrappers would never be read. Two of them, compiled with
our lists, report warnings of their own. For exactly those two this directory, which `zb_warnings()` puts first on the include
path of our ESP-IDF targets, has a header of the same name that switches those warnings off, includes the wrapper with
`#include_next`, and switches them on again. Nothing else is in the files, so the compiler reads the same declarations as before.
