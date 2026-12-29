#pragma once

#include <array>
#include <atomic>
#include <string>
#include <fmt/format.h>
#include "common/types.h"

namespace Vulkan::Breadcrumb {

inline constexpr u32 NumEntries = 16;

struct Entry {
    std::atomic<u64> first{};
    std::atomic<u64> second{};
};

struct Trail {
    std::array<Entry, NumEntries> entries{};
    std::atomic<u32> count{};

    void Record(u64 first, u64 second) {
        const u32 index = count.load(std::memory_order_relaxed);
        const Entry& last = entries[(index + NumEntries - 1) % NumEntries];
        if (index != 0 && last.first.load(std::memory_order_relaxed) == first &&
            last.second.load(std::memory_order_relaxed) == second) {
            return;
        }
        entries[index % NumEntries].first.store(first, std::memory_order_relaxed);
        entries[index % NumEntries].second.store(second, std::memory_order_relaxed);
        count.store(index + 1, std::memory_order_release);
    }

    std::string Describe() const {
        std::string text;
        const u32 total = count.load(std::memory_order_acquire);
        const u32 available = total < NumEntries ? total : NumEntries;
        for (u32 i = 0; i < available; ++i) {
            const Entry& entry = entries[(total - 1 - i) % NumEntries];
            const u64 second = entry.second.load(std::memory_order_relaxed);
            text += fmt::format(" {:#x}", entry.first.load(std::memory_order_relaxed));
            if (second != 0) {
                text += fmt::format("/{:#x}", second);
            }
        }
        return text.empty() ? std::string{" none"} : text;
    }
};

inline Trail compute;
inline Trail graphics;

inline std::string Describe() {
    return fmt::format("last recorded, newest first: cs{}; vs/fs{}", compute.Describe(),
                       graphics.Describe());
}

}
