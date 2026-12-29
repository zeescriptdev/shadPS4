// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include "common/types.h"

namespace DbgWatchdog {

enum class Slot : u32 {
    Gpu,
    Present,
    Flip,
    Count,
};

struct SlotState {
    std::atomic<const char*> stage{nullptr};
    std::atomic<s64> time_ns{0};
};

extern std::array<SlotState, static_cast<size_t>(Slot::Count)> g_slots;

inline void Mark(Slot slot, const char* stage) {
    auto& state = g_slots[static_cast<size_t>(slot)];
    state.stage.store(stage, std::memory_order_relaxed);
    state.time_ns.store(std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now().time_since_epoch())
                            .count(),
                        std::memory_order_relaxed);
}

void Start();

} // namespace DbgWatchdog
