// glibc 2.43 declares openat2 itself, with another argument type than the hook's.
#define _GNU_SOURCE
#define openat2 glibc_openat2
#include <fcntl.h>
#undef openat2
#include "ddnatv-hook.c"
