// Vita3K emulator project
// Copyright (C) 2026 Vita3K team

#include <util/switch_power.h>

#ifdef __SWITCH__

#include <util/log.h>

#include <switch.h>
#ifdef BIT
#undef BIT
#endif
#ifdef BITL
#undef BITL
#endif

#include <atomic>
#include <mutex>

namespace {
// How long after the game's last tick the screen may dim again.
constexpr uint64_t HOLD_NS = 60ull * 1000 * 1000 * 1000;

std::mutex power_mutex;
std::atomic<uint64_t> last_tick{ 0 };
std::atomic<bool> holding{ false }; // for the game
int awake_count = 0; // SwitchStayAwake objects
bool playing = false; // what the system was told

// With the mutex held.
void tell_system() {
    const bool on = holding || awake_count > 0;
    if (playing == on)
        return;
    playing = on;
    if (const Result rc = appletSetMediaPlaybackState(on); R_FAILED(rc))
        LOG_WARN("Power: media playback state {} failed (0x{:x})", on ? "on" : "off", rc);
    else
        LOG_INFO("Power: {}", !on ? "the screen may dim again" : holding ? "the game keeps the screen on (sceKernelPowerTick)" : "the console stays awake");
}

void set_holding(bool on) {
    const std::lock_guard<std::mutex> guard(power_mutex);
    holding = on;
    tell_system();
}

void count_awake(int change) {
    const std::lock_guard<std::mutex> guard(power_mutex);
    awake_count += change;
    tell_system();
}
} // namespace

SwitchStayAwake::SwitchStayAwake() {
    count_awake(1);
}

SwitchStayAwake::~SwitchStayAwake() {
    count_awake(-1);
}

void switch_power_tick() {
    last_tick = armGetSystemTick();
    if (!holding.load())
        set_holding(true);
}

void switch_power_update() {
    if (holding.load() && armTicksToNs(armGetSystemTick() - last_tick.load()) > HOLD_NS)
        set_holding(false);
}

void switch_power_release() {
    set_holding(false);
}

#else

void switch_power_tick() {}
void switch_power_update() {}
void switch_power_release() {}
SwitchStayAwake::SwitchStayAwake() {}
SwitchStayAwake::~SwitchStayAwake() {}

#endif
