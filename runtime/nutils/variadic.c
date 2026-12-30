#include <fcntl.h>

#ifdef __LINUX
#include <stdint.h>
#include <sys/prctl.h>
#endif

// std/libc declares these variadic C functions with fixed parameters, and the two are not called the same way
// everywhere: on Apple's arm64 variadic arguments go on the stack. They have a file of their own so that a program
// that uses them gets nothing else of the runtime.

int rt_open(const char *path, int flags, unsigned int mode) {
    return open(path, flags, mode);
}

#ifndef __WINDOWS
int rt_openat(int dirfd, const char *path, int flags, unsigned int mode) {
    return openat(dirfd, path, flags, mode);
}

int rt_fcntl(int fd, int cmd, void *arg) {
    return fcntl(fd, cmd, arg);
}
#endif

#ifdef __LINUX
int64_t rt_prctl(int64_t option, uint64_t arg2, uint64_t arg3, uint64_t arg4, uint64_t arg5) {
    return prctl((int) option, arg2, arg3, arg4, arg5);
}
#endif
