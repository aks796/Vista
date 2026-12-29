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

// Pieces only the 32-bit (AArch32) build needs.

#include "../../switch32/launcher/source/vista_move.h"
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>

#include <switch.h>

#include "switch32_support.h"

#include "../../switch32/launcher/source/vista_logs.h"

// MOD0 extension records placed immediately after libnx32's LNY1 by dcr32.ld
// (.crt0.mod0ext). Sphaira reads the first 0x400 bytes of the NRO in one call:
//  - LNY2: marks current libnx ABI revision (1) so Sphaira shows no outdated-ABI warning.
//  - XEN0: requests Xenosphere's vita32 memory layout (value 1 = Vita32) for hbl32 launches
//          and HOME Menu forwarders, eliminating exefs.nsp overrides.
__attribute__((section(".crt0.mod0ext"), used, aligned(4)))
static const u32 switch32_mod0_ext[6] = {
    0x32594E4Cu, 1u, 0u, // "LNY2", abi_revision = 1, reserved = 0
    0x304E4558u, 1u, 0u, // "XEN0", layout = 1 (Vita32), flags = 0
};

// The process's own handle, from the startup code (crt0_reloc.c), which
// opens the one session an application may create for itself to get it.
// When launched as a native 32-bit NRO under hbl32, envGetOwnProcessHandle()
// already holds hbl32's handle; close our duplicate instead of overwriting it.
extern volatile u32 __dcr_self_handle;

static void switch32_share_own_handle_once(void) {
    const u32 handle = __dcr_self_handle;
    if (!handle)
        return;
    __dcr_self_handle = 0;
    if (envGetOwnProcessHandle() != INVALID_HANDLE) {
        svcCloseHandle(handle);
    } else {
        envSetOwnProcessHandle(handle);
    }
}

__attribute__((constructor)) static void switch32_share_own_handle(void) {
    switch32_share_own_handle_once();
}

// The guest memory window (0x80000000-0xBFFFFFFF, mem.cpp's identity mapping)
// is reserved in libnx's virtual-memory manager before any service starts
// (__appInit below). libnx picks the addresses of shared and transfer memory
// (HID, applet, nvdrv...) at random among free ones, and with the Vita layout
// that window is free: a mapping there would sit on the game's own addresses.
// The kernel's own placements (thread-local pages) stay in the code region for
// a 32-bit process.
//
// libnx32's heap set-up (init.c): the whole 1 GiB heap region.
extern char *fake_heap_start;
extern char *fake_heap_end;

void __libnx_initheap(void) {
    void *addr = NULL;
    size_t size = 0;
    if (envHasHeapOverride()) {
        addr = envGetHeapOverrideAddr();
        size = envGetHeapOverrideSize();
    } else {
        u64 total = 0, used = 0, region = 0;
        svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
        svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
        svcGetInfo(&region, InfoType_HeapRegionSize, CUR_PROCESS_HANDLE, 0);
        u64 want = total > used + 0x200000 ? (total - used - 0x200000) & ~0x1FFFFFull : 0;
        if (region && want > region)
            want = region & ~0x1FFFFFull; // the 1 GiB heap region
        size = want ? (size_t)want : 0x2000000;
        Result rc = svcSetHeapSize(&addr, size);
        while (R_FAILED(rc) && size > 0x2000000) {
            size = (size / 2) & ~(size_t)0x1FFFFF;
            rc = svcSetHeapSize(&addr, size);
        }
        if (R_FAILED(rc))
            diagAbortWithResult(MAKERESULT(Module_Libnx, LibnxError_HeapAllocFailed));
    }
    fake_heap_start = (char *)addr;
    fake_heap_end = (char *)addr + size;
}

// libnx32's __appInit with two changes. (1) The guest window is reserved
// first (see above), once the main thread is set up, since the reservation
// allocates. (2) A failing service is recorded rather than fatal, so main()
// can report it once the SD card is mounted: under Ryujinx the time
// service's shared memory does not map for a 32-bit process (as the ports'
// android32 nx_init.c notes). Only sm stays fatal.
void __libnx_init_time(void);
void __libnx_init_cwd(void);
void __nx_win_init(void) __attribute__((weak));
void __nx_win_exit(void) __attribute__((weak));

Switch32InitResults g_switch32_init;

// What the startup relocator did (deps32's crt0_reloc.c): 0 nothing in code
// pages, 1 through writable aliases (hardware), 2 directly (emulator).
extern volatile u32 __dcr_reloc_path;

static VirtmemReservation *s_guest_window_res;

void __appInit(void) {
    switch32_share_own_handle_once();

    virtmemLock();
    s_guest_window_res = virtmemAddReservation((void *)0x80000000u, 0x40000000u);
    g_switch32_init.window_reserved = s_guest_window_res != NULL;
    virtmemUnlock();

    Result rc = smInitialize();
    if (R_FAILED(rc))
        diagAbortWithResult(MAKERESULT(Module_Libnx, LibnxError_InitFail_SM));

    if (hosversionGet() == 0 && R_SUCCEEDED(setsysInitialize())) {
        SetSysFirmwareVersion fw;
        if (R_SUCCEEDED(setsysGetFirmwareVersion(&fw)))
            hosversionSet(MAKEHOSVERSION(fw.major, fw.minor, fw.micro));
        setsysExit();
    }

    // The SD card first, so every later step leaves a line in boot.log.
    g_switch32_init.fs = fsInitialize();
    if (R_SUCCEEDED(g_switch32_init.fs)) {
        g_switch32_init.sdmc = fsdevMountSdmc();
        __libnx_init_cwd();
        // The folder was sdmc:/switch/vita3k32: moved before anything is written
        // (normally the launcher has done it already).
        if (R_SUCCEEDED(g_switch32_init.sdmc))
            vista_move_old_folder(NULL);
    } else {
        g_switch32_init.sdmc = g_switch32_init.fs;
    }
    switch32_boot_note("---- libnx: SD card up (fs 0x%X, sdmc 0x%X); relocations path %u, guest window reserved %d",
        g_switch32_init.fs, g_switch32_init.sdmc, (unsigned)__dcr_reloc_path, g_switch32_init.window_reserved);

    g_switch32_init.applet = appletInitialize();
    switch32_boot_note("libnx: applet 0x%X", g_switch32_init.applet);
    g_switch32_init.hid = hidInitialize();
    switch32_boot_note("libnx: hid 0x%X", g_switch32_init.hid);
    g_switch32_init.time = timeInitialize();
    if (R_SUCCEEDED(g_switch32_init.time))
        __libnx_init_time();
    switch32_boot_note("libnx: time 0x%X", g_switch32_init.time);
    if (__nx_win_init)
        __nx_win_init();
    // The C++ static constructors run next, then main().
    switch32_boot_note("libnx: window made");
}

// Runs before the program's other static constructors (priority 101).
__attribute__((constructor(101))) static void switch32_note_constructors(void) {
    switch32_boot_note("static constructors start");
}

static void switch32_stop_watch(void);
void userAppExit(void);

void __appExit(void) {
    switch32_stop_watch();
    userAppExit();
    if (__nx_win_exit)
        __nx_win_exit();
    fsdevUnmountAll();
    fsExit();
    if (R_SUCCEEDED(g_switch32_init.time))
        timeExit();
    hidExit();
    appletExit();
    smExit();
    if (s_guest_window_res) {
        virtmemLock();
        virtmemRemoveReservation(s_guest_window_res);
        virtmemUnlock();
        s_guest_window_res = NULL;
    }
}

static int s_logs = -1;

int switch32_logs_on(void) {
    if (s_logs < 0)
        s_logs = vista_logs_on();
    return s_logs;
}

void switch32_set_logs(int on) {
    s_logs = on;
}

static void boot_write(const char *text) {
    if (!switch32_logs_on())
        return;
    FILE *f = fopen(VITA3K_SWITCH_SD_DIR "boot.log", "a");
    if (!f)
        return;
    fprintf(f, "%8llu ms  %s\n", (unsigned long long)(armTicksToNs(armGetSystemTick()) / 1000000), text);
    fclose(f);
}

// The start-up watchdog's view of the breadcrumbs: when the last one was
// written, and which.
static volatile u64 s_watch_last_tick;
static char s_watch_last_note[96];

// Start-up breadcrumbs: one line per step, appended and closed each time, so
// the file shows how far a start got even when the process ends without a
// log or crash report.
void switch32_boot_note(const char *fmt, ...) {
    char text[512];
    va_list args;
    va_start(args, fmt);
    vsnprintf(text, sizeof(text), fmt, args);
    va_end(args);
    snprintf(s_watch_last_note, sizeof(s_watch_last_note), "%.95s", text);
    s_watch_last_tick = armGetSystemTick();
    boot_write(text);
}

// Start-up watchdog (switch32_boot_watch): a start that writes no breadcrumb
// for 5 s gets its main thread's place written to boot.log (pc, lr and the
// return addresses on its stack, as offsets in this program for the build's
// ELF), again at 15 s and 45 s. Starts that hang and are closed from the
// HOME menu leave no log and no crash report; this says where they stood.
extern char __code_start[];
extern char __rodata_start[];

// svcGetThreadContext3's output: the kernel's 64-bit layout for every thread.
typedef struct {
    u64 r[29];
    u64 fp, lr, sp, pc;
    u32 pstate, padding;
    u8 v[512];
    u32 fpcr, fpsr;
    u64 tpidr;
} Switch32KernelContext;

static Thread s_watch_thread;
static bool s_watch_started;
static Handle s_watch_main = INVALID_HANDLE;
static volatile bool s_watch_armed;
static volatile bool s_watch_stop;
// Set while a game's session stops (switch32_teardown_watch): no step for 15 s and
// this is called from the watchdog's thread (main_switch.cpp: back to the menu).
static void (*volatile s_teardown_stuck)(void);

static int watch_address(char *out, size_t cap, u32 address) {
    const u32 lo = (u32)(uintptr_t)__code_start, hi = (u32)(uintptr_t)__rodata_start;
    if (address >= lo && address < hi)
        return snprintf(out, cap, "0x%X", (unsigned)(address - lo));
    return snprintf(out, cap, "g:0x%X", (unsigned)address);
}

static void watch_report(unsigned long long quiet_ms) {
    char line[640];
    size_t n = (size_t)snprintf(line, sizeof(line), "watchdog: no step for %llu ms since '%s'", quiet_ms, s_watch_last_note);
    Switch32KernelContext ctx;
    // Nothing here allocates while the main thread is paused (it may hold the heap lock).
    if (R_SUCCEEDED(svcSetThreadActivity(s_watch_main, ThreadActivity_Paused))) {
        if (R_SUCCEEDED(svcGetThreadContext3((ThreadContext *)&ctx, s_watch_main))) {
            const u32 lo = (u32)(uintptr_t)__code_start, hi = (u32)(uintptr_t)__rodata_start;
            n += (size_t)snprintf(line + n, sizeof(line) - n, ": main thread pc ");
            n += (size_t)watch_address(line + n, sizeof(line) - n, (u32)ctx.pc);
            n += (size_t)snprintf(line + n, sizeof(line) - n, " lr ");
            n += (size_t)watch_address(line + n, sizeof(line) - n, (u32)ctx.r[14]);
            n += (size_t)snprintf(line + n, sizeof(line) - n, "%s, stack:", (ctx.pstate & 0x20) ? " (Thumb)" : "");
            const u32 sp = (u32)ctx.r[13];
            MemoryInfo info = { 0 };
            u32 page_info = 0;
            if (sp && R_SUCCEEDED(svcQueryMemory(&info, &page_info, sp)) && (info.perm & Perm_R)) {
                const u64 mapped_end = info.addr + info.size;
                const u32 end = (u32)((u64)sp + 4096 < mapped_end ? (u64)sp + 4096 : mapped_end);
                int found = 0;
                for (u32 at = sp & ~3u; at + 4 <= end && found < 16 && n + 16 < sizeof(line); at += 4) {
                    const u32 word = *(const volatile u32 *)(uintptr_t)at & ~1u;
                    if (word > lo + 4 && word < hi) {
                        n += (size_t)snprintf(line + n, sizeof(line) - n, " 0x%X", (unsigned)(word - lo));
                        found++;
                    }
                }
            }
        } else {
            n += (size_t)snprintf(line + n, sizeof(line) - n, ": the main thread's registers could not be read");
        }
        svcSetThreadActivity(s_watch_main, ThreadActivity_Runnable);
    }
    boot_write(line);
}

static void watch_loop(void *arg) {
    (void)arg;
    static const u64 marks_ms[] = { 5000, 15000, 45000 };
    u64 seen = 0;
    int reported = 0;
    while (!s_watch_stop) {
        svcSleepThread(100000000ull);
        if (s_watch_stop)
            break;
        if (!s_watch_armed)
            continue;
        const u64 last = s_watch_last_tick;
        if (last != seen) {
            seen = last;
            reported = 0;
        }
        const u64 quiet_ms = armTicksToNs(armGetSystemTick() - last) / 1000000;
        if (reported < 3 && quiet_ms >= marks_ms[reported]) {
            reported++;
            watch_report((unsigned long long)quiet_ms);
        }
        // A game's session that does not stop (a guest thread or the renderer that never
        // ends) left the last frame on screen for good: after 15 s Vista starts over.
        void (*const stuck)(void) = s_teardown_stuck;
        if (stuck && quiet_ms >= 15000) {
            s_teardown_stuck = NULL;
            s_watch_armed = false;
            boot_write("watchdog: the game's session did not stop in 15 s; leaving it");
            stuck();
            continue;
        }
        // Opening the GPU for NVK stalled (libnx's nv clean-up waits on its transfer memory
        // for good): the game was asked for again, so a fresh start goes back into it. Twice
        // at most in a row (.gpu_retries), then it is left to the player.
        if (quiet_ms >= 6000 && !strcmp(s_watch_last_note, "game: listing Vulkan devices")) {
            int tries = 0;
            FILE *f = fopen(VITA3K_SWITCH_SD_DIR ".gpu_retries", "rb");
            if (f) {
                if (fscanf(f, "%d", &tries) != 1)
                    tries = 0;
                fclose(f);
            }
            if (tries < 2 && (f = fopen(VITA3K_SWITCH_SD_DIR ".gpu_retries", "wb"))) {
                fprintf(f, "%d\n", tries + 1);
                fclose(f);
                boot_write("watchdog: the GPU did not open for NVK; starting again into the game");
                switch32_restart_program();
            }
            seen = armGetSystemTick(); /* no second try from this process */
            s_watch_armed = false;
        }
    }
}

void switch32_teardown_watch(void (*on_stuck)(void)) {
    s_teardown_stuck = on_stuck;
    switch32_boot_watch(on_stuck != NULL);
}

static void switch32_stop_watch(void) {
    if (!s_watch_started)
        return;
    s_teardown_stuck = NULL;
    s_watch_armed = false;
    s_watch_stop = true;
    threadWaitForExit(&s_watch_thread);
    threadClose(&s_watch_thread);
    s_watch_started = false;
    s_watch_stop = false;
}

void switch32_boot_watch(int on) {
    if (on && !s_watch_started) {
        s_watch_stop = false;
        s_watch_main = threadGetCurHandle();
        // Above the main thread's priority, so a main thread spinning on the
        // same core cannot keep it from looking.
        if (R_FAILED(threadCreate(&s_watch_thread, watch_loop, NULL, NULL, 0x4000, 0x20, -2)))
            return;
        if (R_FAILED(threadStart(&s_watch_thread)))
            return;
        s_watch_started = true;
    }
    s_watch_last_tick = armGetSystemTick();
    s_watch_armed = on != 0;
}

#ifndef VITA3K_SWITCH32_VULKAN
// Built without NVK (cmake/switch32.cmake). The renderer reaches Vulkan only
// through vkGetInstanceProcAddr, so answering every name with null makes
// instance creation fail cleanly and OpenGL is used.
typedef void (*PFN_vkVoidFunction)(void);

PFN_vkVoidFunction vkGetInstanceProcAddr(void *instance, const char *name) {
    (void)instance;
    (void)name;
    return NULL;
}

// The Switch renderer seeds Vulkan-Hpp with the driver's own (loaderless)
// entry point, and LSFG presents through vkQueuePresentKHR directly. Neither
// is reached once instance creation has failed.
PFN_vkVoidFunction vk_icdGetInstanceProcAddr(void *instance, const char *name) {
    return vkGetInstanceProcAddr(instance, name);
}

int vkQueuePresentKHR(void *queue, const void *present_info) {
    (void)queue;
    (void)present_info;
    return -3; // VK_ERROR_INITIALIZATION_FAILED
}
#endif

// devkitARM's libstdc++ is built for its baseline ARM, without word atomics,
// so its C++20 atomic wait/notify (atomic.o) calls these out-of-line helpers,
// which devkitARM ships no libatomic for. This file is compiled for ARMv8,
// where the builtins below are lock-free ldaex/stlex loops.
unsigned int switch32_atomic_fetch_add_4(volatile void *ptr, unsigned int value, int order) __asm__("__atomic_fetch_add_4");
unsigned int switch32_atomic_fetch_sub_4(volatile void *ptr, unsigned int value, int order) __asm__("__atomic_fetch_sub_4");

unsigned int switch32_atomic_fetch_add_4(volatile void *ptr, unsigned int value, int order) {
    (void)order;
    return __atomic_fetch_add((volatile unsigned int *)ptr, value, __ATOMIC_SEQ_CST);
}

unsigned int switch32_atomic_fetch_sub_4(volatile void *ptr, unsigned int value, int order) {
    (void)order;
    return __atomic_fetch_sub((volatile unsigned int *)ptr, value, __ATOMIC_SEQ_CST);
}

// libnx32's switch32.ld and deps32's dcr32.ld place PROVIDE_HIDDEN(__exidx_start = .)
// right after .ARM.extab without ALIGN(4). When .ARM.extab's size is not a
// multiple of 4, __exidx_start lands 1-3 bytes before the 4-byte-aligned
// .ARM.exidx section, shifting every unwind entry and breaking C++ exception
// handling. libgcc's get_eit_entry() calls this weak hook before falling back
// to __exidx_start directly, so round up to the real .ARM.exidx start here.
extern const char __exidx_start[] __attribute__((visibility("hidden")));
extern const char __exidx_end[] __attribute__((visibility("hidden")));

__attribute__((used, visibility("default"))) uintptr_t __gnu_Unwind_Find_exidx(uintptr_t pc, int *pcount) {
    (void)pc;
    const uintptr_t start = ((uintptr_t)__exidx_start + 3u) & ~(uintptr_t)3u;
    const uintptr_t end = (uintptr_t)__exidx_end;
    *pcount = end > start ? (int)((end - start) / 8u) : 0;
    return start;
}

// Thread priorities. libnx's pthread_create (newlib.c) starts every thread at
// 0x3B, the lowest priority an application may use. That suits background
// work, but Mesa's GL worker (glthread), which does the actual driver work
// for the render thread, then runs below every guest thread and only when a
// core has nothing else to do. New pthreads take their creator's priority
// instead, as POSIX threads do by default; threads that need another one set
// it themselves (guest threads, render, audio). Linked with
// --wrap=threadCreate (vita3k/CMakeLists.txt).
#define SWITCH32_PTHREAD_PRIORITY 0x3B

Result __real_threadCreate(Thread *t, ThreadFunc entry, void *arg, void *stack_mem, size_t stack_sz, int prio, int cpuid);

Result __wrap_threadCreate(Thread *t, ThreadFunc entry, void *arg, void *stack_mem, size_t stack_sz, int prio, int cpuid) {
    s32 creator = 0;
    if (prio == SWITCH32_PTHREAD_PRIORITY && R_SUCCEEDED(svcGetThreadPriority(&creator, CUR_THREAD_HANDLE)))
        prio = creator;
    return __real_threadCreate(t, entry, arg, stack_mem, stack_sz, prio, cpuid);
}

// ---------------------------------------------------------------------------
// Updates. The HOME-menu icon starts this core through its ExeFS override, so
// a newer launcher NRO would never run again on its own. At startup the core
// compares its own NSO's header (which carries the segments' SHA-256 hashes)
// with the one inside the NRO the icon names (the forwarder's /nextNroPath);
// when they differ it removes the override and restarts, and the launcher
// installs its copy. A marker stops a loop when that does not take.
// ---------------------------------------------------------------------------

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <ctype.h>
#include <sys/stat.h>

#include "../../switch32/launcher/source/dcr_exefs.h"
#include "../../switch32/launcher/source/vista_assets.h"
#include "../../switch32/launcher/source/vista_takeover.h"

#define SWITCH32_NSP_NAME "vita3k32.nsp"
#define SWITCH32_MARKER "sdmc:/switch/vista/.update"
#define NSO_HEADER_SIZE 0x100

static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint64_t rd64(const uint8_t *p) {
    return (uint64_t)rd32(p) | (uint64_t)rd32(p + 4) << 32;
}

// The first NSO_HEADER_SIZE bytes of the PFS0 entry `main`, for a PFS0 that
// starts at `base` in f. 0 on success.
static int pfs0_main_header(FILE *f, long base, uint8_t *out) {
    uint8_t h[16];
    if (fseek(f, base, SEEK_SET) || fread(h, 1, sizeof h, f) != sizeof h || memcmp(h, "PFS0", 4))
        return -1;
    const uint32_t n = rd32(h + 4), strsz = rd32(h + 8);
    if (n == 0 || n > 64 || strsz > 0x10000)
        return -1;
    const size_t table_size = 24 * (size_t)n + strsz;
    uint8_t *t = malloc(table_size);
    int rc = -1;
    if (t && fread(t, 1, table_size, f) == table_size) {
        for (uint32_t i = 0; i < n; i++) {
            const uint8_t *e = t + 24 * (size_t)i;
            const uint32_t name = rd32(e + 16);
            if (name + 5 > strsz || memcmp(t + 24 * (size_t)n + name, "main", 5) != 0 || rd64(e + 8) < NSO_HEADER_SIZE)
                continue;
            const long data = base + 16 + (long)table_size + (long)rd64(e);
            rc = fseek(f, data, SEEK_SET) == 0 && fread(out, 1, NSO_HEADER_SIZE, f) == NSO_HEADER_SIZE ? 0 : -1;
            break;
        }
    }
    free(t);
    return rc;
}

// The offset of file `name` at the top of the romfs of the NRO in f
// (android32's nro_romfs_file). 0 on success.
static int nro_romfs_offset(FILE *f, const char *name, long *off) {
    uint8_t h[0x20], aset[0x38], rh[0x50];
    if (fseek(f, 0, SEEK_SET) || fread(h, 1, sizeof h, f) != sizeof h || memcmp(h + 0x10, "NRO0", 4))
        return -1;
    const uint32_t nro_size = rd32(h + 0x18);
    if (fseek(f, (long)nro_size, SEEK_SET) || fread(aset, 1, sizeof aset, f) != sizeof aset || memcmp(aset, "ASET", 4))
        return -1;
    const uint64_t romfs = rd64(aset + 0x28), romfs_size = rd64(aset + 0x30);
    const long base = (long)nro_size + (long)romfs;
    if (!romfs_size || fseek(f, base, SEEK_SET) || fread(rh, 1, sizeof rh, f) != sizeof rh)
        return -1;
    const uint64_t ftab = rd64(rh + 0x38), ftab_size = rd64(rh + 0x40), data = rd64(rh + 0x48);
    if (ftab_size > (1u << 20))
        return -1;
    uint8_t *t = malloc((size_t)ftab_size);
    if (!t)
        return -1;
    int rc = -1;
    if (fseek(f, base + (long)ftab, SEEK_SET) == 0 && fread(t, 1, (size_t)ftab_size, f) == ftab_size) {
        const size_t want = strlen(name);
        for (size_t p = 0; p + 0x20 <= ftab_size;) {
            const uint32_t parent = rd32(t + p), nlen = rd32(t + p + 0x1C);
            if (p + 0x20 + nlen > ftab_size)
                break;
            if (parent == 0 && nlen == want && !memcmp(t + p + 0x20, name, want)) {
                *off = base + (long)data + (long)rd64(t + p + 8);
                rc = 0;
                break;
            }
            p += 0x20 + ((nlen + 3) & ~3u);
        }
    }
    free(t);
    return rc;
}

// The NRO the forwarder icon starts, as an sdmc: path. 0 on success.
// A HOME menu shortcut made by the home screen keeps the NRO it starts and its
// arguments in sdmc:/switch/vista/forwarders/<program id>.cfg, as
// "<nro>\0<arguments>\0" (its own program reads the same file). 0: read.
static int shortcut_cfg(uint64_t tid, char *nro, size_t nro_cap, char *args, size_t args_cap) {
    char path[96];
    snprintf(path, sizeof path, "sdmc:/switch/vista/forwarders/%016llx.cfg", (unsigned long long)tid);
    FILE *f = fopen(path, "rb");
    if (!f)
        return -1;
    char buf[2048 + 2] = { 0 };
    const size_t n = fread(buf, 1, sizeof buf - 2, f);
    fclose(f);
    const size_t len = strnlen(buf, n);
    if (len == 0 || len >= n)
        return -1;
    snprintf(nro, nro_cap, "%s", buf);
    snprintf(args, args_cap, "%s", buf + len + 1);
    return 0;
}

static uint64_t own_program_id(void) {
    u64 tid = 0;
    if (R_FAILED(svcGetInfo(&tid, InfoType_ProgramId, CUR_PROCESS_HANDLE, 0)))
        return 0;
    return tid;
}

// Started over a game from the Homebrew Menu (vista_takeover.h): this process
// is the game's title, running the core from the game's ExeFS override.
static int s_takeover;

int switch32_takeover_active(void) {
    // (a native NRO has no override to leave: it runs over a game in any title that isn't a forwarder's)
    return s_takeover || (!envIsNso() && !exefs_is_forwarder_tid(own_program_id()));
}

// Gives the game back: its override (this core) and the note of it go.
static void takeover_leave(uint64_t tid, const char *why) {
    char path[96];
    vista_takeover_override_path(tid, path, sizeof path);
    const int removed = remove(path) == 0;
    if (vista_takeover_game() == tid)
        remove(VISTA_TAKEOVER_GAME);
    switch32_boot_note("takeover: %s: %s %s", why, removed ? "removed" : "could not remove", path);
}

// A normal close: the game is the game again. Not when a restart of Vista's
// own is on its way (its next start needs the override).
static void takeover_at_exit(void) {
    if (!s_takeover)
        return;
    FILE *f = fopen(VISTA_TAKEOVER_RESTART, "rb");
    if (f) {
        fclose(f);
        return;
    }
    takeover_leave(own_program_id(), "Vista closed");
}

static char s_nro_path[FS_MAX_PATH + 16];
static int s_own_vista_forwarder = -1;

// True when `path` points to this Vista NRO (exact match with argv[0] or basename "vista.nro").
static int path_is_vista_nro(const char *path) {
    if (!path || !path[0])
        return 0;
    const char *p = path;
    while (*p == ' ' || *p == '"')
        p++;
    if (!strncasecmp(p, "sdmc:", 5))
        p += 5;
    size_t len = strlen(p);
    while (len && (p[len - 1] == '"' || p[len - 1] == ' ' || p[len - 1] == '\n' || p[len - 1] == '\r'))
        len--;
    if (!len)
        return 0;
    if (s_nro_path[0]) {
        const char *self = s_nro_path;
        if (!strncasecmp(self, "sdmc:", 5))
            self += 5;
        if (strlen(self) == len && !strncasecmp(self, p, len))
            return 1;
    }
    const char *base = p + len;
    while (base > p && base[-1] != '/')
        base--;
    const size_t blen = (size_t)((p + len) - base);
    return blen == 9 && !strncasecmp(base, "vista.nro", 9);
}

// True when running inside Vista's own 32-bit HOME Menu icon / game shortcut
// (program 0 with forwarders/<tid>.cfg) OR a Sphaira-created dedicated Vista
// forwarder (program 0 whose romfs:/nextNroPath directly targets vista.nro
// and has no /hbl32Program or /redirectProgramId).
static int is_own_vista_forwarder(void) {
    if (s_own_vista_forwarder >= 0)
        return s_own_vista_forwarder;
    const uint64_t tid = own_program_id();
    if (!exefs_is_forwarder_tid(tid) || (tid & 0xFFFu) != 0)
        return s_own_vista_forwarder = 0;
    char nro[FS_MAX_PATH + 8], args[2048];
    if (shortcut_cfg(tid, nro, sizeof nro, args, sizeof args) == 0)
        return s_own_vista_forwarder = 1;
    if (R_FAILED(romfsMountFromCurrentProcess("fwd")))
        return s_own_vista_forwarder = 0;
    int is_vista = 0;
    struct stat st;
    const int is_sphaira_multi = stat("fwd:/hbl32Program", &st) == 0;
    const int is_redirect = stat("fwd:/redirectProgramId", &st) == 0;
    if (!is_sphaira_multi && !is_redirect) {
        FILE *f = fopen("fwd:/nextNroPath", "rb");
        if (f) {
            char buf[FS_MAX_PATH + 8] = { 0 };
            const size_t n = fread(buf, 1, sizeof buf - 1, f);
            fclose(f);
            buf[n] = 0;
            is_vista = path_is_vista_nro(buf);
        }
    }
    romfsUnmount("fwd");
    return s_own_vista_forwarder = is_vista;
}

int switch32_takeover_start(void) {
    if (!envIsNso())
        return 0; // native 32-bit NRO: never uses an exefs.nsp takeover override
    const uint64_t tid = own_program_id();
    if (!tid || exefs_is_forwarder_tid(tid))
        return 0; // a HOME menu icon (Vista's own, or a game's shortcut)
    if (remove(VISTA_TAKEOVER_RESTART) == 0) {
        s_takeover = 1;
        atexit(takeover_at_exit);
        switch32_boot_note("takeover: Vista is running over %016llX (started from the Homebrew Menu)", (unsigned long long)tid);
        return 0;
    }
    // Not a restart of Vista's: the player started the game from the HOME menu.
    takeover_leave(tid, "the game was started from the HOME menu, so it starts instead of Vista");
    return 1;
}

Result switch32_restart_program(void) {
    if (!envIsNso()) {
        const uint64_t tid = own_program_id();
        const uint32_t prog_idx = (uint32_t)(tid & 0xFFFu);
        // Launched inside Sphaira's multi-program forwarder (program index 1..8):
        // hbl32 reads "<nro>\n<argv>\n" from the user channel, so re-executing our
        // own program index restarts cleanly into Vista with the same Xenosphere layout.
        if (exefs_is_forwarder_tid(tid) && prog_idx >= 1 && prog_idx <= 8) {
            char nro[FS_MAX_PATH + 16];
            if (switch32_vista_nro(nro, sizeof nro) == 0) {
                const char *sd_path = nro;
                if (!strncasecmp(sd_path, "sdmc:", 5))
                    sd_path += 5;
                char payload[FS_MAX_PATH * 2 + 8];
                const int len = snprintf(payload, sizeof payload, "%s\n%s\n", sd_path, sd_path);
                if (len > 0 && (size_t)len < sizeof payload) {
                    const Result rc = appletExecuteProgram((s32)prog_idx, payload, (size_t)len);
                    if (R_SUCCEEDED(rc)) {
                        for (;;)
                            svcSleepThread(86400000000000ULL);
                    }
                    switch32_boot_note("restart: appletExecuteProgram(%u) failed (0x%X)", prog_idx, rc);
                    return rc;
                }
            }
            return MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
        }
        if (!is_own_vista_forwarder()) {
            // Launched as a native 32-bit NRO via Title Override or Sphaira one-shot
            // exefs.nsp override: appletRestartProgram would restart the overridden
            // game or Sphaira instead of Vista.
            return MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
        }
    }
    if (s_takeover && vista_takeover_mark_restart() != 0)
        switch32_boot_note("takeover: could not write %s (the restart may start the game)", VISTA_TAKEOVER_RESTART);
    const Result rc = appletRestartProgram(NULL, 0);
    /* appletRestartProgram returns on success too (the system ends this process
       a moment later): wait for it so callers do not undo markers or fall through. */
    if (R_SUCCEEDED(rc)) {
        for (;;)
            svcSleepThread(86400000000000ULL);
    }
    if (s_takeover)
        remove(VISTA_TAKEOVER_RESTART);
    return rc;
}

int switch32_shortcut_title(char *out, size_t cap) {
    char nro[FS_MAX_PATH + 8], args[2048];
    out[0] = 0;
    if (shortcut_cfg(own_program_id(), nro, sizeof nro, args, sizeof args) != 0)
        return -1;
    const char *r = strstr(args, " -r ");
    if (!r)
        return -1;
    r += 4;
    size_t n = 0;
    while (r[n] && n + 1 < cap && (isalnum((unsigned char)r[n]) || r[n] == '_' || r[n] == '-'))
        n++;
    memcpy(out, r, n);
    out[n] = 0;
    return n ? 0 : -1;
}

// sm's session, when it is gone: every service is opened through it, so the
// GPU's open fails with an invalid handle (0xE401) without it.
static void gpu_sm_check(Result rc) {
    if (rc != KERNELRESULT(InvalidHandle) && serviceIsActive(smGetServiceSession()))
        return;
    if (serviceIsActive(smGetServiceSession())) {
        static int noted;
        if (!noted++)
            switch32_boot_note("gpu: invalid handle, but sm is connected");
        return;
    }
    Result sm = smInitialize();
    for (int i = 0; R_FAILED(sm) && i < 50; i++) {
        svcSleepThread(20000000ULL);
        sm = smInitialize();
    }
    switch32_boot_note("gpu: sm was not connected: reconnected (0x%X)", sm);
}

int switch32_gpu_open(void) {
    Result rc = 0;
    gpu_sm_check(0);
    for (int attempt = 1; attempt <= 50; attempt++) {
        rc = nvInitialize();
        if (R_SUCCEEDED(rc)) {
            if (attempt > 1)
                switch32_boot_note("gpu: nvdrv open after %d tries", attempt);
            return 0;
        }
        if (attempt == 1 || attempt % 10 == 0)
            switch32_boot_note("gpu: nvdrv not open yet (0x%X), try %d", rc, attempt);
        if (rc == KERNELRESULT(InvalidHandle))
            gpu_sm_check(rc);
        svcSleepThread(100000000ULL);
    }
    switch32_boot_note("gpu: nvdrv did not open in 5 s (0x%X)", rc);
    return -1;
}

int switch32_install_core_for(uint64_t tid) {
    (void)tid;
    // Native 32-bit vista.nro: 32-bit vita32fw shortcuts load vista.nro directly
    // with zero exefs.nsp overrides.
    return 0;
}

static int icon_nro(char *out, size_t cap) {
    out[0] = 0;
    // A home screen shortcut: its .cfg names the NRO (its program has no romfs).
    char cfg_nro[FS_MAX_PATH + 8], cfg_args[2048];
    if (shortcut_cfg(own_program_id(), cfg_nro, sizeof cfg_nro, cfg_args, sizeof cfg_args) == 0) {
        const char *p = cfg_nro;
        while (*p == ' ' || *p == '"')
            p++;
        if (!strncasecmp(p, "sdmc:", 5))
            p += 5;
        snprintf(out, cap, "sdmc:%s", p);
        return out[0] && strcmp(out, "sdmc:") != 0 ? 0 : -1;
    }
    const Result rc = romfsMountFromCurrentProcess("fwd");
    if (R_FAILED(rc)) {
        switch32_boot_note("update: cannot read this icon's romfs (0x%X)", rc);
        return -1;
    }
    FILE *f = fopen("fwd:/nextNroPath", "rb");
    if (f) {
        char buf[FS_MAX_PATH + 8] = { 0 };
        size_t n = fread(buf, 1, sizeof buf - 1, f);
        fclose(f);
        buf[n] = 0;
        const char *p = buf;
        while (*p == ' ' || *p == '"')
            p++;
        if (!strncasecmp(p, "sdmc:", 5))
            p += 5;
        snprintf(out, cap, "sdmc:%s", p);
        n = strlen(out);
        while (n && (out[n - 1] == '"' || out[n - 1] == ' ' || out[n - 1] == '\n' || out[n - 1] == '\r'))
            out[--n] = 0;
    } else {
        switch32_boot_note("update: this icon's romfs has no nextNroPath");
    }
    romfsUnmount("fwd");
    return out[0] && strcmp(out, "sdmc:") != 0 ? 0 : -1;
}

// 1: this core is an older or newer build than the icon's NRO carries, and the
// override was removed, so a restart runs the launcher. 0: nothing to do.
// Every decision goes to boot.log.
int switch32_update_from_nro(void) {
    if (!envIsNso())
        return 0; // native 32-bit NRO runs directly from SD; no exefs.nsp to sync
    u64 tid = 0;
    if (R_FAILED(svcGetInfo(&tid, InfoType_ProgramId, CUR_PROCESS_HANDLE, 0)) || (tid >> 56) != 0x05) {
        switch32_boot_note("update: not started from a forwarder icon (%016llX)", (unsigned long long)tid);
        return 0; // only a forwarder icon's override is ours
    }
    char override_path[96], nro[FS_MAX_PATH + 16];
    snprintf(override_path, sizeof override_path, "sdmc:/atmosphere/contents/%016llX/exefs.nsp", (unsigned long long)tid);
    if (icon_nro(nro, sizeof nro) != 0)
        return 0;

    uint8_t mine[NSO_HEADER_SIZE], theirs[NSO_HEADER_SIZE];
    FILE *f = fopen(override_path, "rb");
    const int have_mine = f && pfs0_main_header(f, 0, mine) == 0;
    if (f)
        fclose(f);
    long off = 0;
    f = fopen(nro, "rb");
    const int nro_open = f != NULL;
    const int have_theirs = f && nro_romfs_offset(f, SWITCH32_NSP_NAME, &off) == 0 && pfs0_main_header(f, off, theirs) == 0;
    if (f)
        fclose(f);
    if (have_mine) // the NSO's module id: the linker's build id
        switch32_boot_note("core build %02x%02x%02x%02x", mine[0x40], mine[0x41], mine[0x42], mine[0x43]);
    if (!have_mine || !have_theirs) {
        switch32_boot_note("update: cannot compare: installed %s %s, icon NRO %s %s", override_path,
            have_mine ? "read" : "unreadable", nro, have_theirs ? "read" : nro_open ? "has no core" : "missing");
        return 0;
    }
    if (memcmp(mine, theirs, sizeof mine) == 0) {
        switch32_boot_note("update: up to date with %s", nro);
        unlink(SWITCH32_MARKER);
        return 0;
    }

    // Already tried to install this very build and still running another: do
    // not loop. The marker holds the build's NSO header.
    uint8_t attempted[NSO_HEADER_SIZE];
    f = fopen(SWITCH32_MARKER, "rb");
    if (f) {
        const int same = fread(attempted, 1, sizeof attempted, f) == sizeof attempted
            && memcmp(attempted, theirs, sizeof attempted) == 0;
        fclose(f);
        if (same) {
            switch32_boot_note("update: %s has another build, but installing it did not take before (delete %s to retry)",
                nro, SWITCH32_MARKER);
            return 0;
        }
    }
    if (unlink(override_path) != 0) {
        switch32_boot_note("update: %s has another build, but %s could not be removed (errno %d)", nro, override_path, errno);
        return 0;
    }
    f = fopen(SWITCH32_MARKER, "wb");
    if (f) {
        fwrite(theirs, 1, sizeof theirs, f);
        fclose(f);
    }
    switch32_boot_note("update: %s has another build: removed %s, restarting into the launcher", nro, override_path);
    // A game the home screen was starting when this start began stays unstarted: the
    // new build opens on the home screen (a start that hung would otherwise go
    // straight back into its game after the update).
    remove(VITA3K_SWITCH_SD_DIR ".launch_request");
    return 1;
}

// ---------------------------------------------------------------------------
// Vista's own updates (switch_update.cpp): which NRO this Vista came from, and
// installing a new one from here, as its launcher would.

// Where the launcher notes the NRO it ran from (launcher/source/main.c).
#define SWITCH32_LAUNCHER_NRO VISTA_DIR "/.launcher_nro"

static int file_exists(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

void switch32_set_nro_path(const char *path) {
    s_nro_path[0] = 0;
    if (!path || !path[0])
        return;
    const char *p = path;
    while (*p == ' ' || *p == '"')
        p++;
    if (!strncasecmp(p, "sdmc:", 5))
        p += 5;
    if (*p != '/')
        return;
    snprintf(s_nro_path, sizeof s_nro_path, "sdmc:%s", p);
    size_t n = strlen(s_nro_path);
    while (n && (s_nro_path[n - 1] == '"' || s_nro_path[n - 1] == ' ' || s_nro_path[n - 1] == '\n' || s_nro_path[n - 1] == '\r'))
        s_nro_path[--n] = 0;
    // Cache forwarder classification at startup so watchdog teardown never touches RomFS.
    if (!envIsNso())
        (void)is_own_vista_forwarder();
}

int switch32_vista_nro(char *out, size_t cap) {
    if (s_nro_path[0] && file_exists(s_nro_path)) {
        snprintf(out, cap, "%s", s_nro_path);
        return 0;
    }
    const uint64_t tid = own_program_id();
    if (exefs_is_forwarder_tid(tid) && icon_nro(out, cap) == 0 && file_exists(out))
        return 0;
    FILE *f = fopen(SWITCH32_LAUNCHER_NRO, "rb");
    if (f) {
        char buf[FS_MAX_PATH + 8] = { 0 };
        const size_t n = fread(buf, 1, sizeof buf - 1, f);
        fclose(f);
        buf[n] = 0;
        size_t len = strlen(buf);
        while (len && (buf[len - 1] == '\n' || buf[len - 1] == '\r' || buf[len - 1] == ' '))
            buf[--len] = 0;
        const char *p = buf;
        if (!strncasecmp(p, "sdmc:", 5))
            p += 5;
        if (*p == '/') {
            snprintf(out, cap, "sdmc:%s", p);
            if (file_exists(out))
                return 0;
        }
    }
    static const char *const usual[] = { VISTA_DIR "/vista.nro", "sdmc:/switch/vista.nro" };
    for (size_t i = 0; i < sizeof usual / sizeof usual[0]; i++)
        if (file_exists(usual[i])) {
            snprintf(out, cap, "%s", usual[i]);
            return 0;
        }
    snprintf(out, cap, "%s", usual[0]);
    return -1;
}

int switch32_core_build(char *out, size_t cap) {
    if (!envIsNso()) {
        char nro[FS_MAX_PATH + 16];
        if (switch32_vista_nro(nro, sizeof nro) == 0) {
            uint8_t hdr[0x80];
            FILE *f = fopen(nro, "rb");
            const int ok = f && fread(hdr, 1, sizeof hdr, f) == sizeof hdr && !memcmp(hdr + 0x10, "NRO0", 4);
            if (f)
                fclose(f);
            if (ok) {
                snprintf(out, cap, "%02x%02x%02x%02x", hdr[0x40], hdr[0x41], hdr[0x42], hdr[0x43]);
                return 0;
            }
        }
        if (cap)
            out[0] = 0;
        return -1;
    }
    char path[96];
    vista_takeover_override_path(own_program_id(), path, sizeof path);
    uint8_t header[NSO_HEADER_SIZE];
    FILE *f = fopen(path, "rb");
    const int ok = f && pfs0_main_header(f, 0, header) == 0;
    if (f)
        fclose(f);
    if (!ok) {
        if (cap)
            out[0] = 0;
        return -1;
    }
    snprintf(out, cap, "%02x%02x%02x%02x", header[0x40], header[0x41], header[0x42], header[0x43]);
    return 0;
}

// Where the romfs of the NRO in f starts. 0 on success.
static int nro_romfs_base(FILE *f, long *base) {
    uint8_t h[0x20], aset[0x38];
    if (fseek(f, 0, SEEK_SET) || fread(h, 1, sizeof h, f) != sizeof h || memcmp(h + 0x10, "NRO0", 4))
        return -1;
    const uint32_t nro_size = rd32(h + 0x18);
    if (fseek(f, (long)nro_size, SEEK_SET) || fread(aset, 1, sizeof aset, f) != sizeof aset || memcmp(aset, "ASET", 4))
        return -1;
    if (!rd64(aset + 0x30))
        return -1;
    *base = (long)nro_size + (long)rd64(aset + 0x28);
    return 0;
}

static uint8_t *read_whole(const char *path, size_t *len) {
    *len = 0;
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    const long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *b = n > 0 ? malloc((size_t)n) : NULL;
    if (b && fread(b, 1, (size_t)n, f) != (size_t)n) {
        free(b);
        b = NULL;
    }
    fclose(f);
    if (b)
        *len = (size_t)n;
    return b;
}

int switch32_install_from_nro(const char *nro, void (*progress)(void *user, int done, int total), void *user, char *why, size_t why_cap) {
    if (why_cap)
        why[0] = 0;
    long base = 0;
    FILE *f = fopen(nro, "rb");
    uint8_t first[4] = { 0 };
    const int has_branch = f && fread(first, 1, sizeof first, f) == sizeof first;
    const int found = has_branch && nro_romfs_base(f, &base) == 0;
    if (f)
        fclose(f);
    if (!envIsNso()) {
        // Native 32-bit vista.nro: the NRO already carries its own RomFS and runs
        // directly without an exefs.nsp override, so replacing the NRO finishes the update.
        if (!found || first[3] != 0xEA) {
            snprintf(why, why_cap, "%s is not a native 32-bit Vista NRO", nro);
            return -1;
        }
        if (progress)
            progress(user, 1, 1);
        switch32_boot_note("update: native 32-bit %s verified", nro);
        return 0;
    }
    const uint64_t tid = own_program_id();
    if (!tid || !found) {
        snprintf(why, why_cap, "%s is not a Vista NRO", nro);
        return -1;
    }
    Result rc = romfsMountFromFsdev(nro, (u64)base, "vupd");
    if (R_FAILED(rc)) {
        snprintf(why, why_cap, "%s could not be opened (0x%X)", nro, rc);
        return -1;
    }
    size_t nsp_len = 0, core_len = 0;
    uint8_t *nsp = read_whole("vupd:/" SWITCH32_NSP_NAME, &nsp_len), *core = NULL;
    int ok = nsp && exefs_build_override(nsp, nsp_len, tid, &core, &core_len) == 0;
    free(nsp);
    if (!ok)
        snprintf(why, why_cap, "%s carries no core", nro);

    // The assets as the launcher brings them up to date: a copy cut short is finished
    // by the launcher's next run.
    const int touched = ok;
    if (ok)
        ok = vista_assets_install("vupd:/assets", VISTA_DIR "/assets", progress, user, why, why_cap) == 0;
    romfsUnmount("vupd");

    // Then the core, as this program's ExeFS override.
    char dir[96], path[128];
    snprintf(dir, sizeof dir, "sdmc:/atmosphere/contents/%016llX", (unsigned long long)tid);
    vista_takeover_override_path(tid, path, sizeof path);
    if (ok) {
        mkdir("sdmc:/atmosphere", 0777);
        mkdir("sdmc:/atmosphere/contents", 0777);
        mkdir(dir, 0777);
        char part[160];
        snprintf(part, sizeof part, "%s.part", path);
        FILE *o = fopen(part, "wb");
        ok = o && fwrite(core, 1, core_len, o) == core_len;
        if (o && fclose(o) != 0)
            ok = 0;
        if (ok) {
            remove(path);
            ok = rename(part, path) == 0;
        }
        if (!ok) {
            remove(part);
            snprintf(why, why_cap, "%s could not be written (errno %d)", path, errno);
        }
    }
    free(core);
    if (!ok && touched && exefs_is_forwarder_tid(tid)) {
        // From an icon: without its override the icon runs the launcher, which
        // copies the NRO's assets and core again at the next start.
        remove(path);
    }
    switch32_boot_note("update: installing %s %s%s%s", nro, ok ? "done" : "failed: ", ok ? "" : why, "");
    return ok ? 0 : -1;
}
