// SPDX-FileCopyrightText: Copyright 2025 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <fmt/format.h>
#include <utility>
#include "common/logging/log.h"
#include "common/types.h"

namespace DbgProf {

enum Cat : u32 {
    Draw,
    Dispatch,
    BindResources,
    BindBuffers,
    ObtainBufferBig,
    ObtainBufferStream,
    ObtainBufferOther,
    MarkGpuDirty,
    SyncMemory,
    PrepareTextures,
    TableHit,
    TableRebuild,
    BindTextures,
    PipeBindRes,
    GetPipeline,
    DrawCall,
    DispatchCall,
    BeginRendering,
    PrepareRenderState,
    DynamicState,
    VertexIndexBind,
    SchedBeginRendering,
    Flush,
    Wait,
    VoWait,
    ResetBindings,
    StreamWait,
    FaultWait,
    Finish,
    MappedCalc,
    FlatbufCopy,
    BufAccessed,
    InvalidateFromGpu,
    TableTouch,
    FinishDownloadImages,
    FinishBufferRead,
    FinishTexA,
    FinishTexB,
    ReadPacked,
    ReadDescriptor,
    ReadGuestFault,
    RegNew,
    RegRecreate,
    RegMerge,
    RegExpand,
    RegStencil,
    UnregGc,
    ReadMemInval,
    ReadMemOther,
    ScanMiss,
    ScanHit,
    TblResolve,
    TblWrite,
    DlReal,
    DlBytesKB,
    HashImg,
    HashKB,
    ScanImgs,
    Count,
};

inline constexpr std::array<const char*, Count> Names = {
    "Draw",          "Dispatch",    "BindResources", "BindBuffers",  "ObtainBig",
    "ObtainStream",  "ObtainOther", "MarkGpuDirty",  "SyncMemory",   "PrepareTextures",
    "TableHit",      "TableRebuild", "BindTextures", "PipeBindRes",  "GetPipeline",
    "DrawCall",      "DispatchCall", "BeginRendering", "PrepRenderState", "DynState",
    "VtxIdxBind",    "SchedBeginRend", "Flush",      "Wait",         "VoWait",
    "ResetBindings", "StreamWait", "FaultWait", "Finish", "MappedCalc", "FlatbufCopy",
    "BufAccessed", "InvalidateFromGpu", "TableTouch",
    "FinDlImages", "FinBufRead", "FinTexA", "FinTexB",
    "ReadPacked", "ReadDescr", "ReadGuestFault",
    "RegNew", "RegRecreate", "RegMerge", "RegExpand", "RegStencil", "UnregGc",
    "ReadMemInval", "ReadMemOther", "ScanMiss", "ScanHit", "TblResolve", "TblWrite", "DlReal", "DlBytesKB(as_ms)", "HashImg", "HashKB(as_ms)", "ScanImgs",
};

struct Counters {
    std::array<std::atomic<u64>, Count> ns{};
    std::array<std::atomic<u64>, Count> calls{};
};

inline Counters& Get() {
    static Counters counters;
    return counters;
}

inline bool Enabled() {
    static const bool enabled = [] {
        const char* v = std::getenv("SHADPS4_DBG_FPS");
        return v && std::atoi(v) >= 2;
    }();
    return enabled;
}

inline u64 Now() {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now().time_since_epoch())
                                .count());
}

class Scope {
public:
    explicit Scope(Cat cat_) : cat{cat_}, start{Enabled() ? Now() : 0} {}
    ~Scope() {
        if (start) {
            Get().ns[cat].fetch_add(Now() - start, std::memory_order_relaxed);
            Get().calls[cat].fetch_add(1, std::memory_order_relaxed);
        }
    }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;

private:
    Cat cat;
    u64 start;
};

inline void Count1(Cat cat) {
    if (Enabled()) {
        Get().calls[cat].fetch_add(1, std::memory_order_relaxed);
    }
}

namespace HashLog {

struct Entry {
    u64 size_kb{};
    u32 w{};
    u32 h{};
    u32 fmt{};
    u32 usage{};
    u32 flags{};
    u32 hashes{};
    u32 refreshes{};
    u32 maybe_same{};
    u32 maybe_path{};
    std::array<u32, 8> flag_combo{};
    std::array<u32, 4> caller{};
};

inline bool Enabled() {
    static const bool enabled = [] {
        const char* v = std::getenv("SHADPS4_DBG_HASHLOG");
        return v && std::atoi(v) >= 1;
    }();
    return enabled;
}

struct State {
    std::mutex mutex;
    std::map<std::pair<u64, u64>, Entry> entries;
    u64 total_kb{};
    u64 last_print{};
};

inline State& Get() {
    static State state;
    return state;
}

inline bool CheckEnabled() {
    static const bool enabled = [] {
        const char* v = std::getenv("SHADPS4_DBG_HASHCHECK");
        return v && std::atoi(v) >= 1;
    }();
    return enabled;
}

struct CheckState {
    std::atomic<u64> checks{};
    std::atomic<u64> mismatches{};
    std::atomic<u64> last_print{};
    std::atomic<u32> lines{};
};

inline CheckState& Check() {
    static CheckState state;
    return state;
}

}

namespace FrameLog {

inline bool Enabled() {
    static const bool enabled = [] {
        const char* v = std::getenv("SHADPS4_DBG_FRAMELOG");
        return v && std::atoi(v) >= 1;
    }();
    return enabled;
}

struct Set {
    std::atomic<u64> draws{}, idraws{}, idx{}, disp{}, skip_nullpipe{}, skip_filter{},
        skip_notready{}, zpass{}, dhash{}, ihash{};
    std::mutex mutex;
    std::unordered_set<u64> addrs;
    std::atomic<u64> n{};
};

inline std::array<Set, 2>& Sets() {
    static std::array<Set, 2> sets;
    return sets;
}

inline u64 Mix(u64 h, u64 v) {
    h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
    h *= 0xff51afd7ed558ccdULL;
    return h ^ (h >> 32);
}

inline void Draw(u64 count, u64 instances, u64 index_addr) {
    if (!Enabled()) {
        return;
    }
    for (auto& s : Sets()) {
        s.draws.fetch_add(1, std::memory_order_relaxed);
        s.idx.fetch_add(count, std::memory_order_relaxed);
        u64 h = s.dhash.load(std::memory_order_relaxed);
        h = Mix(Mix(Mix(h, count), instances), index_addr);
        s.dhash.store(h, std::memory_order_relaxed);
    }
}

inline void Shaders(const size_t* hashes, size_t n) {
    if (!Enabled()) {
        return;
    }
    for (auto& s : Sets()) {
        u64 h = s.dhash.load(std::memory_order_relaxed);
        for (size_t i = 0; i < n; ++i) {
            h = Mix(h, hashes[i]);
        }
        s.dhash.store(h, std::memory_order_relaxed);
    }
}

inline void IDraw(u64 addr, u64 offset, u64 stride, u64 max_count) {
    if (!Enabled()) {
        return;
    }
    for (auto& s : Sets()) {
        s.idraws.fetch_add(1, std::memory_order_relaxed);
        u64 h = s.ihash.load(std::memory_order_relaxed);
        h = Mix(Mix(Mix(Mix(h, addr), offset), stride), max_count);
        s.ihash.store(h, std::memory_order_relaxed);
    }
}

inline void Dispatch() {
    if (Enabled()) {
        for (auto& s : Sets()) {
            s.disp.fetch_add(1, std::memory_order_relaxed);
        }
    }
}

inline void SkipNullPipe() {
    if (Enabled()) {
        for (auto& s : Sets()) {
            s.skip_nullpipe.fetch_add(1, std::memory_order_relaxed);
        }
    }
}

inline void SkipFilter() {
    if (Enabled()) {
        for (auto& s : Sets()) {
            s.skip_filter.fetch_add(1, std::memory_order_relaxed);
        }
    }
}

inline void SkipNotReady() {
    if (Enabled()) {
        for (auto& s : Sets()) {
            s.skip_notready.fetch_add(1, std::memory_order_relaxed);
        }
    }
}

inline void Zpass(u64 addr) {
    if (!Enabled()) {
        return;
    }
    for (auto& s : Sets()) {
        s.zpass.fetch_add(1, std::memory_order_relaxed);
        std::scoped_lock lock{s.mutex};
        if (s.addrs.size() < 4096) {
            s.addrs.insert(addr);
        }
    }
}

template <typename Log>
inline void Emit(size_t which, const char* tag, Log&& log) {
    if (!Enabled()) {
        return;
    }
    auto& s = Sets()[which];
    u64 naddrs;
    {
        std::scoped_lock lock{s.mutex};
        naddrs = s.addrs.size();
        s.addrs.clear();
    }
    const u64 n = s.n.fetch_add(1);
    log(tag, n, s.draws.exchange(0), s.idraws.exchange(0), s.idx.exchange(0), s.disp.exchange(0),
        s.skip_nullpipe.exchange(0), s.skip_filter.exchange(0), s.skip_notready.exchange(0),
        s.zpass.exchange(0), naddrs, s.dhash.exchange(0), s.ihash.exchange(0));
}

}

namespace BufTrace {

inline bool Enabled() {
    static const bool enabled = [] {
        const char* v = std::getenv("SHADPS4_DBG_BUFTRACE");
        return v && std::atoi(v) >= 1;
    }();
    return enabled;
}

inline bool X1Enabled() {
    static const bool enabled = [] {
        const char* v = std::getenv("SHADPS4_DBG_SKIP_UP_OVER_GPU");
        return v && std::atoi(v) >= 1;
    }();
    return enabled;
}

inline bool Track() {
    return Enabled() || X1Enabled();
}

struct Counters {
    std::atomic<u64> x1_skipped{}, x1_bytes{}, ia_stream{}, ia_cache{}, ia_gpumod{}, ia_chash{}, ia_inst{}, ia_zero{},
        up_over_gpu{}, up_over_gpu_nodl{}, up_over_gpu_bytes{}, gpu_marks{}, cpu_faults_on_gpu{},
        downloads{};
};

struct Entry {
    u64 size;
    u64 frame;
    bool downloaded;
};

struct State {
    Counters c;
    std::atomic<u64> frame{};
    std::atomic<u32> detail_logged{};
    std::mutex mutex;
    std::unordered_map<u64, Entry> recent;
};

inline State& Get() {
    static State state;
    return state;
}

inline void MarkGpu(u64 addr, u64 size) {
    if (!Track()) {
        return;
    }
    auto& s = Get();
    s.c.gpu_marks.fetch_add(1, std::memory_order_relaxed);
    const u64 f = s.frame.load(std::memory_order_relaxed);
    std::scoped_lock lock{s.mutex};
    auto it = s.recent.find(addr);
    if (it != s.recent.end()) {
        it->second.size = std::max(it->second.size, size);
        it->second.frame = f;
        it->second.downloaded = false;
    } else if (s.recent.size() < 4096) {
        s.recent.emplace(addr, Entry{size, f, false});
    }
}

inline void Downloaded(u64 addr, u64 size) {
    if (!Track()) {
        return;
    }
    auto& s = Get();
    s.c.downloads.fetch_add(1, std::memory_order_relaxed);
    std::scoped_lock lock{s.mutex};
    for (auto& [a, e] : s.recent) {
        if (a < addr + size && addr < a + e.size) {
            e.downloaded = true;
        }
    }
}

inline void CpuFault(u64 addr, u64 size) {
    if (!Enabled()) {
        return;
    }
    auto& s = Get();
    const u64 lo = addr & ~u64{0xFFF};
    const u64 hi = (addr + size + 0xFFF) & ~u64{0xFFF};
    const u64 f = s.frame.load(std::memory_order_relaxed);
    std::scoped_lock lock{s.mutex};
    for (const auto& [a, e] : s.recent) {
        if (e.frame + 1 >= f && a < hi && lo < a + e.size) {
            s.c.cpu_faults_on_gpu.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
}

template <typename Func>
inline void X1Clip(u64 addr, u64 size, Func&& keep) {
    auto& s = Get();
    const u64 f = s.frame.load(std::memory_order_relaxed);
    std::vector<std::pair<u64, u64>> cuts;
    {
        std::scoped_lock lock{s.mutex};
        for (const auto& [a, e] : s.recent) {
            if (e.frame + 1 >= f && a < addr + size && addr < a + e.size) {
                cuts.emplace_back(std::max(a, addr), std::min(a + e.size, addr + size));
            }
        }
    }
    std::sort(cuts.begin(), cuts.end());
    u64 pos = addr;
    u64 skipped = 0;
    for (const auto& [lo, hi] : cuts) {
        if (hi <= pos) {
            continue;
        }
        if (lo > pos) {
            keep(pos, lo - pos);
        }
        skipped += hi - std::max(lo, pos);
        pos = hi;
    }
    if (pos < addr + size) {
        keep(pos, addr + size - pos);
    }
    if (skipped) {
        s.c.x1_skipped.fetch_add(1, std::memory_order_relaxed);
        s.c.x1_bytes.fetch_add(skipped, std::memory_order_relaxed);
    }
}

inline void Upload(u64 up_addr, u64 up_size, u64 req_addr, u64 req_size) {
    if (!Enabled()) {
        return;
    }
    auto& s = Get();
    const u64 f = s.frame.load(std::memory_order_relaxed);
    std::scoped_lock lock{s.mutex};
    for (const auto& [a, e] : s.recent) {
        if (e.frame + 1 >= f && a < up_addr + up_size && up_addr < a + e.size) {
            s.c.up_over_gpu.fetch_add(1, std::memory_order_relaxed);
            if (!e.downloaded) {
                s.c.up_over_gpu_nodl.fetch_add(1, std::memory_order_relaxed);
            }
            const u64 lo = std::max(a, up_addr);
            const u64 hi = std::min(a + e.size, up_addr + up_size);
            s.c.up_over_gpu_bytes.fetch_add(hi - lo, std::memory_order_relaxed);
            if (s.detail_logged.fetch_add(1) < 40) {
                const bool real = a < req_addr + req_size && req_addr < a + e.size;
                LOG_WARNING(Render_Vulkan,
                           "DBG upgpu up={:#x}+{:#x} req={:#x}+{:#x} gpu={:#x}+{:#x} gframe_age={} "
                           "downloaded={} overlap_bytes={} gpu_range_hits_request={}",
                           up_addr, up_size, req_addr, req_size, a, e.size, f - e.frame,
                           e.downloaded, hi - lo, real);
            }
            return;
        }
    }
}

inline void IndirectArgs(const u8* data, u64 bytes, u64 record, bool indexed, bool stream,
                         bool gpumod) {
    if (!Enabled()) {
        return;
    }
    auto& c = Get().c;
    (stream ? c.ia_stream : c.ia_cache).fetch_add(1, std::memory_order_relaxed);
    if (gpumod) {
        c.ia_gpumod.fetch_add(1, std::memory_order_relaxed);
    }
    u64 h = c.ia_chash.load(std::memory_order_relaxed);
    u64 inst = 0, zero = 0;
    for (u64 off = 0; off + 8 <= bytes; off += 8) {
        u64 w;
        std::memcpy(&w, data + off, 8);
        h = FrameLog::Mix(h, w);
    }
    for (u64 off = 0; off + record <= bytes; off += record) {
        u32 first, instances;
        std::memcpy(&first, data + off, 4);
        std::memcpy(&instances, data + off + 4, 4);
        inst += instances;
        zero += (first == 0 || instances == 0);
    }
    (void)indexed;
    c.ia_chash.store(h, std::memory_order_relaxed);
    c.ia_inst.fetch_add(inst, std::memory_order_relaxed);
    c.ia_zero.fetch_add(zero, std::memory_order_relaxed);
}

inline std::string EndFrame() {
    if (!Track()) {
        return {};
    }
    auto& s = Get();
    const u64 f = s.frame.fetch_add(1, std::memory_order_relaxed) + 1;
    {
        std::scoped_lock lock{s.mutex};
        for (auto it = s.recent.begin(); it != s.recent.end();) {
            it = (it->second.frame + 1 < f) ? s.recent.erase(it) : std::next(it);
        }
    }
    auto& c = s.c;
    const auto x = [](std::atomic<u64>& a) { return a.exchange(0, std::memory_order_relaxed); };
    return fmt::format(" ia_stream={} ia_cache={} ia_gpumod={} ia_chash={:016x} ia_inst={} "
                       "ia_zero={} up_over_gpu={} up_over_gpu_nodl={} up_over_gpu_bytes={} "
                       "gpu_marks={} cpu_faults_on_gpu={} downloads={} x1_skipped={} x1_bytes={}",
                       x(c.ia_stream), x(c.ia_cache), x(c.ia_gpumod), x(c.ia_chash), x(c.ia_inst),
                       x(c.ia_zero), x(c.up_over_gpu), x(c.up_over_gpu_nodl),
                       x(c.up_over_gpu_bytes), x(c.gpu_marks), x(c.cpu_faults_on_gpu),
                       x(c.downloads), x(c.x1_skipped), x(c.x1_bytes));
}

}

} // namespace DbgProf
