// Test-only instrumentation. Keep syscall counters and faults out of mmdu.
#include <sys/stat.h>
#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static atomic_uint opens;
static unsigned fail_at;

static int probe_openat(int fd, const char *path, int flags)
{
    if (++opens == fail_at) {
        errno = EMFILE;
        return -1;
    }
    return openat(fd, path, flags);
}

static int probe_fstatat(int fd, const char *path, struct stat *st, int flags)
{
    int result = fstatat(fd, path, st, flags);
    if (result == 0 && strcmp(path, "other-volume") == 0)
        st->st_dev ^= 1;
    return result;
}

#define openat probe_openat
#define fstatat probe_fstatat
#define main mmdu_main
#include "../mmdu.c"
#undef main

int main(int argc, char **argv)
{
    const char *fault = getenv("FAIL_OPEN_NUMBER");
    if (fault)
        fail_at = (unsigned)strtoul(fault, NULL, 10);
    int status = mmdu_main(argc, argv);
    fprintf(stderr, "%u\n", atomic_load(&opens));
    return status;
}
