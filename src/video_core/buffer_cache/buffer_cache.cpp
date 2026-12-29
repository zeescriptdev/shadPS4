// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/dbg_watchdog.h"
#include "video_core/renderer_vulkan/vk_breadcrumb.h"
#include "video_core/dbg_prof.h"
#include <algorithm>
#include <magic_enum/magic_enum.hpp>
#include <xxhash.h>

#include "common/alignment.h"
#include "core/debug_state.h"
#include "core/memory/kernel.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/buffer_cache/mem_stats.h"
#include "video_core/buffer_cache/memory_tracker.h"
#include "video_core/buffer_cache/region_definitions.h"
#include "video_core/renderer_vulkan/vk_graphics_pipeline.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/texture_cache/texture_cache.h"

#include <vk_mem_alloc.h>

namespace VideoCore {

static constexpr size_t GDS_BUFFER_SIZE = 64_KB;
static constexpr size_t NULL_INDEX_BUFFER_SIZE = 16;
static constexpr size_t STREAM_BUFFER_SIZE = 128_MB;
constexpr std::optional<u32> CmaskColorExpandedValue(u32 num_samples) {
    switch (num_samples) {
    case 1:
        return 0xFFFFFFFF;
    case 2:
        return 0xDDDDDDDD;
    case 4:
        return 0xEEEEEEEE;
    case 8:
        return 0xFFFFFFFF;
    default:
        return 0;
    }
}
static_assert(CmaskColorExpandedValue(1) == 0xFFFFFFFF);
static_assert(CmaskColorExpandedValue(2) == 0xDDDDDDDD);
static_assert(CmaskColorExpandedValue(4) == 0xEEEEEEEE);
static_assert(CmaskColorExpandedValue(8) == 0xFFFFFFFF);

static constexpr auto ARENA_USAGE =
    vk::BufferUsageFlagBits::eTransferSrc | vk::BufferUsageFlagBits::eTransferDst |
    vk::BufferUsageFlagBits::eUniformBuffer | vk::BufferUsageFlagBits::eStorageBuffer |
    vk::BufferUsageFlagBits::eIndexBuffer | vk::BufferUsageFlagBits::eVertexBuffer |
    vk::BufferUsageFlagBits::eIndirectBuffer | vk::BufferUsageFlagBits::eShaderDeviceAddress;

static u64 ReadArenaPageBits(u64 default_bits, u64 min_bits, u64 max_bits) {
    const char* env = std::getenv("SHADPS4_ARENA_PAGE_BITS");
    if (!env || env[0] == '\0') {
        return default_bits;
    }
    char* end = nullptr;
    const unsigned long long value = std::strtoull(env, &end, 10);
    if (end == env || *end != '\0' || value < min_bits || value > max_bits) {
        LOG_WARNING(Render, "ArenaPages: SHADPS4_ARENA_PAGE_BITS='{}' invalid (allowed {}..{}), "
                            "using {}",
                    env, min_bits, max_bits, default_bits);
        return default_bits;
    }
    return value;
}

std::optional<u32> FindMemoryType(const vk::PhysicalDeviceMemoryProperties& properties,
                                  vk::MemoryPropertyFlags wanted, u32 memory_type_bits) {
    for (u32 i = 0; i < properties.memoryTypeCount; ++i) {
        if (((memory_type_bits >> i) & 1) == 0) {
            continue;
        }
        const auto flags = properties.memoryTypes[i].propertyFlags;
        if ((flags & wanted) == wanted) {
            return i;
        }
    }
    return std::nullopt;
}

BufferCache::BufferCache(const Vulkan::Instance& instance_, Vulkan::Scheduler& scheduler_,
                         Vulkan::Runtime& runtime_, AmdGpu::Liverpool* liverpool_,
                         TextureCache& texture_cache_, PageManager& tracker)
    : instance{instance_}, scheduler{scheduler_}, runtime{runtime_},
      staging_pool{runtime_.GetStagingPool()}, liverpool{liverpool_},
      memory{Core::Memory::Instance()}, texture_cache{texture_cache_},
      memory_tracker{std::make_unique<MemoryTracker>(tracker)},
      stream_buffer{instance, scheduler, MemoryType::Stream, STREAM_BUFFER_SIZE},
      gds_buffer{instance, 0, GDS_BUFFER_SIZE, MemoryType::Stream, "GDS Buffer"},
      memory_semaphore{instance} {
    arena_page_bits = NoSparse() ? ReadArenaPageBits(DEFAULT_ARENA_PAGE_BITS, MIN_ARENA_PAGE_BITS,
                                                     MAX_ARENA_PAGE_BITS)
                                 : MAX_ARENA_PAGE_BITS;
    arena_page_size = u64{1} << arena_page_bits;
    num_arena_pages = u64{1} << (ADDRESS_SPACE_BITS - arena_page_bits);
    address_space.assign(num_arena_pages, nullptr);
    const vk::BufferCreateInfo probe_ci = {
        .flags =
            vk::BufferCreateFlagBits::eSparseBinding | vk::BufferCreateFlagBits::eSparseResidency,
        .size = u64{1} << MAX_ARENA_PAGE_BITS,
        .usage = SupportedUsage(instance, ARENA_USAGE),
        .sharingMode = vk::SharingMode::eExclusive,
    };
    const vk::DeviceBufferMemoryRequirements req_info = {
        .pCreateInfo = &probe_ci,
    };
    const auto device = instance.GetDevice();
    const auto reqs = device.getBufferMemoryRequirements(req_info).memoryRequirements;
    block_size = Common::AlignUp(std::max<u64>(reqs.alignment, MIN_BLOCK_SIZE), reqs.alignment);
    ASSERT_MSG(std::popcount(block_size) == 1, "Sparse block size {} is not a power of 2",
               block_size);
    block_shift = std::bit_width(block_size) - 1;
    if (arena_page_bits < block_shift) {
        LOG_WARNING(Render, "ArenaPages: page bits {} below block shift {}, using {}",
                    arena_page_bits, block_shift, MAX_ARENA_PAGE_BITS);
        arena_page_bits = MAX_ARENA_PAGE_BITS;
        arena_page_size = u64{1} << arena_page_bits;
        num_arena_pages = u64{1} << (ADDRESS_SPACE_BITS - arena_page_bits);
        address_space.assign(num_arena_pages, nullptr);
    }
    blocks_per_arena_page = arena_page_size / block_size;
    blocks_per_arena_page_shift = arena_page_bits - block_shift;
    LOG_WARNING(Render, "NoSparse: active={} block_size={} arena_page_bytes={}",
                NoSparse() ? 1 : 0, block_size, arena_page_size);
    LOG_WARNING(Render,
                "ArenaPages: page_bits={} page_mib={} pages={} merge={} release_old={} "
                "(SHADPS4_ARENA_PAGE_BITS, 32 = pre-gfx52 behaviour)",
                arena_page_bits, arena_page_size >> 20, num_arena_pages,
                NoSparse() ? "copy" : "sparse-rebind", NoSparse() ? 1 : 0);
    arena_memory_type_index =
        FindMemoryType(instance.GetMemoryProperties(), vk::MemoryPropertyFlagBits::eDeviceLocal,
                       reqs.memoryTypeBits)
            .value();

    const u64 bda_pagetable_size =
        (blocks_per_arena_page * num_arena_pages) * sizeof(vk::DeviceAddress);
    fault_manager = std::make_unique<FaultManager>(instance, scheduler, *this, block_shift,
                                                   blocks_per_arena_page * num_arena_pages);
    bda_pagetable_buffer = std::make_unique<Buffer>(
        instance, 0, bda_pagetable_size, MemoryType::DeviceLocal, "BDA Page Table Buffer");
    runtime.FillBuffer(bda_pagetable_buffer.get(), 0u, bda_pagetable_size, 0u);
    if (!instance.IsMaintenance6Supported()) {
        null_index_buffer = std::make_unique<Buffer>(instance, 0, NULL_INDEX_BUFFER_SIZE,
                                                     MemoryType::DeviceLocal, "Null Index Buffer");
        runtime.FillBuffer(null_index_buffer.get(), 0u, NULL_INDEX_BUFFER_SIZE, 0u);
    }
    MemStats::fixed_bytes.store(STREAM_BUFFER_SIZE + GDS_BUFFER_SIZE + bda_pagetable_size +
                                (blocks_per_arena_page * num_arena_pages) / 8);
}

BufferCache::~BufferCache() = default;

void BufferCache::TickFrame() {
    if (std::exchange(fault_process_pending, false)) {
        fault_manager->ProcessFaultBuffer();
    }
}

void BufferCache::InvalidateMemory(VAddr device_addr, u64 size, bool assume_locks) {
    DbgProf::BufTrace::CpuFault(device_addr, size);
    memory_tracker->InvalidateRegion(device_addr, size, [this, device_addr, size, assume_locks] {
        ReadMemory(device_addr, size, true, false, assume_locks);
    });
}

void BufferCache::UnmarkRegionAsGpuModified(VAddr device_addr, u64 size, bool is_write) {
    memory_tracker->UnmarkRegionAsGpuModified(device_addr, size, is_write);
    gpu_modified_ranges.Subtract(device_addr, size);
}

void BufferCache::ReadMemory(VAddr device_addr, u64 size, bool is_write, bool async,
                             bool assume_locks) {
    const auto flush_request = [this, device_addr, size, is_write, async, assume_locks] {
        DbgProf::Count1(is_write ? DbgProf::ReadMemInval : DbgProf::ReadMemOther);
        if (DbgProf::Enabled()) {
            static std::atomic<u32> logged{0};
            if (logged.fetch_add(1) < 60) {
                LOG_WARNING(Render_Vulkan,
                            "DBG readmem addr={:#x} size={:#x} write={} async={} locks={}",
                            device_addr, size, is_write, async, assume_locks);
            }
        }
        constexpr u64 WindowSize = 512_KB;
        const auto download_in = [&](const Buffer* arena, VAddr addr, u64 len) {
            const VAddr arena_end = arena->cpu_addr + arena->size_bytes;
            const VAddr window_start =
                std::max<VAddr>(Common::AlignDown(addr, WindowSize), arena->cpu_addr);
            const VAddr window_end = std::min<VAddr>(
                std::max<VAddr>(window_start + WindowSize, addr + len), arena_end);
            DownloadMemory(arena, window_start, window_end - window_start, async);
        };
        if (NoSparse()) {
            const VAddr end = device_addr + size;
            VAddr addr = device_addr;
            while (addr < end) {
                const Buffer* arena = address_space[addr >> arena_page_bits];
                if (!arena) {
                    addr = std::min<VAddr>((addr | (arena_page_size - 1)) + 1, end);
                    continue;
                }
                const VAddr chunk_end = std::min<VAddr>(end, arena->cpu_addr + arena->size_bytes);
                download_in(arena, addr, chunk_end - addr);
                addr = chunk_end;
            }
        } else {
            const u32 first_block = device_addr >> block_shift;
            const u32 last_block = (device_addr + size - 1) >> block_shift;
            download_in(GetArena(first_block, last_block), device_addr, size);
        }
        if (is_write) {
            memory_tracker->MarkRegionAsCpuModified(device_addr, size);
        }
    };
    if (assume_locks) {
        flush_request();
    } else {
        liverpool->SendCommand<true>(std::move(flush_request));
    }
}

void BufferCache::DownloadMemory(const Buffer* arena, VAddr device_addr, u64 size, bool async) {
    boost::container::small_vector<vk::BufferCopy, 1> copies;
    u64 total_size_bytes = 0;
    const VAddr arena_base = arena->cpu_addr;
    memory_tracker->ForEachDownloadRange<false>(device_addr, size, [&](u64 address, u64 size) {
        const auto add_download = [&](VAddr start, VAddr end) {
            const u64 new_offset = start - arena_base;
            const u64 new_size = end - start;
            copies.push_back(vk::BufferCopy{
                .srcOffset = new_offset,
                .dstOffset = total_size_bytes,
                .size = new_size,
            });
            // Align up to avoid cache conflicts
            constexpr u64 align = 64ULL;
            constexpr u64 mask = ~(align - 1ULL);
            total_size_bytes += (new_size + align - 1) & mask;
        };
        gpu_modified_ranges.ForEachInRange(address, size, add_download);
        gpu_modified_ranges.Subtract(address, size);
        DbgProf::BufTrace::Downloaded(address, size);
    });
    if (total_size_bytes == 0) {
        return;
    }
    if (DbgProf::Enabled()) {
        DbgProf::Count1(DbgProf::DlReal);
        DbgProf::Count1(DbgProf::DlBytesKB);
        DbgProf::Get().ns[DbgProf::DlBytesKB].fetch_add(total_size_bytes * 1000 / 1024,
                                                         std::memory_order_relaxed);
        static std::atomic<u32> dl_logged{0};
        if (dl_logged.fetch_add(1) % 64 == 0) {
            LOG_WARNING(Render_Vulkan, "DBG download addr={:#x} size={:#x} bytes={:#x} copies={}",
                        device_addr, size, total_size_bytes, copies.size());
        }
    }
    const auto download =
        staging_pool.Request(total_size_bytes, VideoCore::MemoryType::HostCached, 16, async);
    for (auto& copy : copies) {
        copy.dstOffset += download.offset;
    }
    runtime.CopyBuffer(arena, download.buffer, copies);

    const auto write_data = [this, arena_base, device_addr, size, download, async,
                             copies = std::move(copies)] {
        download.Invalidate();
        for (const auto& copy : copies) {
            auto* dst_addr = std::bit_cast<u8*>(arena_base + copy.srcOffset);
            memory->TryWriteBacking(dst_addr, download.mapped + (copy.dstOffset - download.offset),
                                    copy.size);
        }
        memory_tracker->UnmarkRegionAsGpuModified(device_addr, size, false);

        if (async) {
            staging_pool.FreeDeferred(download);
        }
    };

    if (async) {
        scheduler.DeferOperation(std::move(write_data));
    } else {
        DbgProf::Scope prof_fin{DbgProf::FinishBufferRead};
        DbgWatchdog::Mark(DbgWatchdog::Slot::Gpu, "readback:buf");
        scheduler.Finish();
        write_data();
    }
}

std::pair<const Buffer*, u64> BufferCache::ObtainBuffer(VAddr device_addr, u32 size,
                                                        ObtainBufferFlags flags) {
    DbgProf::Scope prof_obtain{size > STREAM_THRESHOLD ? DbgProf::ObtainBufferBig
                                                       : DbgProf::ObtainBufferOther};
    const bool is_written = True(flags & ObtainBufferFlags::IsWritten);
    const bool is_texel_buffer = True(flags & ObtainBufferFlags::IsTexelBuffer);
    const bool skip_stream_buffer = True(flags & ObtainBufferFlags::IgnoreStreamBuffer);
    // For read-only buffers use device local stream buffer to reduce renderpass breaks.
    if (!is_written && !skip_stream_buffer && size <= STREAM_THRESHOLD &&
        !IsRegionGpuModified(device_addr, size)) {
        DbgProf::Scope prof_stream{DbgProf::ObtainBufferStream};
        const auto [data, offset] = stream_buffer.Map(size, instance.UniformMinAlignment());
        memory->CopySparseMemory(device_addr, data, size);
        stream_buffer.Commit();
        return {&stream_buffer, offset};
    }
    const u64 first_block = device_addr >> block_shift;
    const u64 last_block = (device_addr + size - 1) >> block_shift;
    const auto* arena = GetArena(first_block, last_block);
    EnsureResident(arena, first_block, last_block);
    if (is_written) {
        DbgProf::Scope prof_dirty{DbgProf::MarkGpuDirty};
        texture_cache.MarkAsMaybeGpuDirty(device_addr, size);
    }
    {
        DbgProf::Scope prof_sync{DbgProf::SyncMemory};
        SynchronizeMemory(arena, device_addr, size, is_written, is_texel_buffer);
    }
    if (is_written) {
        gpu_modified_ranges.Add(device_addr, size);
        DbgProf::BufTrace::MarkGpu(device_addr, size);
    }
    return {arena, arena->Offset(device_addr)};
}

std::pair<const Buffer*, u64> BufferCache::ObtainBufferForImage(VAddr device_addr, u32 size) {
    if (IsRegionGpuModified(device_addr, size)) {
        return ObtainBuffer(device_addr, size);
    }
    const auto staging = staging_pool.Request(size, VideoCore::MemoryType::HostUncached,
                                              instance.StorageMinAlignment());
    memory->CopySparseMemory(device_addr, staging.mapped, staging.size);
    staging.Flush();
    return {staging.buffer, staging.offset};
}

bool BufferCache::IsRegionCpuModified(VAddr addr, size_t size) {
    return memory_tracker->IsRegionCpuModified(addr, size);
}

bool BufferCache::IsRegionGpuModified(VAddr addr, size_t size) {
    return memory_tracker->IsRegionGpuModified(addr, size);
}

void BufferCache::MarkRegionAsGpuModified(VAddr addr, size_t size) {
    texture_cache.MarkAsMaybeGpuDirty(addr, size);
    memory_tracker->MarkRegionAsGpuModified(addr, size);
    gpu_modified_ranges.Add(addr, size);
    DbgProf::BufTrace::MarkGpu(addr, size);
}

void BufferCache::ReadEdgeImagePages(const Image& image) {
    // May happen that after downloading the image and invalidating region,
    // that there were GPU modified ranges that are lost due to CPU reuploading.
    // This doesn't change tracker state and it is spected to call DownloadImageMemory after this.
    const VAddr image_addr = image.info.guest_address;
    const u64 image_size = image.info.guest_size;
    const VAddr image_end = image_addr + image_size;
    const VAddr page_start = PageManager::GetPageAddr(image_addr);
    const VAddr page_end = PageManager::GetNextPageAddr(image_end - 1);
    boost::container::small_vector<vk::BufferCopy, 2> copies;
    u64 total_size_bytes = 0;
    const auto [buffer, offset] = ObtainBuffer(page_start, page_end - page_start);
    const auto add_download = [&](VAddr start, VAddr end) {
        const u64 new_offset = start - buffer->CpuAddr();
        const u64 new_size = end - start;
        copies.push_back(vk::BufferCopy{
            .srcOffset = new_offset,
            .dstOffset = total_size_bytes,
            .size = new_size,
        });
        // Align up to avoid cache conflicts
        constexpr u64 align = 64ULL;
        constexpr u64 mask = ~(align - 1ULL);
        total_size_bytes += (new_size + align - 1) & mask;
    };
    gpu_modified_ranges.ForEachInRange(page_start, image_addr - page_start, add_download);
    gpu_modified_ranges.ForEachInRange(image_end, page_end - image_end, add_download);
    gpu_modified_ranges.Subtract(page_start, page_end - page_start);
    if (total_size_bytes == 0) {
        return;
    }
    const auto download =
        staging_pool.Request(total_size_bytes, VideoCore::MemoryType::HostCached, 16, true);
    for (auto& copy : copies) {
        // Modify copies to have the staging offset in mind
        copy.dstOffset += download.offset;
    }
    scheduler.EndRendering();
    runtime.CopyBuffer(buffer, download.buffer, copies);
    scheduler.DeferOperation(
        [this, base = buffer->CpuAddr(), download, copies = std::move(copies)]() {
            download.Invalidate();
            auto* memory = Core::Memory::Instance();
            for (const auto& copy : copies) {
                const VAddr copy_device_addr = base + copy.srcOffset;
                const u64 dst_offset = copy.dstOffset - download.offset;
                memory->TryWriteBacking(std::bit_cast<u8*>(copy_device_addr),
                                        download.mapped + dst_offset, copy.size);
            }
            staging_pool.FreeDeferred(download);
        });
}

void BufferCache::SynchronizeDmaBuffers() {
    fault_process_pending = true;
    constexpr u64 MaxChunk = u64{1} << 30;
    for (const auto& range : resident_ranges) {
        VAddr addr = range.start << block_shift;
        const VAddr end = range.end << block_shift;
        while (addr < end) {
            const Buffer* arena = address_space[addr >> arena_page_bits];
            if (!arena) {
                const VAddr next = (addr | (arena_page_size - 1)) + 1;
                LOG_WARNING(Render, "ArenaPages: resident range {:#x} has no arena, skipped",
                            addr);
                addr = std::min(next, end);
                continue;
            }
            const VAddr arena_end = arena->cpu_addr + arena->size_bytes;
            const VAddr chunk_end = std::min<VAddr>({end, arena_end, addr + MaxChunk});
            SynchronizeMemory(arena, addr, static_cast<u32>(chunk_end - addr), false, false);
            addr = chunk_end;
        }
    }
}

Buffer* BufferCache::CreateArena(VAddr cpu_addr, u64 size) {
    Buffer* arena = &arenas.emplace_back(instance, cpu_addr, size, MemoryType::Sparse);
    MemStats::arenas_live.fetch_add(1, std::memory_order_relaxed);
    MemStats::arena_bytes_live.fetch_add(size, std::memory_order_relaxed);
    MemStats::arenas_created.fetch_add(1, std::memory_order_relaxed);
    MemStats::arena_bytes_created.fetch_add(size, std::memory_order_relaxed);
    const u64 n = MemStats::arenas_created.load(std::memory_order_relaxed);
    if (n <= 64 || (n & (n - 1)) == 0) {
        LOG_WARNING(Render, "ArenaPages: new arena #{} addr={:#x} size_mib={} live={} live_mib={}",
                    n, cpu_addr, size >> 20, MemStats::arenas_live.load(),
                    MemStats::arena_bytes_live.load() >> 20);
    }
    return arena;
}

const Buffer* BufferCache::GetArena(u64 first_block, u64 last_block) {
    const u64 first_page = first_block >> blocks_per_arena_page_shift;
    const u64 last_page = last_block >> blocks_per_arena_page_shift;
    ASSERT_MSG(last_page < num_arena_pages && first_page <= last_page,
               "Buffer request outside the arena address space");

    Buffer* const first_arena = address_space[first_page];
    Buffer* const last_arena = address_space[last_page];
    if (first_arena && first_arena == last_arena) {
        return first_arena;
    }

    if (!NoSparse()) {
        ASSERT_MSG(last_page - first_page <= 1,
                   "Buffer request cannot span more than two VA arena pages");
        if (first_arena == last_arena) {
            const u64 base_block = Common::AlignDownPow2<u64>(first_block, blocks_per_arena_page);
            const u64 num_pages = last_page - first_page + 1;
            Buffer* new_arena = CreateArena(base_block << block_shift, num_pages << arena_page_bits);
            address_space[first_page] = new_arena;
            address_space[last_page] = new_arena;
            return new_arena;
        }
        LOG_WARNING(Render, "Migrating arena");
        const u64 first_addr =
            first_arena ? first_arena->cpu_addr : (first_page << arena_page_bits);
        const u64 first_size = first_arena ? first_arena->size_bytes : arena_page_size;
        const u64 last_size = last_arena ? last_arena->size_bytes : arena_page_size;
        const u64 base_block = first_addr >> block_shift;
        const u64 total_size = first_size + last_size;
        const u64 end_block = (first_addr + total_size) >> block_shift;
        Buffer* new_arena = CreateArena(first_addr, total_size);
        auto* bind = BindsForArena(new_arena);
        resident_ranges.ForEachInRange(base_block, end_block, [&](const Backing& backing) {
            const u64 start = std::max(base_block, backing.start);
            const u64 end = std::min(end_block, backing.end);
            bind->binds.push_back(vk::SparseMemoryBind{
                .resourceOffset = (start - base_block) << block_shift,
                .size = (end - start) << block_shift,
                .memory = backing.memory,
                .memoryOffset = (backing.offset + start - backing.start) << block_shift,
            });
        });
        u64 base_page = first_addr >> arena_page_bits;
        for (u64 page = 0; page < (first_size >> arena_page_bits); ++page) {
            address_space[base_page + page] = new_arena;
        }
        base_page = last_page;
        for (u64 page = 0; page < (last_size >> arena_page_bits); ++page) {
            address_space[base_page + page] = new_arena;
        }
        return new_arena;
    }

    u64 lo_page = first_page;
    u64 hi_page = last_page + 1;
    boost::container::small_vector<Buffer*, 4> old_arenas;
    for (u64 page = first_page; page <= last_page; ++page) {
        Buffer* arena = address_space[page];
        if (!arena || std::ranges::find(old_arenas, arena) != old_arenas.end()) {
            continue;
        }
        old_arenas.push_back(arena);
        lo_page = std::min<u64>(lo_page, arena->cpu_addr >> arena_page_bits);
        hi_page = std::max<u64>(hi_page, (arena->cpu_addr + arena->size_bytes) >> arena_page_bits);
    }

    Buffer* new_arena = CreateArena(lo_page << arena_page_bits, (hi_page - lo_page) << arena_page_bits);
    if (!old_arenas.empty()) {
        MigrateArenaContents(new_arena, old_arenas);
    }
    for (u64 page = lo_page; page < hi_page; ++page) {
        address_space[page] = new_arena;
    }
    for (Buffer* old_arena : old_arenas) {
        ReleaseArena(old_arena);
    }
    return new_arena;
}

void BufferCache::MigrateArenaContents(Buffer* new_arena, std::span<Buffer* const> old_arenas) {
    const u64 merge_index = MemStats::arena_merges.fetch_add(1, std::memory_order_relaxed) + 1;
    u64 copy_bytes = 0;
    for (const Buffer* old_arena : old_arenas) {
        copy_bytes += old_arena->size_bytes;
    }
    MemStats::arena_merge_copy_bytes.fetch_add(copy_bytes, std::memory_order_relaxed);
    if (merge_index <= 64 || (merge_index & (merge_index - 1)) == 0) {
        LOG_WARNING(Render,
                    "ArenaPages: merge #{} into addr={:#x} size_mib={} from {} arenas, "
                    "copy_mib={}",
                    merge_index, new_arena->cpu_addr, new_arena->size_bytes >> 20,
                    old_arenas.size(), copy_bytes >> 20);
    }

    scheduler.EndRendering();
    const auto cmdbuf = scheduler.CommandBuffer();
    const vk::MemoryBarrier2 pre_barrier = {
        .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
    };
    cmdbuf.pipelineBarrier2(vk::DependencyInfo{
        .memoryBarrierCount = 1u,
        .pMemoryBarriers = &pre_barrier,
    });
    for (const Buffer* old_arena : old_arenas) {
        const vk::BufferCopy copy = {
            .srcOffset = 0,
            .dstOffset = old_arena->cpu_addr - new_arena->cpu_addr,
            .size = old_arena->size_bytes,
        };
        cmdbuf.copyBuffer(old_arena->Handle(), new_arena->Handle(), copy);
    }

    if (instance.IsBufferDeviceAddressSupported()) {
        const u64 base_block = new_arena->cpu_addr >> block_shift;
        const u64 end_block = (new_arena->cpu_addr + new_arena->size_bytes) >> block_shift;
        u64 num_blocks = 0;
        resident_ranges.ForEachInRange(base_block, end_block, [&](const Backing& backing) {
            num_blocks += std::min(end_block, backing.end) - std::max(base_block, backing.start);
        });
        if (num_blocks != 0) {
            const auto staging = staging_pool.Request(num_blocks * sizeof(vk::DeviceAddress),
                                                      MemoryType::HostUncached);
            auto* bda_addrs = reinterpret_cast<vk::DeviceAddress*>(staging.mapped);
            boost::container::small_vector<vk::BufferCopy, 8> copies;
            u64 offset = staging.offset;
            const vk::DeviceAddress arena_bda = new_arena->BufferDeviceAddress();
            resident_ranges.ForEachInRange(base_block, end_block, [&](const Backing& backing) {
                const u64 start = std::max(base_block, backing.start);
                const u64 end = std::min(end_block, backing.end);
                for (u64 block = start; block < end; ++block) {
                    *(bda_addrs++) = arena_bda + ((block << block_shift) - new_arena->cpu_addr);
                }
                const u64 copy_size = (end - start) * sizeof(vk::DeviceAddress);
                copies.emplace_back(offset, start * sizeof(vk::DeviceAddress), copy_size);
                offset += copy_size;
            });
            staging.Flush();
            cmdbuf.copyBuffer(staging.buffer->Handle(), bda_pagetable_buffer->Handle(), copies);
        }
    }

    const vk::MemoryBarrier2 post_barrier = {
        .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
    };
    cmdbuf.pipelineBarrier2(vk::DependencyInfo{
        .memoryBarrierCount = 1u,
        .pMemoryBarriers = &post_barrier,
    });
}

void BufferCache::ReleaseArena(Buffer* arena) {
    retired_arenas.insert(arena);
    pending_release.push_back(arena);
    MemStats::arenas_live.fetch_sub(1, std::memory_order_relaxed);
    MemStats::arena_bytes_live.fetch_sub(arena->size_bytes, std::memory_order_relaxed);
}

void BufferCache::ResolveRetiredWrite(const Buffer* buffer, u64 offset, u64 size) {
    if (retired_arenas.empty() || !buffer || size == 0 || !retired_arenas.contains(buffer)) {
        return;
    }
    const VAddr addr = buffer->cpu_addr + offset;
    const Buffer* current = address_space[addr >> arena_page_bits];
    if (!current || current == buffer || !current->IsInBounds(addr, size) ||
        offset + size > buffer->size_bytes) {
        LOG_ERROR(Render, "ArenaPages: retired write addr={:#x} size={:#x} has no target arena",
                  addr, size);
        return;
    }
    const u64 n = MemStats::retired_write_copies.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 64 || (n & (n - 1)) == 0) {
        LOG_WARNING(Render, "ArenaPages: retired write #{} addr={:#x} size={:#x} copied forward",
                    n, addr, size);
    }
    scheduler.EndRendering();
    const auto cmdbuf = scheduler.CommandBuffer();
    const vk::MemoryBarrier2 barrier = {
        .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
    };
    const vk::DependencyInfo dep = {
        .memoryBarrierCount = 1u,
        .pMemoryBarriers = &barrier,
    };
    cmdbuf.pipelineBarrier2(dep);
    const vk::BufferCopy copy = {
        .srcOffset = offset,
        .dstOffset = current->Offset(addr),
        .size = size,
    };
    cmdbuf.copyBuffer(buffer->Handle(), current->Handle(), copy);
    cmdbuf.pipelineBarrier2(dep);
}

void BufferCache::ReleaseRetiredArenas() {
    if (pending_release.empty()) {
        return;
    }
    for (Buffer* arena : pending_release) {
        scheduler.DeferOperation([arena] {
            arena->buffer.Destroy();
            MemStats::arenas_released.fetch_add(1, std::memory_order_relaxed);
        });
    }
    pending_release.clear();
}

void BufferCache::EnsureResident(const Buffer* arena, u64 first_block, u64 last_block) {
    u32 resident_blocks{};
    IntervalList bind_ranges;
    resident_ranges.ForEachGap(first_block, last_block + 1, [&](u64 start, u64 end) {
        resident_blocks += end - start;
        bind_ranges.Add({start, end});
    });

    if (bind_ranges.Empty()) {
        return;
    }
    MemStats::resident_bytes.fetch_add(u64{resident_blocks} << block_shift,
                                       std::memory_order_relaxed);

    const bool no_sparse = NoSparse();
    const bool has_bda = instance.IsBufferDeviceAddressSupported();
    const vk::MemoryAllocateFlagsInfo alloc_flags = {
        .flags = vk::MemoryAllocateFlagBits::eDeviceAddress,
    };
    const vk::MemoryAllocateInfo alloc_info = {
        .pNext = has_bda ? &alloc_flags : nullptr,
        .allocationSize = resident_blocks << block_shift,
        .memoryTypeIndex = arena_memory_type_index,
    };
    vk::DeviceMemory device_memory{};
    if (!no_sparse) {
        device_memory = Vulkan::Check(instance.GetDevice().allocateMemory(alloc_info));
    }

    boost::container::small_vector<vk::BufferCopy, 8> copies;
    const auto staging =
        staging_pool.Request(resident_blocks * sizeof(vk::DeviceAddress), MemoryType::HostUncached);

    u64 memory_offset{};
    ArenaBinds* binds = no_sparse ? nullptr : BindsForArena(arena);
    auto* bda_addrs = reinterpret_cast<vk::DeviceAddress*>(staging.mapped);
    u64 offset = staging.offset;
    for (const auto& range : bind_ranges) {
        Backing backing;
        backing.start = range.start;
        backing.end = range.end;
        backing.memory = device_memory;
        backing.offset = memory_offset >> block_shift;
        resident_ranges.Add(backing);

        LOG_INFO(Render, "Making range start={}, end={} resident", backing.start, backing.end);

        const vk::SparseMemoryBind bind = {
            .resourceOffset = (range.start << block_shift) - arena->cpu_addr,
            .size = (range.end - range.start) << block_shift,
            .memory = device_memory,
            .memoryOffset = memory_offset,
        };
        if (binds) {
            binds->binds.push_back(bind);
        }
        memory_offset += bind.size;

        if (!has_bda) {
            continue;
        }
        for (u32 block = 0; block < bind.size; block += block_size) {
            *(bda_addrs++) = arena->BufferDeviceAddress() + bind.resourceOffset + block;
        }
        const u64 copy_size = (backing.end - backing.start) * sizeof(vk::DeviceAddress);
        copies.emplace_back(offset, backing.start * sizeof(vk::DeviceAddress), copy_size);
        offset += copy_size;
    }

    if (has_bda) {
        staging.Flush();
        runtime.CopyBuffer(staging.buffer, bda_pagetable_buffer.get(), copies);
    }
}

bool BufferCache::SynchronizeMemory(const Buffer* arena, VAddr device_addr, u32 size,
                                    bool is_written, bool is_texel_buffer) {
    boost::container::small_vector<vk::BufferCopy, 4> copies;
    size_t total_size_bytes{};
    const u64 size_req = size;
    memory_tracker->ForEachUploadRange(device_addr, size, is_written, [&](u64 addr, u64 size) {
        DbgProf::BufTrace::Upload(addr, size, device_addr, size_req);
        if (DbgProf::BufTrace::X1Enabled()) {
            DbgProf::BufTrace::X1Clip(addr, size, [&](u64 a, u64 n) {
                copies.emplace_back(total_size_bytes, a, n);
                total_size_bytes += n;
            });
            return;
        }
        copies.emplace_back(total_size_bytes, addr, size);
        total_size_bytes += size;
    });
    if (!copies.empty()) {
        const auto staging = staging_pool.Request(total_size_bytes, MemoryType::HostUncached);
        for (auto& copy : copies) {
            memory->CopySparseMemory(copy.dstOffset, staging.mapped + copy.srcOffset, copy.size);
            copy.srcOffset += staging.offset;
            copy.dstOffset -= arena->cpu_addr;
        }
        staging.Flush();
        runtime.CopyBuffer(staging.buffer, arena, copies);
    }
    if (is_texel_buffer && !is_written) {
        return SynchronizeMemoryFromImage(arena, device_addr, size);
    }
    return false;
}

bool BufferCache::SynchronizeMemoryFromImage(const Buffer* arena, VAddr device_addr, u32 size) {
    if (const auto meta = texture_cache.GetMetaInfo(device_addr)) {
        if (meta->type == TextureCache::MetaType::HTile) {
            static constexpr u32 ZmaskUncompressed = 0xf;
            runtime.FillBuffer(arena, arena->Offset(device_addr), size, ZmaskUncompressed);
            return true;
        } else if (meta->type == TextureCache::MetaType::CMask) {
            if (meta->clear_mask == -1) {
                runtime.FillBuffer(arena, arena->Offset(device_addr), size, 0);
                return true;
            }
            const auto expanded_value = CmaskColorExpandedValue(meta->num_samples);
            if (!expanded_value) {
                LOG_WARNING(Render_Vulkan,
                            "Unsupported CMask sample count: address={:#x}, size={:#x}, "
                            "samples={}, owner={}:{}",
                            device_addr, size, meta->num_samples, meta->owner_id.index,
                            meta->owner_uid);
                return false;
            }
            runtime.FillBuffer(arena, arena->Offset(device_addr), size, *expanded_value);
            return true;
        } else {
            LOG_WARNING(Render_Vulkan, "Unhandled metadata type {}",
                        magic_enum::enum_name(meta->type));
        }
    }
    const ImageId image_id = texture_cache.FindImageFromRange(device_addr, size);
    if (!image_id) {
        return false;
    }
    Image& image = texture_cache.GetImage(image_id);
    ASSERT_MSG(device_addr == image.info.guest_address,
               "Texel buffer aliases image subresources {:x} : {:x}", device_addr,
               image.info.guest_address);
    const u64 arena_offset = arena->Offset(device_addr);
    boost::container::small_vector<vk::BufferImageCopy, 8> buffer_copies;
    for (u32 mip = 0; mip < image.info.resources.levels; mip++) {
        const auto& mip_info = image.info.mips_layout[mip];
        const u32 width = std::max(image.info.size.width >> mip, 1u);
        const u32 height = std::max(image.info.size.height >> mip, 1u);
        const u32 depth = std::max(image.info.size.depth >> mip, 1u);
        if (arena_offset + mip_info.offset + mip_info.size > arena->size_bytes) {
            break;
        }
        buffer_copies.push_back(vk::BufferImageCopy{
            .bufferOffset = mip_info.offset,
            .bufferRowLength = mip_info.pitch,
            .bufferImageHeight = mip_info.height,
            .imageSubresource{
                .aspectMask = image.aspect_mask & ~vk::ImageAspectFlagBits::eStencil,
                .mipLevel = mip,
                .baseArrayLayer = 0,
                .layerCount = image.info.resources.layers,
            },
            .imageOffset = {0, 0, 0},
            .imageExtent = {width, height, depth},
        });
    }
    if (buffer_copies.empty()) {
        return false;
    }
    auto& tile_manager = texture_cache.GetTileManager();
    tile_manager.TileImage(image, buffer_copies, arena, arena_offset);
    return true;
}

void BufferCache::SubmitPendingArenaBinds(Vulkan::SubmitInfo& info) {
    if (NoSparse() || pending_binds.empty()) {
        return;
    }

    std::vector<vk::SparseBufferMemoryBindInfo> buffer_binds;
    buffer_binds.reserve(pending_binds.size());

    for (const auto& binds : pending_binds) {
        buffer_binds.emplace_back(vk::SparseBufferMemoryBindInfo{
            .buffer = binds.arena->Handle(),
            .bindCount = static_cast<u32>(binds.binds.size()),
            .pBinds = binds.binds.data(),
        });
    }

    const u64 signal_tick = memory_semaphore.NextTick();
    const auto signal_sema = memory_semaphore.Handle();

    const vk::TimelineSemaphoreSubmitInfo timeline_si = {
        .signalSemaphoreValueCount = 1u,
        .pSignalSemaphoreValues = &signal_tick,
    };

    const vk::BindSparseInfo sparse_info = {
        .pNext = &timeline_si,
        .bufferBindCount = static_cast<u32>(buffer_binds.size()),
        .pBufferBinds = buffer_binds.data(),
        .signalSemaphoreCount = 1u,
        .pSignalSemaphores = &signal_sema,
    };

    info.AddWait(signal_sema, signal_tick);
    auto submit_result = instance.GetGraphicsQueue().bindSparse(sparse_info);
    ASSERT_MSG(submit_result != vk::Result::eErrorDeviceLost, "Device lost during submit; {}",
               Vulkan::Breadcrumb::Describe());

    pending_binds.clear();
}

} // namespace VideoCore
