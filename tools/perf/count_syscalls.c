// Counts the file syscalls a process makes, by wrapping libc's functions (LD_PRELOAD), and prints
// the totals when it exits. perf can't trace syscalls without root; this can.
//
//     cc -O2 -shared -fPIC tools/perf/count_syscalls.c -o count_syscalls.so -ldl
//     LD_PRELOAD=./count_syscalls.so build/release/tests/mapsql_profile --workload scan
#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

static unsigned long preads, pwrites, syncs, fcntls, fstats, read_bytes, written_bytes;

// The libc function this one wraps, found on first use.
#define REAL(name)                                                                                 \
    static __typeof__(&name) real_##name;                                                          \
    if (!real_##name)                                                                              \
    real_##name = (__typeof__(&name))dlsym(RTLD_NEXT, #name)

ssize_t pread64(int fd, void *buffer, size_t count, off64_t offset)
{
    REAL(pread64);
    preads++;
    read_bytes += count;
    return real_pread64(fd, buffer, count, offset);
}
ssize_t pread(int fd, void *buffer, size_t count, off_t offset)
{
    REAL(pread);
    preads++;
    read_bytes += count;
    return real_pread(fd, buffer, count, offset);
}
ssize_t pwrite64(int fd, const void *buffer, size_t count, off64_t offset)
{
    REAL(pwrite64);
    pwrites++;
    written_bytes += count;
    return real_pwrite64(fd, buffer, count, offset);
}
ssize_t pwrite(int fd, const void *buffer, size_t count, off_t offset)
{
    REAL(pwrite);
    pwrites++;
    written_bytes += count;
    return real_pwrite(fd, buffer, count, offset);
}
int fsync(int fd)
{
    REAL(fsync);
    syncs++;
    return real_fsync(fd);
}
int fdatasync(int fd)
{
    REAL(fdatasync);
    syncs++;
    return real_fdatasync(fd);
}
int fcntl64(int fd, int command, ...)
{
    va_list list;
    va_start(list, command);
    void *argument = va_arg(list, void *);
    va_end(list);
    REAL(fcntl64);
    fcntls++;
    return real_fcntl64(fd, command, argument);
}
int fcntl(int fd, int command, ...)
{
    va_list list;
    va_start(list, command);
    void *argument = va_arg(list, void *);
    va_end(list);
    REAL(fcntl);
    fcntls++;
    return real_fcntl(fd, command, argument);
}
int fstat64(int fd, struct stat64 *status)
{
    REAL(fstat64);
    fstats++;
    return real_fstat64(fd, status);
}
int fstat(int fd, struct stat *status)
{
    REAL(fstat);
    fstats++;
    return real_fstat(fd, status);
}

__attribute__((destructor)) static void Report(void)
{
    fprintf(stderr,
            "syscalls: pread %lu (%lu MB), pwrite %lu (%lu MB), sync %lu, fcntl %lu, fstat %lu\n",
            preads, read_bytes >> 20, pwrites, written_bytes >> 20, syncs, fcntls, fstats);
}
