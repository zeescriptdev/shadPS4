// SPDX-FileCopyrightText: Copyright 2025 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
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

} // namespace DbgProf
