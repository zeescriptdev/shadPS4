// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <thread>
#include <fmt/format.h>
#include "common/dbg_watchdog.h"
#include "common/logging/log.h"

namespace DbgWatchdog {

std::array<SlotState, static_cast<size_t>(Slot::Count)> g_slots{};

namespace {

constexpr s64 STALL_NS = 5'000'000'000;
constexpr s64 REPEAT_NS = 10'000'000'000;
constexpr const char* SLOT_NAMES[] = {"gpu", "present", "flip"};

s64 NowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

void Emit(const std::string& text) {
    LOG_CRITICAL(Render_Vulkan, "{}", text);
    Common::Log::Flush();
    std::fprintf(stderr, "%s\n", text.c_str());
    std::fflush(stderr);
}

std::string BuildBlock(s64 now, s64 stall_ns) {
    std::string text = fmt::format("DBG WATCHDOG: no flip for {:.1f} s", stall_ns / 1e9);
    for (size_t i = 0; i < g_slots.size(); ++i) {
        const char* stage = g_slots[i].stage.load(std::memory_order_relaxed);
        const s64 time_ns = g_slots[i].time_ns.load(std::memory_order_relaxed);
        if (!stage) {
            text += fmt::format("\n  {}: never marked", SLOT_NAMES[i]);
            continue;
        }
        text += fmt::format("\n  {}: last={} age_ms={}", SLOT_NAMES[i], stage,
                            (now - time_ns) / 1'000'000);
    }
    return text;
}

void Run() {
    bool stalled = false;
    s64 last_report = 0;
    s64 stall_start = 0;
    for (;;) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
        const s64 flip_ns = g_slots[static_cast<size_t>(Slot::Flip)].time_ns.load(
            std::memory_order_relaxed);
        if (flip_ns == 0) {
            continue;
        }
        const s64 now = NowNs();
        const s64 age = now - flip_ns;
        if (age > STALL_NS) {
            if (!stalled) {
                stalled = true;
                stall_start = flip_ns;
                last_report = 0;
            }
            if (last_report == 0 || now - last_report >= REPEAT_NS) {
                last_report = now;
                Emit(BuildBlock(now, age));
            }
        } else if (stalled) {
            stalled = false;
            Emit(fmt::format("DBG WATCHDOG: recovered after {:.1f} s without flip",
                             (flip_ns - stall_start) / 1e9));
        }
    }
}

} // namespace

void Start() {
    static const bool enabled = [] {
        const char* v = std::getenv("SHADPS4_DBG_WATCHDOG");
        return !(v && std::string_view(v) == "0");
    }();
    if (!enabled) {
        return;
    }
    std::thread(Run).detach();
}

} // namespace DbgWatchdog
