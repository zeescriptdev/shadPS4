// SPDX-FileCopyrightText: Copyright 2025 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <map>
#include <mutex>
#include <utility>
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

} // namespace DbgProf
