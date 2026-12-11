// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation; either version 2 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License along
// with this program; if not, write to the Free Software Foundation, Inc.,
// 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.

// POSIX functions referenced by third-party libraries (OpenSSL, FFmpeg) that
// devkitA64/newlib does not implement on Horizon. Provided here as sane stubs so
// the .nro links; Horizon has no multi-user model or POSIX signal masking.

#include <errno.h>
#include <limits.h>
#include <malloc.h>
#include <signal.h>
#include <stddef.h>
#ifdef VITA3K_SWITCH32
#include <sys/_iovec.h>
#endif
#include <sys/types.h>
#include <unistd.h>

#include <switch.h>
#ifdef __SWITCH2__
#include <nx2_platform.h>
#endif

uid_t getuid(void) { return 0; }
uid_t geteuid(void) { return 0; }
gid_t getgid(void) { return 0; }
gid_t getegid(void) { return 0; }

// OpenSSL's getrandom seed backend probes getentropy as a weak symbol. Horizon
// exposes a real cryptographically secure RNG service, so bridge it here rather
// than letting TLS/key generation run without automatic reseeding. libnx's
// service guard makes the short initialise/use/exit sequence thread-safe.
int getentropy(void *buffer, size_t length) {
    if (length == 0)
        return 0;
    if (buffer == NULL && length != 0) {
        errno = EFAULT;
        return -1;
    }

    const Result init_rc = csrngInitialize();
    if (R_FAILED(init_rc)) {
        errno = EIO;
        return -1;
    }

    const Result random_rc = csrngGetRandomBytes(buffer, length);
    csrngExit();
    if (R_FAILED(random_rc)) {
        errno = EIO;
        return -1;
    }
    return 0;
}

int pthread_sigmask(int how, const sigset_t *set, sigset_t *oldset) {
    (void)how;
    (void)set;
    if (oldset)
        *oldset = 0;
    return 0;
}

long sysconf(int name) {
    switch (name) {
#ifdef _SC_NPROCESSORS_ONLN
    case _SC_NPROCESSORS_ONLN:
#endif
#ifdef _SC_NPROCESSORS_CONF
    case _SC_NPROCESSORS_CONF:
#endif
#ifdef __SWITCH2__
        return nx2CoreCount(); // Switch 2: 6 CPU cores available to the process.
#else
        return 3; // Switch: 3 CPU cores available to applications.
#endif
#ifdef _SC_PAGESIZE
    case _SC_PAGESIZE:
#endif
        return 0x1000;
#ifdef _SC_PHYS_PAGES
    case _SC_PHYS_PAGES: {
        // Mesa sizes its GPU memory heap from this (NVK will not start
        // without it): the memory this program may use.
        u64 total = 0;
        if (R_FAILED(svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0)))
            total = 0;
#ifdef VITA3K_SWITCH32
        // A 32-bit process reaches less: Mesa's memory comes from newlib's heap.
        extern char *fake_heap_start, *fake_heap_end;
        const u64 heap = (u64)(fake_heap_end - fake_heap_start);
        if (total == 0 || heap < total)
            total = heap;
#endif
        return (long)(total / 0x1000);
    }
#endif
    default:
        errno = EINVAL;
        return -1;
    }
}

#ifdef VITA3K_SWITCH32
// Validated scatter/gather I/O for libsmb2 on libnx32/newlib, derived from
// the Switch compatibility shims in Vita3K-nx / Cemu-NX / Dolphin-NX.
static int validate_iovec(const struct iovec *vectors, int count) {
    if (count < 0 || (count > 0 && vectors == NULL)) {
        errno = count < 0 ? EINVAL : EFAULT;
        return 0;
    }
#ifdef IOV_MAX
    if (count > IOV_MAX) {
        errno = EINVAL;
        return 0;
    }
#endif
    size_t total = 0;
    for (int i = 0; i < count; ++i) {
        if (vectors[i].iov_len > (size_t)SSIZE_MAX - total) {
            errno = EINVAL;
            return 0;
        }
        total += vectors[i].iov_len;
    }
    return 1;
}

ssize_t readv(int fd, const struct iovec *vectors, int count) {
    if (!validate_iovec(vectors, count))
        return -1;
    ssize_t total = 0;
    for (int i = 0; i < count; ++i) {
        if (vectors[i].iov_len == 0)
            continue;
        const ssize_t r = read(fd, vectors[i].iov_base, vectors[i].iov_len);
        if (r < 0)
            return total ? total : -1;
        total += r;
        if ((size_t)r < vectors[i].iov_len)
            break;
    }
    return total;
}

// Wrapped via -Wl,--wrap=writev on Switch32 because Mesa's rust_switch_stubs.c
// also defines writev, without the short-write and partial-EAGAIN handling
// that libsmb2 needs on non-blocking TCP sockets.
ssize_t __wrap_writev(int fd, const struct iovec *vectors, int count) {
    if (!validate_iovec(vectors, count))
        return -1;
    ssize_t total = 0;
    for (int i = 0; i < count; ++i) {
        if (vectors[i].iov_len == 0)
            continue;
        const ssize_t r = write(fd, vectors[i].iov_base, vectors[i].iov_len);
        if (r < 0)
            return total ? total : -1;
        total += r;
        if ((size_t)r < vectors[i].iov_len)
            break;
    }
    return total;
}
#endif

#if defined(VITA3K_SWITCH32) && !defined(VITA3K_SWITCH32_VULKAN)
// devkitARM's newlib has memalign but not posix_memalign (devkitA64's has both).
// With NVK linked, Mesa's rust_switch_stubs.c provides it.
int posix_memalign(void **memptr, size_t alignment, size_t size) {
    if (alignment < sizeof(void *) || (alignment & (alignment - 1)) != 0)
        return EINVAL;
    void *const block = memalign(alignment, size);
    if (block == NULL && size != 0)
        return ENOMEM;
    *memptr = block;
    return 0;
}
#endif
