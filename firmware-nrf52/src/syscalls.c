// SPDX-License-Identifier: MIT OR Apache-2.0
//
// newlib-nano system call stubs: there is no file system or console behind
// stdio here (logging goes through log.c), so these only satisfy the linker
// for library code that references them.
#include <errno.h>
#include <sys/stat.h>

int _close(int fd) { (void)fd; errno = EBADF; return -1; }
int _fstat(int fd, struct stat *st) { (void)fd; st->st_mode = S_IFCHR; return 0; }
int _getpid(void) { return 1; }
int _isatty(int fd) { (void)fd; return 1; }
int _kill(int pid, int sig) { (void)pid; (void)sig; errno = EINVAL; return -1; }
int _lseek(int fd, int off, int whence) { (void)fd; (void)off; (void)whence; return 0; }
int _read(int fd, char *buf, int len) { (void)fd; (void)buf; (void)len; return 0; }
int _write(int fd, const char *buf, int len) { (void)fd; (void)buf; return len; }

// Heap for newlib (float printf, strtok): bounded by the linker's heap
// section, not left to grow into .data or the stack.
extern char __HeapBase, __HeapLimit;
void *_sbrk(int incr)
{
    static char *brk = &__HeapBase;
    if (incr < 0 || brk + incr > &__HeapLimit) {
        errno = ENOMEM;
        return (void *)-1;
    }
    char *p = brk;
    brk += incr;
    return p;
}
