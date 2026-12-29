// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include "common/types.h"

namespace VideoCore::MemStats {

inline std::atomic<u64> arenas_live{0};
inline std::atomic<u64> arena_bytes_live{0};
inline std::atomic<u64> arenas_created{0};
inline std::atomic<u64> arena_bytes_created{0};
inline std::atomic<u64> arenas_released{0};
inline std::atomic<u64> arena_merges{0};
inline std::atomic<u64> arena_merge_copy_bytes{0};
inline std::atomic<u64> retired_write_copies{0};
inline std::atomic<u64> resident_bytes{0};
inline std::atomic<u64> fixed_bytes{0};
inline std::atomic<u64> image_bytes{0};
inline std::atomic<u64> image_count{0};
inline std::atomic<u64> gc_trigger{0};
inline std::atomic<u64> gc_pressure{0};
inline std::atomic<u64> gc_critical{0};
inline std::atomic<u64> gc_seen_usage{0};
inline std::atomic<bool> gc_image_mode{true};
inline std::atomic<u64> gc_device_usage{0};
inline std::atomic<u64> gc_freed{0};
inline std::atomic<u64> gc_downloads{0};
inline std::atomic<u64> system_available_bytes{0};

}
