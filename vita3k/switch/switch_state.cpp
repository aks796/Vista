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

#include "switch_state.h"

#include <config/state.h>
#include <cpu/state.h>
#include <io/state.h>
#include <kernel/state.h>
#include <kernel/thread/thread_state.h>
#include <nids/functions.h>
#include <renderer/functions.h>
#include <util/horizon_big_heap.h>
#include <util/switch_thread.h>
#include <util/time.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <malloc.h>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

// Not <switch.h>: kernel/state.h declares guest Mutex/Semaphore types that
// collide with libnx's.
#include <switch/types.h>
#include <switch/result.h>
#include <switch/arm/counter.h>
extern "C" {
#include <switch/kernel/svc.h>
#include <switch/services/clkrst.h>
// switch32.ld: where this program's code starts and ends.
extern char __code_start[];
extern char __rodata_start[];
}

uint64_t switch_guest_clock() {
    return util::steady_time_us();
}

void switch_advance_guest_process_start(EmuEnvState &emuenv, uint64_t delta) {
    emuenv.kernel.process_start += delta;
}

SwitchSessionState &switch_session_state() {
    static SwitchSessionState state;
    return state;
}

EmuEnvState *get_emuenv() {
    return switch_session_state().emuenv.get();
}

app::AppSessionController *get_app_session_controller() {
    return switch_session_state().app_session_controller.get();
}

Root &get_root_paths() {
    return switch_session_state().root_paths;
}

namespace {
constexpr uint64_t PREEMPT_QUANTUM_NS = 2'000'000; // 2 ms, close to a Vita slice
// A yield only reaches threads of equal or higher priority; a spin that outlasts
// this many quanta gives its core up instead, which is the only way a lower
// priority thread it may be waiting on ever runs.
constexpr unsigned PREEMPT_RELEASE_AFTER = 24; // ~48 ms of unbroken translated code
std::thread preemption_thread;
std::atomic<bool> preemption_running{ false };

#ifndef VITA3K_NATIVE_CPU
void preemption_watchdog(EmuEnvState &emuenv) {
    // Above every core-3 tenant: it must run precisely when the app cores are
    // saturated, which is the only time it does anything.
    switch_pin_to_helper_core("preemption watchdog", 42);

    struct Watched {
        uint64_t ticks = 0;
        unsigned quanta = 0;
    };
    std::unordered_map<SceUID, Watched> seen;
    std::vector<std::pair<SceUID, ThreadStateRef>> threads;
    uint64_t next_refresh = 0;

    while (preemption_running.load(std::memory_order_relaxed)) {
        svcSleepThread(PREEMPT_QUANTUM_NS);
        if (emuenv.kernel.is_threads_paused())
            continue;

        // The thread list changes far more slowly than the quantum, and the kernel
        // lock guards every create, lookup and exit.
        const uint64_t now = armGetSystemTick();
        if (now >= next_refresh) {
            next_refresh = now + armGetSystemTickFreq() / 2;
            threads.clear();
            const std::lock_guard<std::mutex> lock(emuenv.kernel.mutex);
            for (const auto &entry : emuenv.kernel.threads)
                threads.push_back(entry);
        }

        for (const auto &[id, thread] : threads) {
            if (!thread || !thread->cpu)
                continue;
            Watched &watched = seen[id];
            // A thread parked in host code inside an import looks identical to a
            // spinning one, so only translated code qualifies. A thread the
            // kernel has asked to suspend looks identical too - status run, no
            // imports - until it reaches the boundary where it parks.
            if (!thread->can_preempt()) {
                watched.quanta = 0;
                continue;
            }
            const uint64_t ticks = thread->cpu->import_serial.load(std::memory_order_relaxed);
            const bool stayed_in_jit = watched.ticks == ticks;
            watched.ticks = ticks;
            if (!stayed_in_jit) {
                watched.quanta = 0;
                continue;
            }
            watched.quanta++;
            thread->cpu->preempt(watched.quanta >= PREEMPT_RELEASE_AFTER);
        }
    }
}
#else
// Native guest threads cannot be preempted from outside, so the watchdog has
// nothing to do; its thread logs a performance line instead: the game's frame
// rate, how busy each core was and which threads used the time.
constexpr uint64_t PERF_REPORT_SECONDS = 5;
constexpr uint32_t PERF_CORES = 3;
constexpr size_t PERF_THREADS_LISTED = 8;
constexpr size_t PERF_IMPORTS_LISTED = 12;

// Sampling profiles of the render thread and of the busiest other thread (when
// it used at least a tenth of a core), taking turns: every 2 ms one is paused,
// its registers read and resumed, so samples in a wait show what a thread waits
// on, not only where it computes. The log
// lists the hottest pcs and the return addresses found on its stack, as
// offsets into this program (arm-none-eabi-addr2line -e build32/bin/Vita3K.elf)
// or as guest addresses (g:). Nothing may allocate or lock while the thread is
// paused: it may hold the heap lock.
constexpr uint64_t PROFILE_INTERVAL_NS = 2'000'000;
constexpr uint64_t PROFILE_MIN_PERCENT = 10;
constexpr size_t PROFILE_MAX_SAMPLES = 4096;
constexpr size_t PROFILE_CALLERS = 6;
constexpr size_t PROFILE_STACK_BYTES = 768;
constexpr size_t PROFILE_LISTED = 16;

// svcGetThreadContext3's output: the kernel writes this 64-bit layout for
// every thread (libnx32's ThreadContext places pc 8 bytes early).
struct KernelThreadContext {
    u64 r[29];
    u64 fp, lr, sp, pc;
    u32 pstate, padding;
    u8 v[512];
    u32 fpcr, fpsr;
    u64 tpidr;
};
static_assert(sizeof(KernelThreadContext) == 0x320);

struct ProfileSample {
    uint32_t pc;
    uint32_t lr;
    uint32_t callers[PROFILE_CALLERS];
};

struct Profile {
    Handle handle = INVALID_HANDLE;
    std::string name;
    size_t count = 0;
    size_t failed = 0;
    ProfileSample samples[PROFILE_MAX_SAMPLES];
};

uintptr_t program_start() {
    return reinterpret_cast<uintptr_t>(__code_start);
}

uintptr_t program_end() {
    return reinterpret_cast<uintptr_t>(__rodata_start);
}

void profile_sample(Profile &profile) {
    if (profile.handle == INVALID_HANDLE || profile.count >= PROFILE_MAX_SAMPLES)
        return;
    if (R_FAILED(svcSetThreadActivity(profile.handle, ThreadActivity_Paused))) {
        profile.failed++;
        return;
    }
    KernelThreadContext ctx;
    ProfileSample &sample = profile.samples[profile.count];
    sample = {};
    bool ok = R_SUCCEEDED(svcGetThreadContext3(reinterpret_cast<ThreadContext *>(&ctx), profile.handle));
    if (ok) {
        sample.pc = static_cast<uint32_t>(ctx.pc);
        sample.lr = static_cast<uint32_t>(ctx.r[14]);
        // Words on its stack that point into this program: return addresses,
        // mostly (and some stale ones).
        const uint32_t sp = static_cast<uint32_t>(ctx.r[13]);
        MemoryInfo info = {};
        u32 page_info = 0;
        if (sp && R_SUCCEEDED(svcQueryMemory(&info, &page_info, sp)) && (info.perm & Perm_R)) {
            const uint64_t mapped_end = info.addr + info.size;
            const uint32_t end = static_cast<uint32_t>(std::min<uint64_t>(sp + PROFILE_STACK_BYTES, mapped_end));
            size_t found = 0;
            for (uint32_t at = sp & ~3u; at + 4 <= end && found < PROFILE_CALLERS; at += 4) {
                const uint32_t word = *reinterpret_cast<const volatile uint32_t *>(static_cast<uintptr_t>(at)) & ~1u;
                if (word > program_start() + 4 && word < program_end())
                    sample.callers[found++] = word;
            }
        }
    }
    svcSetThreadActivity(profile.handle, ThreadActivity_Runnable);
    if (ok)
        profile.count++;
    else
        profile.failed++;
}

std::string profile_address(uint32_t address) {
    if (address >= program_start() && address < program_end())
        return fmt::format("0x{:X}", address - program_start());
    return fmt::format("g:0x{:X}", address);
}

std::string profile_top(std::vector<uint32_t> &addresses, size_t total) {
    std::sort(addresses.begin(), addresses.end());
    std::vector<std::pair<size_t, uint32_t>> counts;
    for (size_t i = 0; i < addresses.size();) {
        size_t j = i;
        while (j < addresses.size() && addresses[j] == addresses[i])
            j++;
        counts.emplace_back(j - i, addresses[i]);
        i = j;
    }
    std::sort(counts.begin(), counts.end(), [](const auto &a, const auto &b) { return a.first > b.first; });
    std::string out;
    for (size_t i = 0; i < counts.size() && i < PROFILE_LISTED; i++) {
        if (!out.empty())
            out += " ";
        out += fmt::format("{}={}%", profile_address(counts[i].second), (counts[i].first * 100 + total / 2) / total);
    }
    return out;
}

void profile_report(const Profile &profile) {
    if (profile.handle == INVALID_HANDLE)
        return;
    if (!profile.count) {
        LOG_INFO("profile '{}': no samples ({} failed)", profile.name, profile.failed);
        return;
    }
    std::vector<uint32_t> pcs, lrs, callers;
    for (size_t i = 0; i < profile.count; i++) {
        const ProfileSample &sample = profile.samples[i];
        pcs.push_back(sample.pc & ~1u);
        lrs.push_back(sample.lr & ~1u);
        // Each distinct caller once per sample: the share of samples it is on
        // the stack for.
        for (size_t c = 0; c < PROFILE_CALLERS && sample.callers[c]; c++) {
            bool seen = false;
            for (size_t d = 0; d < c; d++)
                seen |= sample.callers[d] == sample.callers[c];
            if (!seen)
                callers.push_back(sample.callers[c]);
        }
    }
    LOG_INFO("profile '{}' ({} samples, base 0x{:X}): pc {}", profile.name, profile.count, program_start(),
        profile_top(pcs, profile.count));
    LOG_INFO("profile '{}': lr {}", profile.name, profile_top(lrs, profile.count));
    LOG_INFO("profile '{}': stack {}", profile.name, profile_top(callers, profile.count));
    // Every program address sampled at least twice, as address:count (hex,
    // relative to the program like the lines above), for a breakdown by
    // function offline when no single address stands out. pcs is sorted.
    std::string all;
    for (size_t i = 0; i < pcs.size();) {
        size_t j = i;
        while (j < pcs.size() && pcs[j] == pcs[i])
            j++;
        if (j - i >= 2 && pcs[i] >= program_start() && pcs[i] < program_end())
            all += fmt::format(" {:x}:{}", pcs[i] - program_start(), j - i);
        i = j;
    }
    LOG_INFO("profile '{}': all pcs{}", profile.name, all);
}

// When a game has made no frames for a while (a hang, or a very long load):
// every guest thread, its state and the call it is inside, and for one on the
// CPU where it is, with the code around a place in the game it spins at.
void hang_report(EmuEnvState &emuenv, uint32_t seconds) {
    struct GuestThread {
        std::string name;
        SceUID id;
        ThreadStatus status;
        int priority;
        SceInt32 affinity;
        uint32_t nid;
    };
    // The threads are read outside the kernel's lock: a thread's state takes its own.
    std::vector<ThreadStateRef> refs;
    {
        const std::lock_guard<std::mutex> lock(emuenv.kernel.mutex);
        for (const auto &[id, thread] : emuenv.kernel.threads)
            if (thread)
                refs.push_back(thread);
    }
    std::vector<GuestThread> threads;
    for (const ThreadStateRef &thread : refs)
        threads.push_back({ thread->name, thread->id, thread->get_status(), thread->get_priority(),
            thread->init_affinity_mask, thread->current_import_nid.load(std::memory_order_relaxed) });
    const auto status_name = [](ThreadStatus status) {
        switch (status) {
        case ThreadStatus::running: return "run";
        case ThreadStatus::ready: return "ready";
        case ThreadStatus::waiting: return "wait";
        case ThreadStatus::dormant: return "dormant";
        case ThreadStatus::deleted: return "deleted";
        case ThreadStatus::suspended: return "suspend";
        }
        return "?";
    };
    LOG_WARN("hang report: no frames for {} s, {} guest threads", seconds, threads.size());
    for (const GuestThread &thread : threads) {
        std::string where;
        uint32_t handle = 0;
        if (thread.status == ThreadStatus::running && switch_perf_find_thread(thread.name.c_str(), handle)
            && R_SUCCEEDED(svcSetThreadActivity(handle, ThreadActivity_Paused))) {
            KernelThreadContext ctx;
            if (R_SUCCEEDED(svcGetThreadContext3(reinterpret_cast<ThreadContext *>(&ctx), handle))) {
                const uint32_t pc = static_cast<uint32_t>(ctx.pc);
                const bool thumb = (ctx.pstate & 0x20) != 0;
                where = fmt::format(" at pc {} lr {}{} r0 {} r1 {} r2 {} r3 {}", profile_address(pc),
                    profile_address(static_cast<uint32_t>(ctx.r[14])), thumb ? " (Thumb)" : "",
                    log_hex(static_cast<uint32_t>(ctx.r[0])), log_hex(static_cast<uint32_t>(ctx.r[1])),
                    log_hex(static_cast<uint32_t>(ctx.r[2])), log_hex(static_cast<uint32_t>(ctx.r[3])));
                // In the game's code: the words around it, for a disassembler.
                MemoryInfo info = {};
                u32 page_info = 0;
                const uint32_t from = (pc & ~3u) - 32;
                if ((pc < program_start() || pc >= program_end())
                    && R_SUCCEEDED(svcQueryMemory(&info, &page_info, from)) && (info.perm & Perm_R)
                    && info.addr <= from && from + 64 <= info.addr + info.size) {
                    where += fmt::format(" | code from 0x{:X}:", from);
                    for (uint32_t at = from; at < from + 64; at += 4)
                        where += fmt::format(" {:08X}", *reinterpret_cast<const volatile uint32_t *>(static_cast<uintptr_t>(at)));
                }
            }
            svcSetThreadActivity(handle, ThreadActivity_Runnable);
        }
        LOG_WARN("  #{} \"{}\" {} prio {} affinity 0x{:X} in {}{}", thread.id, thread.name,
            status_name(thread.status), thread.priority, static_cast<uint32_t>(thread.affinity),
            thread.nid ? import_name(thread.nid) : "game code", where);
    }
}

// Idle ticks of the core this thread runs on, after moving it there.
bool core_idle_ticks(uint32_t core, uint64_t &ticks) {
    if (R_FAILED(svcSetThreadCoreMask(CUR_THREAD_HANDLE, static_cast<s32>(core), 1ull << core))
        || svcGetCurrentProcessorNumber() != core)
        return false;
    u64 idle = 0;
    if (R_FAILED(svcGetInfo(&idle, InfoType_IdleTickCount, INVALID_HANDLE, UINT64_MAX)))
        return false;
    ticks = idle;
    return true;
}

void perf_monitor(EmuEnvState &emuenv) {
    // Above the guest band and the render thread, so it reports even when
    // every core is saturated.
    svcSetThreadPriority(CUR_THREAD_HANDLE, 42);
    const uint64_t freq = armGetSystemTickFreq();
    uint64_t last_idle[PERF_CORES] = {};
    bool idle_known[PERF_CORES] = {};
    for (uint32_t core = 0; core < PERF_CORES; core++)
        idle_known[core] = core_idle_ticks(core, last_idle[core]);
    svcSetThreadCoreMask(CUR_THREAD_HANDLE, -1, (1ull << PERF_CORES) - 1);
    switch_perf_thread_report(0, 0, nullptr);
    uint64_t last_tick = armGetSystemTick();
    uint64_t last_imports = 0;
    // Large: they live on the heap, allocated before any thread is paused.
    auto render_profile = std::make_unique<Profile>();
    auto busiest_profile = std::make_unique<Profile>();
    bool sample_render = true;
    // The clocks the system runs us at, logged when they change (the GPU's
    // tells docked, 768 MHz, from handheld, 307-460).
    ClkrstSession clocks[3] = {};
    static constexpr PcvModuleId CLOCK_MODULES[3] = { PcvModuleId_CpuBus, PcvModuleId_GPU, PcvModuleId_EMC };
    bool clocks_open[3] = {};
    const bool clkrst_up = R_SUCCEEDED(clkrstInitialize());
    for (int i = 0; i < 3 && clkrst_up; i++)
        clocks_open[i] = R_SUCCEEDED(clkrstOpenSession(&clocks[i], CLOCK_MODULES[i], 3));
    u32 last_rates[3] = {};
    // Frame timelines (switch_trace): a ring of the last seconds records while the
    // game draws; a report window below the game's cap writes it out at once (the
    // slow stretch itself, up to 3 times, 30 s apart), and one at the cap once.
    uint32_t reports_with_frames = 0;
    uint32_t reports_without_frames = 0;
    bool trace_running = false, traced_fast = false;
    int traced_slow = 0;
    uint64_t last_slow_trace = 0;

    while (preemption_running.load(std::memory_order_relaxed)) {
        svcSleepThread(PROFILE_INTERVAL_NS);
        // Alternate between the two (or keep to whichever has a thread).
        Profile &next = (sample_render && render_profile->handle != INVALID_HANDLE) || busiest_profile->handle == INVALID_HANDLE
            ? *render_profile
            : *busiest_profile;
        profile_sample(next);
        sample_render = !sample_render;
        const uint64_t now = armGetSystemTick();
        if (now - last_tick < PERF_REPORT_SECONDS * freq)
            continue;
        const uint64_t window = now - last_tick;
        last_tick = now;

        std::string cores;
        uint64_t busy_total = 0;
        for (uint32_t core = 0; core < PERF_CORES; core++) {
            uint64_t idle = 0;
            const bool known = core_idle_ticks(core, idle);
            if (!cores.empty())
                cores += " ";
            if (known && idle_known[core]) {
                const uint64_t idle_used = std::min(window, idle - last_idle[core]);
                busy_total += window - idle_used;
                cores += fmt::format("{}%", ((window - idle_used) * 100 + window / 2) / window);
            } else {
                cores += "?";
            }
            last_idle[core] = idle;
            idle_known[core] = known;
        }
        svcSetThreadCoreMask(CUR_THREAD_HANDLE, -1, (1ull << PERF_CORES) - 1);

        uint64_t listed = 0;
        const std::string threads = switch_perf_thread_report(window, PERF_THREADS_LISTED, &listed);
        // Time on the cores that no registered thread accounts for (Mesa's GL
        // worker, libnx and SDL threads); can include this thread's own hops.
        const uint64_t unlisted = busy_total > listed ? busy_total - listed : 0;

        uint64_t imports = 0;
        {
            const std::lock_guard<std::mutex> lock(emuenv.kernel.mutex);
            for (const auto &[id, thread] : emuenv.kernel.threads)
                if (thread && thread->cpu)
                    imports += thread->cpu->import_serial.load(std::memory_order_relaxed);
        }
        const uint64_t imports_per_second = imports >= last_imports ? (imports - last_imports) * freq / window : 0;
        last_imports = imports;

        const uint64_t fast_imports_per_second = switch_perf_take_fast_imports() * freq / window;
        reports_with_frames = emuenv.fps > 0 ? reports_with_frames + 1 : 0;
        reports_without_frames = emuenv.fps > 0 ? 0 : reports_without_frames + 1;
        // After 20 s without frames, then once a minute.
        if (reports_without_frames == 4 || (reports_without_frames > 4 && reports_without_frames % 12 == 4))
            hang_report(emuenv, static_cast<uint32_t>(reports_without_frames * PERF_REPORT_SECONDS));
        // Frame timelines (trace-*.txt) only when asked for in config.yml (switch-frame-traces)
        if (emuenv.cfg.switch_frame_traces && !trace_running && reports_with_frames >= 1) {
            switch_trace_begin();
            trace_running = true;
        } else if (trace_running && reports_with_frames >= 4) {
            // Measured against the game's own cap (2 vblanks a frame: 30), and,
            // for a 60 fps game, not around 30 (its cutscenes, usually).
            const int cap = 60 / std::max(switch_display_vblanks, 1);
            const bool slow = emuenv.fps >= 10 && emuenv.fps <= cap - 4
                && (cap < 60 || emuenv.fps < 28 || emuenv.fps > 32);
            std::string trace_path;
            if (slow && traced_slow < 3 && (traced_slow == 0 || now - last_slow_trace >= 30 * freq)) {
                traced_slow++;
                last_slow_trace = now;
                trace_path = traced_slow == 1 ? fmt::format(VITA3K_SWITCH_SD_DIR "trace-{}-slow.txt", emuenv.io.title_id)
                                              : fmt::format(VITA3K_SWITCH_SD_DIR "trace-{}-slow-{}.txt", emuenv.io.title_id, traced_slow);
            } else if (!traced_fast && !slow && emuenv.fps >= cap - 1) {
                traced_fast = true;
                trace_path = fmt::format(VITA3K_SWITCH_SD_DIR "trace-{}-full-speed.txt", emuenv.io.title_id);
            }
            if (!trace_path.empty()) {
                if (switch_trace_end(trace_path.c_str(), trace_path.c_str()))
                    LOG_INFO("perf: wrote the last seconds' frame timeline to {} ({} fps in this window)", trace_path, emuenv.fps);
                switch_trace_begin();
            }
        }

#if defined(__SWITCH__) && defined(VITA3K_SWITCH32)
        const auto heap = horizon_heap::GetHeapUse();
        LOG_INFO("perf: {} fps ({} ms/frame) | cores busy {} | {}, unlisted {}% | {} imports/s ({} without leaving "
                 "the CPU) | heap in use {} MiB (small {} + big {}, free {} MiB, largest {} MiB)",
            emuenv.fps, emuenv.ms_per_frame, cores, threads, (unlisted * 100 + window / 2) / window,
            imports_per_second, fast_imports_per_second, (heap.small_used + heap.big_used) >> 20,
            heap.small_used >> 20, heap.big_used >> 20, heap.free >> 20, heap.largest >> 20);
#else
        const struct mallinfo heap = mallinfo();
        LOG_INFO("perf: {} fps ({} ms/frame) | cores busy {} | {}, unlisted {}% | {} imports/s ({} without leaving "
                 "the CPU) | heap in use {} MiB",
            emuenv.fps, emuenv.ms_per_frame, cores, threads, (unlisted * 100 + window / 2) / window,
            imports_per_second, fast_imports_per_second, static_cast<uint32_t>(heap.uordblks) >> 20);
#endif

        // The most frequent import calls, per guest thread.
        std::vector<SwitchImportCount> calls = switch_perf_take_import_counts();
        std::sort(calls.begin(), calls.end(), [](const auto &a, const auto &b) { return a.count > b.count; });
        std::string call_list;
        {
            const std::lock_guard<std::mutex> lock(emuenv.kernel.mutex);
            for (size_t i = 0; i < calls.size() && i < PERF_IMPORTS_LISTED; i++) {
                const auto thread = emuenv.kernel.threads.find(calls[i].thread_id);
                const std::string thread_name = thread != emuenv.kernel.threads.end() && thread->second
                    ? thread->second->name
                    : std::to_string(calls[i].thread_id);
                if (!call_list.empty())
                    call_list += ", ";
                call_list += fmt::format("{}({}) {}/s", import_name(calls[i].nid), thread_name,
                    static_cast<uint64_t>(calls[i].count) * freq / window);
            }
        }
        if (!call_list.empty())
            LOG_INFO("perf: imports {}", call_list);

        // The profiles of the window that just ended, then the next targets.
        for (Profile *profile : { render_profile.get(), busiest_profile.get() }) {
            profile_report(*profile);
            profile->handle = INVALID_HANDLE;
            profile->count = 0;
            profile->failed = 0;
        }
        uint32_t render = 0;
        if (switch_perf_find_thread("render thread", render)) {
            render_profile->handle = render;
            render_profile->name = "render thread";
        }
        uint32_t busiest = 0;
        std::string busiest_name;
        uint64_t busiest_ticks = 0;
        if (switch_perf_busiest_thread(busiest, busiest_name, busiest_ticks, render)
            && busiest_ticks * 100 >= window * PROFILE_MIN_PERCENT) {
            busiest_profile->handle = busiest;
            busiest_profile->name = std::move(busiest_name);
        }

        const renderer::PresentStats present = renderer::take_present_stats();
        const renderer::RingStats rings = renderer::take_ring_stats();
        {
            static constexpr const char *RING_NAMES[renderer::RING_KINDS] = { "vertex", "index", "uniform", "info", "other" };
            std::string ring_list;
            for (size_t i = 0; i < renderer::RING_KINDS; i++) {
                if (!rings.bytes[i] && !rings.wraps[i])
                    continue;
                if (!ring_list.empty())
                    ring_list += ", ";
                ring_list += fmt::format("{} {} MiB/s {} wraps {} ms waited", RING_NAMES[i],
                    rings.bytes[i] * freq / window >> 20, rings.wraps[i], rings.wait_us[i] / 1000);
            }
            if (!ring_list.empty())
                LOG_INFO("perf: rings {}", ring_list);
        }
        if (present.presents)
            LOG_INFO("perf: {} presents/s, GPU still on the previous frame at {}% of them, swap wait {} ms per "
                     "present (longest {} ms) | {} command lists/s, up to {} queued, submitters waited {} ms/s for room",
                static_cast<uint64_t>(present.presents) * freq / window, present.gpu_behind * 100 / present.presents,
                present.swap_wait_us / present.presents / 1000, present.longest_swap_us / 1000,
                static_cast<uint64_t>(present.command_lists) * freq / window, present.max_queued,
                present.submit_wait_us * freq / window / 1000);
        {
            u32 rates[3] = {};
            for (int i = 0; i < 3; i++)
                if (clocks_open[i] && R_FAILED(clkrstGetClockRate(&clocks[i], &rates[i])))
                    rates[i] = 0;
            if (std::memcmp(rates, last_rates, sizeof(rates)) != 0) {
                LOG_INFO("perf: clocks CPU {} MHz, GPU {} MHz, memory {} MHz", rates[0] / 1000000,
                    rates[1] / 1000000, rates[2] / 1000000);
                std::memcpy(last_rates, rates, sizeof(rates));
            }
        }
        if (present.buffer_hashed_hot_vertex_bytes || present.buffer_hashed_hot_other_bytes || present.buffer_protected_pages)
            LOG_INFO("perf: buffers: on pages rewritten every frame compared {} KiB/s of vertex data and {} KiB/s of "
                     "the rest; compared {} KiB/s while protecting {} pages/s",
                present.buffer_hashed_hot_vertex_bytes * freq / window >> 10,
                present.buffer_hashed_hot_other_bytes * freq / window >> 10,
                present.buffer_hashed_verify_bytes * freq / window >> 10,
                static_cast<uint64_t>(present.buffer_protected_pages) * freq / window);
        if (present.ordered_draws || present.textures_replaced)
            LOG_INFO("perf: {} draws/s split into one per primitive ({} primitives/s); {} textures/s replaced in the full texture cache",
                static_cast<uint64_t>(present.ordered_draws) * freq / window,
                present.ordered_primitives * freq / window,
                static_cast<uint64_t>(present.textures_replaced) * freq / window);
        if (present.gpu_block_bytes)
            LOG_INFO("perf: GPU memory: Vulkan holds {} MiB in blocks, {} MiB allocated, "
                     "of which {} MiB copies the guest memory mapped for the GPU",
                present.gpu_block_bytes >> 20, present.gpu_allocated_bytes >> 20, present.gpu_mapped_bytes >> 20);
        if (present.gpu_frames)
            LOG_INFO("perf: GPU {:.1f} ms busy per frame ({:.1f} ms from its first scene to its last) | render "
                     "thread waited {} ms/s for the GPU to finish a frame, {} ms/s for a swapchain image",
                static_cast<double>(present.gpu_busy_us) / present.gpu_frames / 1000.0,
                static_cast<double>(present.gpu_span_us) / present.gpu_frames / 1000.0,
                present.frame_wait_us * freq / window / 1000, present.acquire_wait_us * freq / window / 1000);
    }
    for (int i = 0; i < 3; i++)
        if (clocks_open[i])
            clkrstCloseSession(&clocks[i]);
    if (clkrst_up)
        clkrstExit();
}
#endif
} // namespace

void switch_start_preemption_watchdog(EmuEnvState &emuenv) {
#ifdef VITA3K_NATIVE_CPU
    // it only writes to the log, and the frame timelines
    if (!emuenv.cfg.file_logging)
        return;
#endif
    if (preemption_running.exchange(true))
        return;
#ifdef VITA3K_NATIVE_CPU
    preemption_thread = std::thread(perf_monitor, std::ref(emuenv));
#else
    preemption_thread = std::thread(preemption_watchdog, std::ref(emuenv));
#endif
}

void switch_stop_preemption_watchdog() {
    if (!preemption_running.exchange(false))
        return;
    if (preemption_thread.joinable())
        preemption_thread.join();
}

cheat::JitInvalidate switch_cheat_jit_invalidate(EmuEnvState &emuenv) {
    return [&emuenv](uint32_t address, size_t size) {
        emuenv.kernel.invalidate_jit_cache(address, size);
    };
}

void switch_set_threads_stuck(EmuEnvState &emuenv, void (*handler)(const std::string &names)) {
    if (handler)
        emuenv.kernel.threads_stuck = handler;
    else
        emuenv.kernel.threads_stuck = nullptr;
}
