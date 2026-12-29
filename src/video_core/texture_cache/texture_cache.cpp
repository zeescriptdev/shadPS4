// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "video_core/dbg_prof.h"
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <mutex>
#include <unordered_map>
#include <string>
#include <xxhash.h>
#ifdef __APPLE__
#include <mach/mach.h>
#endif

#include "common/assert.h"
#include "common/dbg_watchdog.h"
#include "common/debug.h"
#include "common/div_ceil.h"
#include "common/hash.h"
#include "core/emulator_settings.h"
#include "core/memory/kernel.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/page_manager.h"
#include "video_core/renderer_vulkan/liverpool_to_vk.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/texture_cache/host_compatibility.h"
#include "video_core/buffer_cache/mem_stats.h"
#include "video_core/texture_cache/texture_cache.h"
#include "video_core/texture_cache/tile_manager.h"

#include <vulkan/vulkan_format_traits.hpp>

namespace VideoCore {

static constexpr u32 MAX_IMAGES = std::numeric_limits<u16>::max();
static constexpr u32 MAX_IMAGE_VIEWS = std::numeric_limits<u16>::max();
static constexpr u32 MAX_SAMPLERS = std::numeric_limits<u16>::max();

static u64 HashBackingMemory(VAddr virtual_addr, u64 size) {
    static constexpr std::array<u8, Core::GUEST_PAGE_SIZE> zeros{};
    auto* state = XXH3_createState();
    const auto& backing_pages = Core::Memory::Instance()->GetAddressSpace().BackingPages();
    XXH3_64bits_reset(state);
    while (size) {
        const u64 page = virtual_addr >> Core::GUEST_PAGE_BITS;
        const u64 offset_in_page = virtual_addr & (Core::GUEST_PAGE_SIZE - 1);
        const u64 hash_size = std::min<u64>(Core::GUEST_PAGE_SIZE - offset_in_page, size);
        if (auto* entry = backing_pages.find(page); entry && *entry) {
            XXH3_64bits_update(state, *entry + offset_in_page, hash_size);
        } else {
            XXH3_64bits_update(state, zeros.data(), hash_size);
        }
        size -= hash_size;
        virtual_addr += hash_size;
    }
    const u64 hash = XXH3_64bits_digest(state);
    XXH3_freeState(state);
    return hash;
}

bool TextureCache::LazyGpuHashEnabled() {
    static const bool enabled = [] {
        const char* lazy = std::getenv("SHADPS4_LAZY_GPU_HASH");
        const char* keep = std::getenv("SHADPS4_KEEP_GPU_HASH");
        const bool keep_on = keep && std::string_view(keep) == "1";
        const bool value = !(lazy && std::string_view(lazy) == "0") && !keep_on &&
                           !DbgProf::HashLog::CheckEnabled();
        LOG_WARNING(Render_Vulkan, "LazyGpuHash: active={} (SHADPS4_LAZY_GPU_HASH)", value ? 1 : 0);
        return value;
    }();
    return enabled;
}

void Image::ResolveDeferredGpuHash() {
    if (!gpu_hash_deferred) {
        return;
    }
    gpu_hash_deferred = false;
    if (gpu_hash != 0 || info.guest_address == 0 || info.guest_size == 0) {
        return;
    }
    gpu_hash = HashBackingMemory(info.guest_address, info.guest_size);
    TextureCache::gpu_hash_stats.resolved.fetch_add(1, std::memory_order_relaxed);
}

static bool VerifyGpuHash(Image& image, const char* where) {
    auto& st = DbgProf::HashLog::Check();
    const u64 now = DbgProf::Now();
    u64 last = st.last_print.load();
    if (last == 0) {
        st.last_print.store(now);
    } else if (now - last >= 1000000000ULL && st.last_print.compare_exchange_strong(last, now)) {
        LOG_WARNING(Render_Vulkan, "DBG hashcheck: checks={} mismatches={}", st.checks.load(),
                    st.mismatches.load());
        st.lines.store(0);
    }
    st.checks.fetch_add(1);
    const u64 fresh = HashBackingMemory(image.info.guest_address, image.info.guest_size);
    if (fresh == image.gpu_hash) {
        return true;
    }
    st.mismatches.fetch_add(1);
    if (st.lines.fetch_add(1) < 20) {
        LOG_WARNING(Render_Vulkan,
                    "DBG hashcheck MISMATCH at={} addr={:#x} size={:#x} flags={:#x} old={:#x} "
                    "new={:#x}",
                    where, image.info.guest_address, image.info.guest_size,
                    static_cast<u32>(image.flags), image.gpu_hash, fresh);
    }
    image.gpu_hash = fresh;
    return false;
}

TextureCache::TextureCache(const Vulkan::Instance& instance_, Vulkan::Scheduler& scheduler_,
                           Vulkan::Runtime& runtime_, AmdGpu::Liverpool* liverpool_,
                           BufferCache& buffer_cache_, PageManager& page_manager_)
    : instance{instance_}, scheduler{scheduler_}, runtime{runtime_}, liverpool{liverpool_},
      buffer_cache{buffer_cache_}, page_manager{page_manager_}, slot_images{MAX_IMAGES},
      slot_image_views{MAX_IMAGE_VIEWS}, slot_samplers{MAX_SAMPLERS},
      blit_helper{instance, scheduler},
      tile_manager{instance, scheduler, runtime, buffer_cache.GetStreamBuffer()},
      readback_linear_images{EmulatorSettings.IsReadbackLinearImagesEnabled()} {

    u32 max_samplers = instance.GetMaxSamplerAllocationCount();
    trigger_gc_samplers = max_samplers * 3 / 4;
    pressure_gc_samplers = max_samplers * 7 / 8;
    critical_gc_samplers = max_samplers * 15 / 16;

    const auto publish_thresholds = [this] {
        VideoCore::MemStats::gc_image_mode.store(gc_image_mode);
        VideoCore::MemStats::gc_trigger.store(trigger_gc_memory);
        VideoCore::MemStats::gc_pressure.store(pressure_gc_memory);
        VideoCore::MemStats::gc_critical.store(critical_gc_memory);
        LOG_WARNING(Render_Vulkan, "GcMode: mode={} trigger_mib={} pressure_mib={} critical_mib={}",
                    gc_image_mode ? "images" : "device", trigger_gc_memory >> 20,
                    pressure_gc_memory >> 20, critical_gc_memory >> 20);
    };

    if (const char* env = std::getenv("SHADPS4_GC_MODE"); env && env[0] != '\0') {
        const std::string_view mode{env};
        if (mode == "device") {
            gc_image_mode = false;
        } else if (mode != "images") {
            LOG_WARNING(Render_Vulkan, "GcMode: SHADPS4_GC_MODE='{}' unknown, using images", env);
        }
    }

    if (gc_image_mode) {
        std::array<long long, 3> limits{3072, 4096, 5120};
        if (const char* env = std::getenv("SHADPS4_GC_IMAGE_MB"); env && env[0] != '\0') {
            std::array<long long, 3> parsed{};
            const char* cursor = env;
            bool valid = true;
            for (size_t i = 0; i < parsed.size() && valid; ++i) {
                char* end = nullptr;
                parsed[i] = std::strtoll(cursor, &end, 10);
                const char separator = i + 1 < parsed.size() ? ',' : '\0';
                valid = end != cursor && *end == separator && parsed[i] >= 256 &&
                        parsed[i] <= 65536 && (i == 0 || parsed[i] > parsed[i - 1]);
                cursor = valid && separator != '\0' ? end + 1 : end;
            }
            if (valid) {
                limits = parsed;
            } else {
                LOG_WARNING(Render_Vulkan,
                            "GcMode: SHADPS4_GC_IMAGE_MB='{}' invalid (three ascending MiB values "
                            "256..65536), ignored",
                            env);
            }
        }
        trigger_gc_memory = static_cast<u64>(limits[0]) * 1_MB;
        pressure_gc_memory = static_cast<u64>(limits[1]) * 1_MB;
        critical_gc_memory = static_cast<u64>(limits[2]) * 1_MB;
        publish_thresholds();
        return;
    }

    const auto publish_gc = [this, &publish_thresholds](const char* source, s64 budget) {
        publish_thresholds();
        LOG_WARNING(Render_Vulkan,
                    "VramBudget: source={} budget_mib={} usage_source={} trigger_mib={} "
                    "pressure_mib={} critical_mib={} (SHADPS4_VRAM_BUDGET_MB)",
                    source, budget >> 20,
                    instance.CanReportMemoryUsage() ? "driver_allocated_size" : "image_bytes",
                    trigger_gc_memory >> 20, pressure_gc_memory >> 20, critical_gc_memory >> 20);
    };

    s64 budget_override = 0;
    if (const char* env = std::getenv("SHADPS4_VRAM_BUDGET_MB"); env && env[0] != '\0') {
        char* end = nullptr;
        const long long mb = std::strtoll(env, &end, 10);
        if (end != env && *end == '\0' && mb >= 1024 && mb <= 1048576) {
            budget_override = static_cast<s64>(mb) * 1_MB;
        } else {
            LOG_WARNING(Render_Vulkan,
                        "VramBudget: SHADPS4_VRAM_BUDGET_MB='{}' invalid (1024..1048576), ignored",
                        env);
        }
    }

    if (!instance.CanReportMemoryUsage() && budget_override == 0) {
        trigger_gc_memory = 0;
        pressure_gc_memory = DEFAULT_PRESSURE_GC_MEMORY;
        critical_gc_memory = DEFAULT_CRITICAL_GC_MEMORY;
        publish_gc("fixed_default", DEFAULT_CRITICAL_GC_MEMORY);
        return;
    }

    const s64 device_local_memory = budget_override != 0
                                        ? budget_override
                                        : static_cast<s64>(instance.GetTotalMemoryBudget());
    const s64 min_spacing_expected = device_local_memory - 1_GB;
    const s64 min_spacing_critical = device_local_memory - 512_MB;
    const s64 mem_threshold = std::min<s64>(device_local_memory, TARGET_GC_THRESHOLD);
    const s64 min_vacancy_expected = (6 * mem_threshold) / 10;
    const s64 min_vacancy_critical = (2 * mem_threshold) / 10;
    const s64 min_pressure_floor =
        std::clamp<s64>(device_local_memory / 4, 256_MB, DEFAULT_PRESSURE_GC_MEMORY);
    const s64 min_critical_floor =
        std::clamp<s64>(device_local_memory / 2, 512_MB, DEFAULT_CRITICAL_GC_MEMORY);
    pressure_gc_memory = static_cast<u64>(
        std::max<s64>(std::min(device_local_memory - min_vacancy_expected, min_spacing_expected),
                      min_pressure_floor));
    critical_gc_memory = static_cast<u64>(
        std::max<s64>(std::min(device_local_memory - min_vacancy_critical, min_spacing_critical),
                      min_critical_floor));
    trigger_gc_memory = static_cast<u64>((device_local_memory - mem_threshold) / 2);
    publish_gc(budget_override != 0 ? "env" : "driver_heap_budget", device_local_memory);
}

TextureCache::~TextureCache() = default;

void TextureCache::ProcessDownloadImages() {
    std::unique_lock lk{download_images_mutex};
    if (download_images.empty()) {
        return;
    }
    for (const ImageId image_id : download_images) {
        DownloadImageMemory(image_id);
    }
    download_images.clear();
    DbgProf::Scope prof_fin{DbgProf::FinishDownloadImages};
    DbgWatchdog::Mark(DbgWatchdog::Slot::Gpu, "readback:tex");
    scheduler.Finish();
    scheduler.PopPendingOperations();
}

std::string TextureCache::DebugDumpRenderTargets() {
    static const char* const dump_dir = std::getenv("SHADPS4_RT_DUMP_DIR");
    if (!dump_dir || !*dump_dir) {
        return {};
    }
    namespace fs = std::filesystem;
    static u32 dump_counter = 0;
    const fs::path trigger = fs::path{dump_dir} / "trigger";
    std::error_code ec;
    if (!fs::exists(trigger, ec)) {
        return {};
    }
    fs::remove(trigger, ec);
    const fs::path out_dir = fs::path{dump_dir} / fmt::format("dump_{}", dump_counter++);
    fs::create_directories(out_dir, ec);
    std::ofstream index{out_dir / "index.tsv"};
    index << "idx\tslot\taddr\tguest_size\twidth\theight\tdepth\tlayers\tmips\tnum_bits\tvk_format"
             "\ttile_mode\ttype\trt\tdepth_target\tstorage\ttexture\tvo_surface\tbound\tis_target"
             "\tgpu_modified\tlast_tick\tcur_tick\tbytes\treason\n";
    const u64 cur_tick = scheduler.CurrentTick();
    u32 written = 0;
    for (u32 slot = 0; slot < (1u << 18) && written < 600; ++slot) {
        const ImageId id{slot};
        if (!slot_images.IsAllocated(id)) {
            continue;
        }
        Image& image = slot_images[id];
        const bool wanted = image.usage.render_target || image.usage.depth_target ||
                            image.usage.storage || image.usage.vo_surface;
        if (!wanted || !image.backing) {
            continue;
        }
        const u32 idx = written++;
        const auto& info = image.info;
        std::string reason;
        u64 bytes = 0;
        const u32 w = info.size.width;
        const u32 h = info.size.height;
        const u32 d = info.props.is_volume ? info.size.depth : 1u;
        const bool is_depth_fmt = !!(image.aspect_mask & vk::ImageAspectFlagBits::eDepth);
        u64 elem = 0;
        if (is_depth_fmt) {
            switch (info.pixel_format) {
            case vk::Format::eD16Unorm:
            case vk::Format::eD16UnormS8Uint:
                elem = 2;
                break;
            default:
                elem = 4;
                break;
            }
        } else {
            elem = vk::blockSize(info.pixel_format);
        }
        if (info.num_samples > 1) {
            reason = "multisampled";
        } else if (w > 8192 || h > 8192 || w == 0 || h == 0) {
            reason = "too_large";
        } else if (info.props.is_block) {
            reason = "block_format";
        } else if (image.backing->image.image_ci.format != info.pixel_format) {
            reason = "backing_format_mismatch";
        }
        if (reason.empty()) {
            const u64 size = u64{w} * h * d * elem;
            const auto staging = runtime.GetStagingPool().Request(size, MemoryType::HostCached, 16);
            const vk::BufferImageCopy copy{
                .bufferOffset = staging.offset,
                .bufferRowLength = 0,
                .bufferImageHeight = 0,
                .imageSubresource{
                    .aspectMask = image.aspect_mask & ~vk::ImageAspectFlagBits::eStencil,
                    .mipLevel = 0,
                    .baseArrayLayer = 0,
                    .layerCount = 1,
                },
                .imageOffset = {0, 0, 0},
                .imageExtent = {w, h, d},
            };
            runtime.DownloadImage(&image, staging.buffer, std::span{&copy, 1});
            DbgProf::Scope prof_fin{DbgProf::FinishTexA};
            scheduler.Finish();
            staging.Invalidate();
            std::ofstream raw{out_dir / fmt::format("{}.raw", idx), std::ios::binary};
            raw.write(reinterpret_cast<const char*>(staging.mapped), static_cast<std::streamsize>(size));
            bytes = size;
        }
        index << idx << '\t' << slot << "\t0x" << std::hex << info.guest_address << std::dec << '\t'
              << info.guest_size << '\t' << w << '\t' << h << '\t' << d << '\t'
              << info.resources.layers << '\t' << info.resources.levels << '\t' << info.num_bits
              << '\t' << vk::to_string(info.pixel_format) << '\t' << static_cast<u32>(info.tile_mode)
              << '\t' << static_cast<u32>(info.type) << '\t' << image.usage.render_target << '\t'
              << image.usage.depth_target << '\t' << image.usage.storage << '\t'
              << image.usage.texture << '\t' << image.usage.vo_surface << '\t'
              << image.binding.is_bound << '\t' << image.binding.is_target << '\t'
              << (True(image.flags & ImageFlagBits::GpuModified) ? 1 : 0) << '\t'
              << image.tick_accessed_last << '\t' << cur_tick << '\t' << bytes << '\t' << reason
              << '\n';
    }
    index.flush();
    LOG_WARNING(Render_Vulkan, "RT dump {} written: {} images", dump_counter - 1, written);
    return out_dir.string();
}

void TextureCache::DownloadImageMemory(ImageId image_id, DownloadMemoryFlags flags) {
    Image& image = slot_images[image_id];
    if (False(image.flags & ImageFlagBits::GpuModified)) {
        return;
    }
    const auto image_addr = image.info.guest_address;
    const auto image_size = image.info.guest_size;
    const auto image_mips = image.info.resources.levels;
    const auto is_sync = True(flags & DownloadMemoryFlags::Sync);
    const auto is_priority = True(flags & DownloadMemoryFlags::Priority);
    const auto discard_buffer_cache = True(flags & DownloadMemoryFlags::DiscardBufferCache);
    ASSERT(!(is_sync && is_priority));

    u32 copy_size = 0;
    boost::container::small_vector<vk::BufferImageCopy, 8> buffer_copies;
    for (u32 mip = 0; mip < image_mips; ++mip) {
        const u32 width = std::max(image.info.size.width >> mip, 1u);
        const u32 height = std::max(image.info.size.height >> mip, 1u);
        const u32 depth =
            image.info.props.is_volume ? std::max(image.info.size.depth >> mip, 1u) : 1u;
        const auto [mip_size, mip_pitch, mip_height, mip_offset] = image.info.mips_layout[mip];
        const u32 extent_width = mip_pitch ? std::min<u32>(mip_pitch, width) : width;
        const u32 extent_height = mip_height ? std::min<u32>(mip_height, height) : height;
        buffer_copies.push_back(vk::BufferImageCopy{
            .bufferOffset = mip_offset,
            .bufferRowLength = mip_pitch,
            .bufferImageHeight = mip_height,
            .imageSubresource{
                .aspectMask = image.aspect_mask & ~vk::ImageAspectFlagBits::eStencil,
                .mipLevel = mip,
                .baseArrayLayer = 0,
                .layerCount = image.info.resources.layers,
            },
            .imageOffset = {0, 0, 0},
            .imageExtent = {extent_width, extent_height, depth},
        });
        copy_size += mip_size;
    }
    if (buffer_copies.empty()) {
        return;
    }
    ASSERT(copy_size <= image.info.guest_size);
    const auto download =
        runtime.GetStagingPool().Request(copy_size, MemoryType::HostCached, 16, !is_sync);

    tile_manager.TileImage(image, buffer_copies, download.buffer, download.offset);

    const auto write_data = [this, image_addr, copy_size, download, discard_buffer_cache, is_sync] {
        download.Invalidate();
        Core::Memory::Instance()->TryWriteBacking(std::bit_cast<u8*>(image_addr), download.mapped,
                                                  copy_size);
        if (discard_buffer_cache) {
            buffer_cache.UnmarkRegionAsGpuModified(image_addr, copy_size, true);
        }
        if (!is_sync) {
            runtime.GetStagingPool().FreeDeferred(download);
        }
    };

    if (is_priority) {
        scheduler.DeferPriorityOperation(std::move(write_data));
    } else if (is_sync) {
        DbgProf::Scope prof_fin{DbgProf::FinishTexB};
        DbgWatchdog::Mark(DbgWatchdog::Slot::Gpu, "readback:tex");
        scheduler.Finish();
        write_data();
    } else {
        scheduler.DeferOperation(std::move(write_data));
    }
}

void TextureCache::MarkAsMaybeDirty(ImageId image_id, Image& image) {
    if (image.cpu_hash == 0) {
        // Initialize hash
        const u8* addr = std::bit_cast<u8*>(image.info.guest_address);
        image.cpu_hash = XXH3_64bits(addr, image.info.guest_size);
    }
    image.flags |= ImageFlagBits::MaybeCpuDirty;
    UntrackImage(image_id);
}

void TextureCache::InvalidateMemory(VAddr addr, size_t size) {
    const auto pages_start = PageManager::GetPageAddr(addr);
    const auto pages_end = PageManager::GetNextPageAddr(addr + size - 1);

    SmallVector<ImageId, 8> image_ids;
    ForEachImageInRegion(pages_start, pages_end - pages_start,
                         [&](ImageId image_id, Image&) { image_ids.push_back(image_id); });

    if (!image_ids.empty()) {
        ++epoch;
        ++epoch_sources[2];
        LogEvent(pages_start, pages_end);
    }
    for (const auto image_id : image_ids) {
        Image& image = slot_images[image_id];
        std::scoped_lock lk{image.mutex};

        const auto image_begin = image.info.guest_address;
        const auto image_end = image.info.guest_address + image.info.guest_size;
        if (image.Overlaps(addr, size)) {
            // Modified region overlaps image, so the image was definitely accessed by this fault.
            // Untrack the image, so that the range is unprotected and the guest can write freely.
            image.flags |= ImageFlagBits::CpuDirty;
            UntrackImage(image_id);
        } else if (pages_end < image_end) {
            // This page access may or may not modify the image.
            // We should not mark it as dirty now. If it really was modified
            // it will receive more invalidations on its other pages.
            // Remove tracking from this page only.
            UntrackImageHead(image_id);
        } else if (image_begin < pages_start) {
            // This page access does not modify the image but the page should be untracked.
            // We should not mark this image as dirty now. If it really was modified
            // it will receive more invalidations on its other pages.
            UntrackImageTail(image_id);
        } else {
            // Image begins and ends on this page so it can not receive any more invalidations.
            // We will check it's hash later to see if it really was modified.
            MarkAsMaybeDirty(image_id, image);
        }
    }
}

void TextureCache::InvalidateMemoryFromGPU(VAddr address, size_t max_size) {
    // Mark the image at the written address, then follow images stored right after it
    // (e.g. the chroma planes after a luma plane).
    const VAddr end = address + max_size;
    VAddr next = address;
    while (next < end) {
        VAddr next_end = 0;
        ForEachImageWithAddress(next, [&](ImageId image_id, Image& image) {
            if (image.info.guest_address != next) {
                return;
            }
            // Ensure image is reuploaded when accessed again.
            if (False(image.flags & ImageFlagBits::GpuDirty)) {
                if (gpu_dirty_log.size() >= (1u << 16)) {
                    gpu_dirty_base += gpu_dirty_log.size();
                    gpu_dirty_log.clear();
                    ++epoch;
                }
                gpu_dirty_log.push_back(image_id);
                ++epoch_sources[3];
            }
            image.flags |= ImageFlagBits::GpuDirty;
            next_end = std::max<VAddr>(next_end, next + image.info.guest_size);
        });
        next = next_end > next ? next_end : end;
    }
}

void TextureCache::BumpBucketEpochs(VAddr addr, size_t size) {
    const size_t span = std::max<size_t>(size, 1);
    const u64 first_bucket = addr >> 24;
    const u64 last_bucket = (addr + span - 1) >> 24;
    for (u64 bucket = first_bucket; bucket <= last_bucket && bucket < first_bucket + 64; ++bucket) {
        for (const auto& key : gpu_dirty_scan_buckets[bucket & 63]) {
            if (key.first < addr + span && addr < key.first + std::max<size_t>(key.second, 1)) {
                if (const auto it = gpu_dirty_scans.find(key); it != gpu_dirty_scans.end()) {
                    it->second.valid = false;
                }
            }
        }
    }
}

void TextureCache::PrintHashLog() {
    auto& st = DbgProf::HashLog::Get();
    std::scoped_lock lk{st.mutex};
    const u64 now = DbgProf::Now();
    if (st.last_print == 0) {
        st.last_print = now;
    }
    if (now - st.last_print < 1000000000ULL) {
        return;
    }
    st.last_print = now;
    LOG_WARNING(Render_Vulkan, "DBG hashlog period: images={} total_hashed_kb={}",
                st.entries.size(), st.total_kb);
    for (const auto& [key, e] : st.entries) {
        LOG_WARNING(Render_Vulkan,
                    "DBG hashlog addr={:#x} kb={} {}x{} fmt={} use={:#x}(tex1,sto2,rt4,dep8,vo10,"
                    "isdepth20,tiled40) flags={:#x} hashes={} refreshes={} maybe_same={} "
                    "maybe_path={} flagcombo[1..7]={},{},{},{},{},{},{} caller[other,tex,rt,depth]="
                    "{},{},{},{}",
                    key.first, e.size_kb, e.w, e.h, e.fmt, e.usage, e.flags, e.hashes, e.refreshes,
                    e.maybe_same, e.maybe_path, e.flag_combo[1], e.flag_combo[2], e.flag_combo[3],
                    e.flag_combo[4], e.flag_combo[5], e.flag_combo[6], e.flag_combo[7],
                    e.caller[0], e.caller[1], e.caller[2], e.caller[3]);
    }
    st.entries.clear();
    st.total_kb = 0;
}

void TextureCache::MarkAsMaybeGpuDirty(VAddr addr, size_t size) {
    if (DbgProf::HashLog::Enabled()) {
        PrintHashLog();
    }
    const std::pair<VAddr, size_t> key{addr, size};
    const auto [it, inserted] = gpu_dirty_scans.try_emplace(key);
    auto& scan = it->second;
    if (inserted) {
        const u64 first_bucket = addr >> 24;
        const u64 last_bucket = (addr + std::max<size_t>(size, 1) - 1) >> 24;
        for (u64 bucket = first_bucket; bucket <= last_bucket && bucket < first_bucket + 64;
             ++bucket) {
            gpu_dirty_scan_buckets[bucket & 63].push_back(key);
        }
    }
    const auto hash_image = [&](Image& image) {
        DbgProf::Count1(DbgProf::ScanImgs);
        if (image.gpu_hash != 0 && DbgProf::HashLog::CheckEnabled()) {
            VerifyGpuHash(image, "skip");
        }
        if (image.gpu_hash == 0 && LazyGpuHashEnabled() &&
            True(image.flags & (ImageFlagBits::CpuDirty | ImageFlagBits::GpuDirty))) {
            if (!image.gpu_hash_deferred) {
                image.gpu_hash_deferred = true;
                gpu_hash_stats.deferred.fetch_add(1, std::memory_order_relaxed);
            }
            return;
        }
        if (image.gpu_hash == 0) {
            gpu_hash_stats.immediate.fetch_add(1, std::memory_order_relaxed);
            image.gpu_hash_deferred = false;
            DbgProf::Scope prof_hash{DbgProf::HashImg};
            DbgProf::Count1(DbgProf::HashKB);
            if (DbgProf::HashLog::Enabled()) {
                auto& st = DbgProf::HashLog::Get();
                std::scoped_lock lk{st.mutex};
                auto& e = st.entries[{image.info.guest_address, image.info.guest_size}];
                e.size_kb = image.info.guest_size / 1024;
                e.w = image.info.size.width;
                e.h = image.info.size.height;
                e.fmt = static_cast<u32>(image.info.pixel_format);
                e.usage = image.usage.texture | image.usage.storage << 1 |
                          image.usage.render_target << 2 | image.usage.depth_target << 3 |
                          image.usage.vo_surface << 4 | image.info.props.is_depth << 5 |
                          image.info.props.is_tiled << 6;
                e.flags = static_cast<u32>(image.flags);
                e.hashes++;
                st.total_kb += image.info.guest_size / 1024;
            }
            DbgProf::Get().ns[DbgProf::HashKB].fetch_add(image.info.guest_size * 1000 / 1024,
                                                          std::memory_order_relaxed);
            image.gpu_hash = HashBackingMemory(image.info.guest_address, image.info.guest_size);
        }
    };
    if (scan.valid) {
        DbgProf::Count1(DbgProf::ScanHit);
        for (const ImageId image_id : scan.images) {
            hash_image(slot_images[image_id]);
        }
        return;
    }
    DbgProf::Count1(DbgProf::ScanMiss);
    scan.images.clear();
    ForEachImageInRegion(addr, size, [&](ImageId image_id, Image& image) {
        scan.images.push_back(image_id);
        hash_image(image);
    });
    scan.valid = true;
}

void TextureCache::UnmapMemory(VAddr cpu_addr, size_t size) {
    SmallVector<ImageId, 16> deleted_images;
    ForEachImageInRegion(cpu_addr, size, [&](ImageId id, Image&) { deleted_images.push_back(id); });
    for (const ImageId id : deleted_images) {
        // TODO: Download image data back to host.
        FreeImage(id);
    }
}

ImageId TextureCache::ResolveDepthOverlap(const ImageInfo& requested_info, BindingType binding,
                                          ImageId cache_image_id) {
    auto& cache_image = slot_images[cache_image_id];

    if (!cache_image.info.props.is_depth && !requested_info.props.is_depth) {
        return {};
    }

    const bool stencil_match =
        requested_info.props.has_stencil == cache_image.info.props.has_stencil;
    const bool bpp_match = requested_info.num_bits == cache_image.info.num_bits;

    // If an image in the cache has less slices we need to expand it
    bool recreate = !cache_image.info.resources.Contains(requested_info.resources);

    switch (binding) {
    case BindingType::Texture:
        // The guest requires a depth sampled texture, but cache can offer only Rxf. Need to
        // recreate the image.
        recreate |= requested_info.props.is_depth && !cache_image.info.props.is_depth;
        break;
    case BindingType::Storage:
        // If the guest is going to use previously created depth as storage, the image needs to be
        // recreated. (TODO: Probably a case with linear rgba8 aliasing is legit)
        recreate |= cache_image.info.props.is_depth;
        break;
    case BindingType::RenderTarget:
        // Render target can have only Rxf format. If the cache contains only Dx[S8] we need to
        // re-create the image.
        ASSERT(!requested_info.props.is_depth);
        recreate |= cache_image.info.props.is_depth;
        break;
    case BindingType::DepthTarget:
        // The guest has requested previously allocated texture to be bound as a depth target.
        // In this case we need to convert Rx float to a Dx[S8] as requested
        recreate |= !cache_image.info.props.is_depth;

        // The guest is trying to bind a depth target and cache has it. Need to be sure that aspects
        // and bpp match
        recreate |= cache_image.info.props.is_depth && !(stencil_match && bpp_match);
        break;
    default:
        break;
    }

    if (recreate) {
        auto new_info = requested_info;
        new_info.resources = std::max(requested_info.resources, cache_image.info.resources);
        new_info.UpdateSize();
        const auto new_image_id = slot_images.Insert(instance, runtime, slot_image_views, new_info);
        DbgProf::Count1(DbgProf::RegRecreate);
        RegisterImage(new_image_id);

        // Inherit image usage
        auto& new_image = slot_images[new_image_id];
        new_image.usage = cache_image.usage;
        if (new_info.num_samples == 1 &&
            (new_info.resources.layers > cache_image.info.resources.layers ||
             new_info.resources.levels > cache_image.info.resources.levels)) {
            RefreshImage(new_image);
        }
        new_image.flags &= ~ImageFlagBits::Dirty;
        // When creating a depth buffer through overlap resolution don't clear it on first use.
        new_image.info.meta_info.htile_clear_mask = 0;
        runtime.CopyColorAndDepth(&cache_image, &new_image);

        // Free the cache image.
        FreeImage(cache_image_id);
        return new_image_id;
    }

    // Will be handled by view
    return cache_image_id;
}

std::tuple<ImageId, int, int> TextureCache::ResolveOverlap(const ImageInfo& image_info,
                                                           BindingType binding,
                                                           ImageId cache_image_id,
                                                           ImageId merged_image_id) {
    static constexpr u64 NUM_FRAMES_BEFORE_REMOVAL = 32;

    auto& cache_image = slot_images[cache_image_id];
    const bool safe_to_delete =
        scheduler.CurrentTick() - cache_image.tick_accessed_last > NUM_FRAMES_BEFORE_REMOVAL;

    // Equal address
    if (image_info.guest_address == cache_image.info.guest_address) {
        const u32 lhs_block_size = image_info.num_bits * image_info.num_samples;
        const u32 rhs_block_size = cache_image.info.num_bits * cache_image.info.num_samples;
        if (image_info.BlockDim() != cache_image.info.BlockDim() ||
            lhs_block_size != rhs_block_size) {
            // Very likely this kind of overlap is caused by allocation from a pool.
            if (safe_to_delete) {
                FreeImage(cache_image_id);
            }
            return {merged_image_id, -1, -1};
        }

        if (const auto depth_image_id = ResolveDepthOverlap(image_info, binding, cache_image_id)) {
            return {depth_image_id, -1, -1};
        }

        // Compressed view of uncompressed image with same block size.
        if (image_info.props.is_block && !cache_image.info.props.is_block) {
            return {ExpandImage(image_info, cache_image_id), -1, -1};
        }

        if (image_info.guest_size == cache_image.info.guest_size &&
            (image_info.type == AmdGpu::ImageType::Color3D ||
             cache_image.info.type == AmdGpu::ImageType::Color3D)) {
            return {ExpandImage(image_info, cache_image_id), -1, -1};
        }

        const bool guest_size_only =
            image_info.tile_mode == cache_image.info.tile_mode &&
            image_info.size == cache_image.info.size &&
            image_info.pitch == cache_image.info.pitch && image_info.resources.levels == 1 &&
            cache_image.info.resources.levels == 1 && image_info.resources.layers == 1 &&
            cache_image.info.resources.layers == 1;

        // Size and resources are less than or equal, use image view.
        if (image_info.pixel_format != cache_image.info.pixel_format ||
            image_info.guest_size <= cache_image.info.guest_size || guest_size_only) {
            auto result_id = merged_image_id ? merged_image_id : cache_image_id;
            const auto& result_image = slot_images[result_id];
            const bool is_compatible =
                IsVulkanFormatCompatible(result_image.info.pixel_format, image_info.pixel_format);
            return {is_compatible ? result_id : ImageId{}, -1, -1};
        }

        // Size and resources are greater, expand the image.
        if (image_info.type == cache_image.info.type &&
            !cache_image.info.resources.Contains(image_info.resources)) {
            return {ExpandImage(image_info, cache_image_id), -1, -1};
        }

        // Size is greater but resources are not, because the tiling mode is different.
        // Likely the address is reused for a image with a different tiling mode.
        if (image_info.tile_mode != cache_image.info.tile_mode) {
            if (safe_to_delete) {
                FreeImage(cache_image_id);
            }
            return {merged_image_id, -1, -1};
        }

        // Enhanced debug logging for unreachable case
        // Calculate expected size based on format and dimensions
        u64 expected_size =
            (static_cast<u64>(image_info.size.width) * static_cast<u64>(image_info.size.height) *
             static_cast<u64>(image_info.size.depth) * static_cast<u64>(image_info.num_bits) / 8);
        LOG_ERROR(Render_Vulkan,
                  "Unresolvable image overlap with equal memory address:\n"
                  "=== OLD IMAGE (cached) ===\n"
                  "  Address:        {:#x}\n"
                  "  Size:           {:#x} bytes\n"
                  "  Format:         {}\n"
                  "  Type:           {}\n"
                  "  Width:          {}\n"
                  "  Height:         {}\n"
                  "  Depth:          {}\n"
                  "  Pitch:          {}\n"
                  "  Mip levels:     {}\n"
                  "  Array layers:   {}\n"
                  "  Samples:        {}\n"
                  "  Tile mode:      {:#x}\n"
                  "  Block size:     {} bits\n"
                  "  Is block-comp:  {}\n"
                  "  Guest size:     {:#x}\n"
                  "  Last accessed:  tick {}\n"
                  "  Safe to delete: {}\n"
                  "  isPow2:         {}\n"
                  "  Alt tile:       {}\n"
                  "\n"
                  "=== NEW IMAGE (requested) ===\n"
                  "  Address:        {:#x}\n"
                  "  Size:           {:#x} bytes\n"
                  "  Format:         {}\n"
                  "  Type:           {}\n"
                  "  Width:          {}\n"
                  "  Height:         {}\n"
                  "  Depth:          {}\n"
                  "  Pitch:          {}\n"
                  "  Mip levels:     {}\n"
                  "  Array layers:   {}\n"
                  "  Samples:        {}\n"
                  "  Tile mode:      {:#x}\n"
                  "  Block size:     {} bits\n"
                  "  Is block-comp:  {}\n"
                  "  Guest size:     {:#x}\n"
                  "  isPow2:         {}\n"
                  "  Alt tile:       {}\n"
                  "\n"
                  "=== COMPARISON ===\n"
                  "  Same format:           {}\n"
                  "  Same type:             {}\n"
                  "  Same tile mode:        {}\n"
                  "  Same block size:       {}\n"
                  "  Same BlockDim:         {}\n"
                  "  Same pitch:            {}\n"
                  "  Same pow2:             {}\n"
                  "  Same alt tile:         {}\n"
                  "  Old resources <= new:  {} (old: {}, new: {})\n"
                  "  Old size <= new size:  {}\n"
                  "  Expected size (calc):  {} bytes\n"
                  "  Size ratio (new/expected): {:.2f}x\n"
                  "  Size ratio (new/old):  {:.2f}x\n"
                  "  Old vs expected diff:  {} bytes ({:+.2f}%)\n"
                  "  New vs expected diff:  {} bytes ({:+.2f}%)\n"
                  "  Merged image ID:       {}\n"
                  "  Binding type:          {}\n"
                  "  Current tick:          {}\n"
                  "  Age (ticks since last access): {}",

                  // Old image details
                  cache_image.info.guest_address, cache_image.info.guest_size,
                  vk::to_string(cache_image.info.pixel_format),
                  static_cast<int>(cache_image.info.type), cache_image.info.size.width,
                  cache_image.info.size.height, cache_image.info.size.depth, cache_image.info.pitch,
                  cache_image.info.resources.levels, cache_image.info.resources.layers,
                  cache_image.info.num_samples, static_cast<u32>(cache_image.info.tile_mode),
                  cache_image.info.num_bits, +cache_image.info.props.is_block,
                  cache_image.info.guest_size, cache_image.tick_accessed_last, safe_to_delete,
                  bool(cache_image.info.props.is_pow2), cache_image.info.alt_tile,

                  // New image details
                  image_info.guest_address, image_info.guest_size,
                  vk::to_string(image_info.pixel_format), static_cast<int>(image_info.type),
                  image_info.size.width, image_info.size.height, image_info.size.depth,
                  image_info.pitch, image_info.resources.levels, image_info.resources.layers,
                  image_info.num_samples, static_cast<u32>(image_info.tile_mode),
                  image_info.num_bits, image_info.props.is_block, image_info.guest_size,
                  bool(image_info.props.is_pow2), image_info.alt_tile,

                  // Comparison
                  (image_info.pixel_format == cache_image.info.pixel_format),
                  (image_info.type == cache_image.info.type),
                  (image_info.tile_mode == cache_image.info.tile_mode),
                  (image_info.num_bits == cache_image.info.num_bits),
                  (image_info.BlockDim() == cache_image.info.BlockDim()),
                  (image_info.pitch == cache_image.info.pitch),
                  (image_info.props.is_pow2 == cache_image.info.props.is_pow2),
                  (image_info.alt_tile == cache_image.info.alt_tile),
                  (cache_image.info.resources <= image_info.resources),
                  cache_image.info.resources.levels, image_info.resources.levels,
                  (cache_image.info.guest_size <= image_info.guest_size), expected_size,

                  // Size ratios
                  static_cast<double>(image_info.guest_size) / expected_size,
                  static_cast<double>(image_info.guest_size) / cache_image.info.guest_size,

                  // Difference between actual and expected sizes with percentages
                  static_cast<s64>(cache_image.info.guest_size) - static_cast<s64>(expected_size),
                  (static_cast<double>(cache_image.info.guest_size) / expected_size - 1.0) * 100.0,

                  static_cast<s64>(image_info.guest_size) - static_cast<s64>(expected_size),
                  (static_cast<double>(image_info.guest_size) / expected_size - 1.0) * 100.0,

                  merged_image_id.index, static_cast<int>(binding), scheduler.CurrentTick(),
                  scheduler.CurrentTick() - cache_image.tick_accessed_last);

        UNREACHABLE_MSG("Encountered unresolvable image overlap with equal memory address.");
    }

    // Right overlap, the image requested is a possible subresource of the image from cache.
    if (image_info.guest_address > cache_image.info.guest_address) {
        if (auto mip = image_info.MipOf(cache_image.info); mip >= 0) {
            if (auto slice = image_info.SliceOf(cache_image.info, mip); slice >= 0) {
                return {cache_image_id, mip, slice};
            }
        }

        // Image isn't a subresource but a chance overlap.
        if (safe_to_delete) {
            FreeImage(cache_image_id);
        }

        return {{}, -1, -1};
    } else {
        // Left overlap, the image from cache is a possible subresource of the image requested
        if (auto mip = cache_image.info.MipOf(image_info); mip >= 0) {
            if (auto slice = cache_image.info.SliceOf(image_info, mip); slice >= 0) {
                // We have a larger image created and a separate one, representing a subres of it
                // bound as render target. In this case we need to rebind render target.
                if (cache_image.binding.is_target) {
                    if (merged_image_id) {
                        GetImage(merged_image_id).binding.is_target = 1u;
                    }

                    FreeImage(cache_image_id);
                    return {merged_image_id, -1, -1};
                }

                // If we don't have an allocated image, we create one here
                // Otherwise it's later created from guest memory and the GPU data is lost
                // And reads/writes go to different images.
                if (!merged_image_id) {
                    merged_image_id =
                        slot_images.Insert(instance, runtime, slot_image_views, image_info);
                    DbgProf::Count1(DbgProf::RegMerge);
                    RegisterImage(merged_image_id);
                    RefreshImage(slot_images[merged_image_id]);
                    TrackImage(merged_image_id);
                }
                auto& merged_image = slot_images[merged_image_id];
                runtime.CopyMip(&cache_image, &merged_image, mip, slice);
                FreeImage(cache_image_id);
            }
        }
    }

    return {merged_image_id, -1, -1};
}

ImageId TextureCache::ExpandImage(const ImageInfo& info, ImageId image_id) {
    const auto new_image_id = slot_images.Insert(instance, runtime, slot_image_views, info);
    DbgProf::Count1(DbgProf::RegExpand);
    RegisterImage(new_image_id);

    auto& src_image = slot_images[image_id];
    auto& new_image = slot_images[new_image_id];

    // Only carry over the old contents when they hold GPU-written data that guest memory lacks.
    // A CPU-dirty source is stale (e.g. a streamed texture rewritten in a reused pool slot);
    // copying it would overwrite the fresh upload with old data.
    const bool src_has_gpu_data = src_image.HasGpuValidData();

    RefreshImage(new_image);

    TrackImage(new_image_id);
    new_image.flags &= ~ImageFlagBits::Dirty;
    if (src_has_gpu_data) {
        runtime.CopyImage(&src_image, &new_image);
    }
    FreeImage(image_id);

    return new_image_id;
}

static void LogOverlapFailure(const ImageInfo& req, const Image& got, int view_mip,
                              int view_slice) {
    static std::mutex overlap_mutex;
    static std::unordered_map<u64, u32> overlap_counts;
    const auto& gi = got.info;
    u64 key = HashCombine(u64{req.guest_address}, u64{req.guest_size});
    key = HashCombine(key, u64{gi.guest_address});
    key = HashCombine(key, u64{gi.guest_size});
    key = HashCombine(key, u64{req.resources.levels});
    key = HashCombine(key, u64{req.resources.layers});
    u32 count;
    {
        std::scoped_lock lock{overlap_mutex};
        count = ++overlap_counts[key];
    }
    if (count != 1 && count % 256 != 0) {
        return;
    }
    const auto describe = [](const ImageInfo& i) {
        return fmt::format("addr={:#x} size={:#x} fmt={} type={} {}x{}x{} pitch={} levels={} "
                           "layers={} tile={}",
                           i.guest_address, i.guest_size, vk::to_string(i.pixel_format),
                           static_cast<u32>(i.type), i.size.width, i.size.height, i.size.depth,
                           i.pitch, i.resources.levels, i.resources.layers,
                           static_cast<u32>(i.tile_mode));
    };
    LOG_WARNING(Render_Vulkan,
                "Image overlap resolve failed count={} req[{}] got[{} bound={} target={} rt={} "
                "depth={}] view_mip={} view_slice={}",
                count, describe(req), describe(gi), got.binding.is_bound, got.binding.is_target,
                got.usage.render_target, got.usage.depth_target, view_mip, view_slice);
}

static u64 tex_alias_views = 0;
static u64 tex_alias_kept = 0;

static void LogTexAlias() {
    static auto last = std::chrono::steady_clock::now();
    static u64 last_total = 0;
    const u64 total = tex_alias_views + tex_alias_kept;
    if (total == last_total) {
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    if (now - last < std::chrono::seconds(10)) {
        return;
    }
    last = now;
    last_total = total;
    LOG_WARNING(Render_Vulkan, "TexAlias: served {} requests as views, 0 grows, {} kept both",
                tex_alias_views, tex_alias_kept);
}

static bool CanKeepBoth(const ImageInfo& req, const ImageInfo& cached) {
    return req.guest_address == cached.guest_address && req.tile_mode == cached.tile_mode &&
           req.pitch == cached.pitch && req.size.width == cached.size.width &&
           req.size.height == cached.size.height && req.size.depth == cached.size.depth &&
           req.num_bits == cached.num_bits && req.num_samples == cached.num_samples &&
           req.props.is_block == cached.props.is_block && !req.props.is_depth &&
           !cached.props.is_depth && req.type != AmdGpu::ImageType::Color3D &&
           cached.type != AmdGpu::ImageType::Color3D &&
           IsVulkanFormatCompatible(cached.pixel_format, req.pixel_format);
}

ImageId TextureCache::FindImage(ImageDesc& desc, bool exact_fmt) {
    const auto& info = desc.info;

    ASSERT(info.guest_address != 0);

    SmallVector<ImageId, 8> image_ids;
    ForEachImageInRegion(info.guest_address, info.guest_size,
                         [&](ImageId image_id, Image& image) { image_ids.push_back(image_id); });

    ImageId image_id{};

    ImageId subrect_source{};
    // Check for a perfect match first
    for (const auto& cache_id : image_ids) {
        auto& cache_image = slot_images[cache_id];
        if (cache_image.info.guest_address != info.guest_address) {
            continue;
        }
        if (desc.IsSubrectTexture(cache_image.info) && cache_image.HasGpuValidData()) {
            subrect_source = cache_id;
        }
        if (cache_image.info.guest_size != info.guest_size) {
            continue;
        }
        if (cache_image.info.size != info.size) {
            continue;
        }
        if (!IsVulkanFormatCompatible(cache_image.info.pixel_format, info.pixel_format) ||
            (cache_image.info.type != info.type && info.size != Extent3D{1, 1, 1})) {
            continue;
        }
        if (exact_fmt && info.pixel_format != cache_image.info.pixel_format) {
            continue;
        }
        image_id = cache_id;
    }

    if (!image_id) {
        image_id = subrect_source;
    }

    // Try to resolve overlaps (if any)
    int view_mip{-1};
    int view_slice{-1};
    if (!image_id) {
        for (const auto& cache_id : image_ids) {
            view_mip = -1;
            view_slice = -1;

            const auto& merged_info = image_id ? slot_images[image_id].info : info;
            auto [overlap_image_id, overlap_view_mip, overlap_view_slice] =
                ResolveOverlap(merged_info, desc.type, cache_id, image_id);
            if (overlap_image_id) {
                image_id = overlap_image_id;
                view_mip = overlap_view_mip;
                view_slice = overlap_view_slice;
            }
        }
    }

    if (image_id) {
        Image& image_resolved = slot_images[image_id];
        if (exact_fmt && info.pixel_format != image_resolved.info.pixel_format) {
            // Cannot reuse this image as we need the exact requested format.
            image_id = {};
        } else if (!image_resolved.info.resources.Contains(info.resources)) {
            if (CanKeepBoth(info, image_resolved.info) && view_mip <= 0 && view_slice <= 0) {
                ++tex_alias_kept;
                image_id = {};
            } else {
                LogOverlapFailure(info, image_resolved, view_mip, view_slice);
                FreeImage(image_id);
                image_id = {};
            }
        } else if (info.pixel_format != image_resolved.info.pixel_format) {
            ++tex_alias_views;
        }
    }
    LogTexAlias();
    // Create and register a new image
    if (!image_id) {
        image_id = slot_images.Insert(instance, runtime, slot_image_views, info);
        DbgProf::Count1(DbgProf::RegNew);
        RegisterImage(image_id);
    }

    Image& image = slot_images[image_id];
    image.tick_accessed_last = scheduler.CurrentTick();
    TouchImage(image);

    // If the image requested is a subresource of the image from cache record its location.
    if (view_mip > 0) {
        desc.view_info.range.base.level = view_mip;
    }
    if (view_slice > 0) {
        desc.view_info.range.base.layer = view_slice;
    }

    return image_id;
}

ImageId TextureCache::FindImageFromRange(VAddr address, size_t size, bool ensure_valid) {
    SmallVector<ImageId, 4> image_ids;
    ForEachImageWithAddress(address, [&](ImageId image_id, Image& image) {
        if (ensure_valid && !image.HasGpuValidData()) {
            return;
        }
        image_ids.push_back(image_id);
    });
    if (image_ids.size() == 1) {
        // Sometimes image size might not exactly match with requested buffer size
        // If we only found 1 candidate image use it without too many questions.
        Image& image = slot_images[image_ids[0]];
        TouchImage(image);
        return image_ids.back();
    }
    if (!image_ids.empty()) {
        for (s32 i = 0; i < image_ids.size(); ++i) {
            Image& image = slot_images[image_ids[i]];
            if (image.info.guest_size == size) {
                TouchImage(image);
                return image_ids[i];
            }
        }
        LOG_WARNING(Render_Vulkan,
                    "Failed to find exact image match for copy addr={:#x}, size={:#x}", address,
                    size);
    }
    return {};
}

ImageView& TextureCache::FindTexture(ImageId image_id, const ImageDesc& desc) {
    Image& image = slot_images[image_id];
    if (desc.type == BindingType::Storage) {
        image.flags |= ImageFlagBits::GpuModified;
        if (readback_linear_images && (!image.info.props.is_tiled || image.info.size.width <= 8) &&
            image.info.guest_address != 0) {
            std::unique_lock lk{download_images_mutex};
            download_images.emplace(image_id);
        }
    }
    UpdateImage(image_id, 1);
    return image.FindView(desc.view_info);
}

void TextureCache::RegisterMeta(VAddr address, MetaDataInfo info) {
    const auto it = surface_metas.find(address);
    if (it == surface_metas.end()) {
        surface_metas.emplace(address, info);
        return;
    }

    auto& registered = it->second;
    if (registered.type != info.type || registered.owner_uid != info.owner_uid) {
        registered = info;
        return;
    }

    // Preserve the current clear state when the same render target is rebound.
    registered.owner_id = info.owner_id;
    registered.num_samples = info.num_samples;
}

void TextureCache::UnregisterMeta(VAddr address, u64 owner_uid) {
    const auto it = surface_metas.find(address);
    if (it != surface_metas.end() && it->second.owner_uid == owner_uid) {
        surface_metas.erase(address);
    }
}

ImageView& TextureCache::FindRenderTarget(ImageId image_id, const ImageDesc& desc) {
    Image& image = slot_images[image_id];
    image.flags |= ImageFlagBits::GpuModified;
    if (readback_linear_images && (!image.info.props.is_tiled || image.info.size.width <= 8)) {
        std::unique_lock lk{download_images_mutex};
        download_images.emplace(image_id);
    }
    image.usage.render_target = 1u;
    UpdateImage(image_id, 2);

    // Register meta data for this color buffer
    const VAddr cmask_addr = desc.info.meta_info.cmask_addr;
    if (image.info.meta_info.cmask_addr != cmask_addr) {
        UnregisterMeta(image.info.meta_info.cmask_addr, image.image_uid);
        image.info.meta_info.cmask_addr = cmask_addr;
    }
    if (cmask_addr) {
        RegisterMeta(cmask_addr, MetaDataInfo{
                                     .type = MetaType::CMask,
                                     .owner_id = image_id,
                                     .owner_uid = image.image_uid,
                                     .num_samples = image.info.num_samples,
                                 });
    }

    const VAddr fmask_addr = desc.info.meta_info.fmask_addr;
    if (image.info.meta_info.fmask_addr != fmask_addr) {
        UnregisterMeta(image.info.meta_info.fmask_addr, image.image_uid);
        image.info.meta_info.fmask_addr = fmask_addr;
    }
    if (fmask_addr) {
        RegisterMeta(fmask_addr, MetaDataInfo{
                                     .type = MetaType::FMask,
                                     .owner_id = image_id,
                                     .owner_uid = image.image_uid,
                                     .num_samples = image.info.num_samples,
                                 });
    }

    return image.FindView(desc.view_info, false);
}

ImageView& TextureCache::FindDepthTarget(ImageId image_id, const ImageDesc& desc) {
    Image& image = slot_images[image_id];
    image.flags |= ImageFlagBits::GpuModified;
    image.usage.depth_target = 1u;
    UpdateImage(image_id, 3);

    // Register meta data for this depth buffer
    const VAddr htile_addr = desc.info.meta_info.htile_addr;
    if (image.info.meta_info.htile_addr != htile_addr) {
        UnregisterMeta(image.info.meta_info.htile_addr, image.image_uid);
        image.info.meta_info.htile_addr = htile_addr;
    }
    if (htile_addr) {
        RegisterMeta(htile_addr, MetaDataInfo{
                                     .type = MetaType::HTile,
                                     .owner_id = image_id,
                                     .owner_uid = image.image_uid,
                                     .num_samples = image.info.num_samples,
                                     .clear_mask = image.info.meta_info.htile_clear_mask,
                                 });
    }

    AssociateStencil(image_id, desc.info);

    return image.FindView(desc.view_info, false);
}

void TextureCache::AssociateStencil(ImageId depth_id, const ImageInfo& depth_info) {
    if (depth_info.stencil_addr == 0 || depth_info.stencil_addr == depth_info.guest_address ||
        !depth_info.props.has_stencil || depth_info.stencil_size == 0) {
        return;
    }
    ImageId stencil_id{};
    ForEachImageInRegion(
        depth_info.stencil_addr, depth_info.stencil_size, [&](ImageId image_id, Image& image) {
            if (image.info.guest_address != depth_info.stencil_addr) {
                return;
            }
            if (image.info.pixel_format == vk::Format::eUndefined ||
                Vulkan::LiverpoolToVK::IsFormatStencilCompatible(image.info.pixel_format)) {
                stencil_id = image_id;
            }
        });
    if (!stencil_id) {
        ImageInfo info{};
        info.guest_address = depth_info.stencil_addr;
        info.guest_size = depth_info.stencil_size;
        info.size = depth_info.size;
        stencil_id = slot_images.Insert(instance, runtime, slot_image_views, info);
        DbgProf::Count1(DbgProf::RegStencil);
        RegisterImage(stencil_id);
    }
    Image& stencil_image = slot_images[stencil_id];
    TouchImage(stencil_image);
    stencil_image.AssociateDepth(depth_id, slot_images[depth_id].image_uid);
}

void TextureCache::RefreshImage(Image& image) {
    if (False(image.flags & ImageFlagBits::Dirty) || image.info.num_samples > 1) {
        return;
    }

    RENDERER_TRACE;
    TRACE_HINT(fmt::format("{:x}:{:x}", image.info.guest_address, image.info.guest_size));

    if (True(image.flags & ImageFlagBits::MaybeCpuDirty) &&
        False(image.flags & ImageFlagBits::CpuDirty)) {
        // The image size should be less than page size to be considered MaybeCpuDirty
        // So this calculation should be very uncommon and reasonably fast
        // For now we'll just check up to 64 first pixels
        const auto addr = std::bit_cast<u8*>(image.info.guest_address);
        const u32 w = std::min(image.info.size.width, u32(8));
        const u32 h = std::min(image.info.size.height, u32(8));

        const u32 s_w = image.info.props.is_block ? Common::DivCeil(w, 4u) : w;
        const u32 s_h = image.info.props.is_block ? Common::DivCeil(h, 4u) : h;
        const u32 size = s_w * s_h * (image.info.num_bits / 8);
        const u64 hash = XXH3_64bits(addr, size);
        if (image.cpu_hash == hash) {
            if (DbgProf::HashLog::Enabled()) {
                auto& st = DbgProf::HashLog::Get();
                std::scoped_lock lk{st.mutex};
                st.entries[{image.info.guest_address, image.info.guest_size}].maybe_same++;
            }
            image.flags &= ~ImageFlagBits::MaybeCpuDirty;
            return;
        }
        image.cpu_hash = hash;
    }

    if (DbgProf::HashLog::Enabled()) {
        auto& st = DbgProf::HashLog::Get();
        std::scoped_lock lk{st.mutex};
        auto& e = st.entries[{image.info.guest_address, image.info.guest_size}];
        e.refreshes++;
        e.flag_combo[static_cast<u32>(image.flags) & 7]++;
        e.caller[refresh_caller & 3]++;
        if (True(image.flags & ImageFlagBits::MaybeCpuDirty) &&
            False(image.flags & ImageFlagBits::CpuDirty)) {
            e.maybe_path++;
        }
    }
    static const bool keep_gpu_hash = [] {
        const char* v = std::getenv("SHADPS4_KEEP_GPU_HASH");
        return v && std::string_view(v) == "1";
    }();
    if (!keep_gpu_hash ||
        True(image.flags & (ImageFlagBits::CpuDirty | ImageFlagBits::MaybeCpuDirty))) {
        image.gpu_hash = 0;
        if (image.gpu_hash_deferred) {
            image.gpu_hash_deferred = false;
            gpu_hash_stats.dropped.fetch_add(1, std::memory_order_relaxed);
        }
    } else if (image.gpu_hash != 0 && DbgProf::HashLog::CheckEnabled()) {
        if (!VerifyGpuHash(image, "keep")) {
            image.gpu_hash = 0;
        }
    }

    const u32 num_layers = image.info.resources.layers;
    const u32 num_mips = image.info.resources.levels;

    SmallVector<vk::BufferImageCopy, 14> image_copies;
    for (u32 m = 0; m < num_mips; m++) {
        const u32 width = std::max(image.info.size.width >> m, 1u);
        const u32 height = std::max(image.info.size.height >> m, 1u);
        const u32 depth =
            image.info.props.is_volume ? std::max(image.info.size.depth >> m, 1u) : 1u;
        const auto [mip_size, mip_pitch, mip_height, mip_offset] = image.info.mips_layout[m];
        const u32 extent_width = mip_pitch ? std::min<u32>(mip_pitch, width) : width;
        const u32 extent_height = mip_height ? std::min<u32>(mip_height, height) : height;
        image_copies.push_back({
            .bufferOffset = mip_offset,
            .bufferRowLength = mip_pitch,
            .bufferImageHeight = mip_height,
            .imageSubresource{
                .aspectMask = image.aspect_mask & ~vk::ImageAspectFlagBits::eStencil,
                .mipLevel = m,
                .baseArrayLayer = 0,
                .layerCount = num_layers,
            },
            .imageOffset = {0, 0, 0},
            .imageExtent = {extent_width, extent_height, depth},
        });
    }

    if (image_copies.empty()) {
        image.flags &= ~ImageFlagBits::Dirty;
        return;
    }

    scheduler.EndRendering();

    const auto [in_buffer, in_offset] =
        buffer_cache.ObtainBufferForImage(image.info.guest_address, image.info.guest_size);
    const auto [buffer, offset] = tile_manager.DetileImage(in_buffer, in_offset, image.info);
    for (auto& copy : image_copies) {
        copy.bufferOffset += offset;
    }

    runtime.UploadImage(&image, buffer, image_copies);
}

vk::Sampler TextureCache::GetSampler(const AmdGpu::Sampler& sharp,
                                     AmdGpu::BorderColorBuffer border_color_base,
                                     const bool is_depth) {
    // Compare and plain uses of one S# need separate samplers.
    const u64 hash = HashCombine(XXH3_64bits(&sharp, sizeof(sharp)), is_depth);
    const auto [it, new_sampler] = samplers.try_emplace(hash);
    if (new_sampler) {
        it->second = slot_samplers.Insert(instance, sharp, border_color_base, is_depth);
        Sampler& sampler = slot_samplers[it->second];
        sampler.hash = hash;
        sampler_lru_cache.Insert(sampler, gc_tick);
    }

    Sampler& sampler = slot_samplers[it->second];
    sampler_lru_cache.Touch(sampler, gc_tick);
    return sampler.Handle();
}

void TextureCache::RegisterImage(ImageId image_id) {
    ++epoch;
    ++epoch_sources[0];
    LogEvent(slot_images[image_id].info.guest_address,
             slot_images[image_id].info.guest_address + std::max<u64>(slot_images[image_id].info.guest_size, 1));
    BumpBucketEpochs(slot_images[image_id].info.guest_address, slot_images[image_id].info.guest_size);
    Image& image = slot_images[image_id];
    ASSERT_MSG(False(image.flags & ImageFlagBits::Registered),
               "Trying to register an already registered image");
    image.flags |= ImageFlagBits::Registered;
    image.memory_usage_counter = &total_used_memory;
    total_used_memory += Common::AlignUp(image.SizeBytes(), 1024);
    VideoCore::MemStats::image_bytes.fetch_add(Common::AlignUp(image.SizeBytes(), 1024),
                                               std::memory_order_relaxed);
    VideoCore::MemStats::image_count.fetch_add(1, std::memory_order_relaxed);
    image_lru_cache.Insert(image, gc_tick);
    const auto& info = image.info;
    ASSERT_MSG((info.guest_address & 0xff) == 0, "Trying to register an unaligned image");
    ForEachPage(info.guest_address, info.guest_size, [this, image_id, info](u64 page) {
        page_table[page].entries.emplace_back(BucketEntry{
            .key = u32(info.guest_address >> 8),
            .size = info.guest_size,
            .id = image_id,
        });
    });
}

void TextureCache::UnregisterImage(ImageId image_id) {
    ++epoch;
    ++epoch_sources[1];
    LogEvent(slot_images[image_id].info.guest_address,
             slot_images[image_id].info.guest_address + std::max<u64>(slot_images[image_id].info.guest_size, 1));
    BumpBucketEpochs(slot_images[image_id].info.guest_address, slot_images[image_id].info.guest_size);
    Image& image = slot_images[image_id];
    ASSERT_MSG(True(image.flags & ImageFlagBits::Registered),
               "Trying to unregister an already unregistered image");
    image.flags &= ~ImageFlagBits::Registered;
    image.memory_usage_counter = nullptr;
    image_lru_cache.Free(image);
    total_used_memory -= Common::AlignUp(image.SizeBytes(), 1024);
    VideoCore::MemStats::image_bytes.fetch_sub(Common::AlignUp(image.SizeBytes(), 1024),
                                               std::memory_order_relaxed);
    VideoCore::MemStats::image_count.fetch_sub(1, std::memory_order_relaxed);
    ForEachPage(image.info.guest_address, image.info.guest_size, [this, image_id](u64 page) {
        const auto page_it = page_table.find(page);
        ASSERT_MSG(page_it, "Unregistering unregistered page={:#x}", page << Traits::PAGE_BITS);
        auto& entries = page_it->entries;
        const auto vector_it = std::ranges::find(entries, image_id, &BucketEntry::id);
        ASSERT_MSG(vector_it != entries.end(), "Unregistering unregistered image in page={:#x}",
                   page << Traits::PAGE_BITS);
        entries.erase(vector_it);
    });
}

void TextureCache::TrackImage(ImageId image_id) {
    auto& image = slot_images[image_id];
    if (False(image.flags & ImageFlagBits::Registered)) {
        return;
    }
    const auto image_begin = image.info.guest_address;
    const auto image_end = image.info.guest_address + image.info.guest_size;
    if (image_begin == image.track_addr && image_end == image.track_addr_end) {
        return;
    }

    std::scoped_lock lk{image.mutex};
    if (image.IsUntracked()) {
        page_manager.UpdatePageWatchers(image_begin, image.info.guest_size, PageOp::Track);
    } else {
        if (image_begin < image.track_addr) {
            page_manager.UpdatePageWatchers(image_begin, image.track_addr - image_begin,
                                            PageOp::Track);
        }
        if (image.track_addr_end < image_end) {
            page_manager.UpdatePageWatchers(image.track_addr_end, image_end - image.track_addr_end,
                                            PageOp::Track);
        }
    }
    image.track_addr = image_begin;
    image.track_addr_end = image_end;
    MarkDirtyIfEdgesModified(image);
    image.head_hash = 0;
    image.tail_hash = 0;
}

void TextureCache::UntrackImage(ImageId image_id) {
    auto& image = slot_images[image_id];
    if (image.IsUntracked()) {
        return;
    }
    const auto addr = image.track_addr;
    const auto size = image.track_addr_end - image.track_addr;
    if (size != 0) {
        page_manager.UpdatePageWatchers(addr, size, PageOp::Untrack);
    }
    image.track_addr = 0;
    image.track_addr_end = 0;
}

void TextureCache::UntrackImageHead(ImageId image_id) {
    auto& image = slot_images[image_id];
    const auto image_begin = image.info.guest_address;
    if (image.IsUntracked() || image_begin < image.track_addr) {
        return;
    }
    const auto addr = page_manager.GetNextPageAddr(image_begin);
    const auto size = addr - image_begin;
    image.head_hash = HashBackingMemory(image_begin, size);
    page_manager.UpdatePageWatchers(image_begin, size, PageOp::Untrack);

    image.track_addr = addr;
    if (image.track_addr == image.track_addr_end) {
        // This image spans only 2 pages and both are modified,
        // but the image itself was not directly affected.
        // Cehck its hash later.
        MarkAsMaybeDirty(image_id, image);
    }
}

void TextureCache::UntrackImageTail(ImageId image_id) {
    auto& image = slot_images[image_id];
    const auto image_end = image.info.guest_address + image.info.guest_size;
    if (image.IsUntracked() || image.track_addr_end < image_end) {
        return;
    }
    ASSERT(image.track_addr_end != 0);
    const auto addr = page_manager.GetPageAddr(image_end);
    const auto size = image_end - addr;
    image.tail_hash = HashBackingMemory(addr, size);
    image.track_addr_end = addr;
    if (image.track_addr == image.track_addr_end) {
        // This image spans only 2 pages and both are modified,
        // but the image itself was not directly affected.
        // Cehck its hash later.
        MarkAsMaybeDirty(image_id, image);
    }
    page_manager.UpdatePageWatchers(addr, size, PageOp::Untrack);
}

void TextureCache::MarkDirtyIfEdgesModified(Image& image) {
    const auto image_begin = image.info.guest_address;
    const auto image_end = image.info.guest_address + image.info.guest_size;
    if (image.head_hash != 0) {
        const auto head_end = page_manager.GetNextPageAddr(image_begin);
        if (HashBackingMemory(image_begin, head_end - image_begin) != image.head_hash) {
            image.flags |= ImageFlagBits::CpuDirty;
        }
    }
    if (image.tail_hash != 0) {
        const auto tail_begin = page_manager.GetPageAddr(image_end);
        if (HashBackingMemory(tail_begin, image_end - tail_begin) != image.tail_hash) {
            image.flags |= ImageFlagBits::CpuDirty;
        }
    }
}

static u32 SampleSystemPressure() {
    static const u64 pressure_mib = []() -> u64 {
        const char* toggle = std::getenv("SHADPS4_GC_PRESSURE");
        if (toggle && std::string_view{toggle} == "0") {
            LOG_WARNING(Render_Vulkan, "GcPressure: active=0 (SHADPS4_GC_PRESSURE)");
            return 0;
        }
        u64 limit = 4096;
        if (const char* env = std::getenv("SHADPS4_GC_FREE_MB"); env && env[0] != '\0') {
            char* end = nullptr;
            const long long parsed = std::strtoll(env, &end, 10);
            if (end != env && *end == '\0' && parsed >= 256 && parsed <= 1048576) {
                limit = static_cast<u64>(parsed);
            } else {
                LOG_WARNING(Render_Vulkan,
                            "GcPressure: SHADPS4_GC_FREE_MB='{}' invalid (256..1048576), using {}",
                            env, limit);
            }
        }
        LOG_WARNING(Render_Vulkan, "GcPressure: active=1 pressure_mib={} critical_mib={}", limit,
                    limit / 2);
        return limit;
    }();
    if (pressure_mib == 0) {
        return 0;
    }
    static std::chrono::steady_clock::time_point sampled{};
    const auto now = std::chrono::steady_clock::now();
    if (now - sampled < std::chrono::seconds{1}) {
        return 0;
    }
    sampled = now;
#ifdef __APPLE__
    static const mach_port_t host = mach_host_self();
    vm_statistics64_data_t vm{};
    mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
    const kern_return_t result =
        host_statistics64(host, HOST_VM_INFO64, reinterpret_cast<host_info64_t>(&vm), &count);
    const u64 page = static_cast<u64>(vm_kernel_page_size);
    const u64 available =
        (u64(vm.free_count) + u64(vm.inactive_count) + u64(vm.purgeable_count)) * page;
    if (result != KERN_SUCCESS || available == 0) {
        static bool logged = false;
        if (!logged) {
            logged = true;
            LOG_WARNING(Render_Vulkan,
                        "GcPressure: host_statistics64 failed result={}, pressure GC inactive",
                        result);
        }
        return 0;
    }
    VideoCore::MemStats::system_available_bytes.store(available, std::memory_order_relaxed);
    const u64 available_mib = available >> 20;
    return available_mib < pressure_mib / 2 ? 2 : available_mib < pressure_mib ? 1 : 0;
#else
    return 0;
#endif
}

void TextureCache::GarbageCollectImages() {
    if (instance.CanReportMemoryUsage()) {
        const auto now = std::chrono::steady_clock::now();
        const bool publish_usage = now - gc_usage_queried >= std::chrono::seconds{1};
        if (!gc_image_mode || publish_usage) {
            const u64 device_usage = instance.GetDeviceMemoryUsage();
            if (!gc_image_mode) {
                total_used_memory = device_usage;
            }
            if (publish_usage) {
                gc_usage_queried = now;
                VideoCore::MemStats::gc_device_usage.store(device_usage,
                                                           std::memory_order_relaxed);
            }
        }
    }
    VideoCore::MemStats::gc_seen_usage.store(total_used_memory, std::memory_order_relaxed);
    constexpr u64 MinSystemGcAge = 64;
    const u32 sampled_level = SampleSystemPressure();
    const u32 system_level = gc_tick >= MinSystemGcAge ? sampled_level : 0;
    const bool over_budget = total_used_memory >= trigger_gc_memory;
    if (!over_budget && system_level == 0) {
        return;
    }
    const u64 used_before = total_used_memory;
    u64 freed_count = 0;
    bool pressured = false;
    bool aggresive = false;
    u64 ticks_to_destroy = 0;
    size_t num_deletions = 0;
    boost::container::small_vector<ImageId, 8> download_queue;
    boost::container::small_vector<ImageId, 8> maybe_download;

    const auto configure = [&](bool allow_aggressive) {
        pressured = total_used_memory >= pressure_gc_memory;
        aggresive = allow_aggressive && total_used_memory >= critical_gc_memory;
        ticks_to_destroy = aggresive ? 160 : pressured ? 80 : 16;
        ticks_to_destroy = std::min(ticks_to_destroy, gc_tick);
        num_deletions = aggresive ? 40 : pressured ? 20 : 10;
        if (system_level != 0 && !pressured) {
            const u64 system_age = over_budget || system_level == 2 ? 16 : MinSystemGcAge;
            ticks_to_destroy = std::min(system_age, gc_tick);
            num_deletions = system_level == 2 ? 40 : 20;
        }
    };
    const auto clean_up = [&](Image& image) {
        if (num_deletions == 0) {
            return true;
        }
        if (image.binding.is_bound || image.binding.is_target) {
            return false;
        }
        // An edge write means the guest reused the memory, so the image is freed without download.
        MarkDirtyIfEdgesModified(image);
        const bool download = image.HasGpuValidData();
        if (download && (!pressured || !image.CanBeDownloaded())) {
            return false;
        }
        --num_deletions;
        ++freed_count;
        VideoCore::MemStats::gc_freed.fetch_add(1, std::memory_order_relaxed);
        const auto image_id = slot_images.GetSlotId(image);
        if (download) {
            UntrackImage(image_id);
            DbgProf::Count1(DbgProf::UnregGc);
            UnregisterImage(image_id);
            if (image.gpu_hash != 0) {
                buffer_cache.ReadMemory(image.info.guest_address, image.info.guest_size, false,
                                        true, true);
                maybe_download.push_back(image_id);
            } else {
                download_queue.push_back(image_id);
            }
        } else {
            FreeImage(image_id);
        }
        if (total_used_memory < critical_gc_memory) {
            if (aggresive) {
                num_deletions >>= 2;
                aggresive = false;
                return false;
            }
            if (pressured && total_used_memory < pressure_gc_memory) {
                num_deletions >>= 1;
                pressured = false;
            }
        }
        return false;
    };

    // Try to remove anything old enough and not high priority.
    configure(false);
    image_lru_cache.ForEachItemBelow(gc_tick - ticks_to_destroy, clean_up);

    if (total_used_memory >= critical_gc_memory) {
        // If we are still over the critical limit, run an aggressive GC
        configure(true);
        image_lru_cache.ForEachItemBelow(gc_tick - ticks_to_destroy, clean_up);
    }

    if (!maybe_download.empty()) {
        // wait for memory reads to finish
        DbgWatchdog::Mark(DbgWatchdog::Slot::Gpu, "readback:tex");
        scheduler.Finish();
        scheduler.PopPendingOperations();

        for (const auto& image_id : maybe_download) {
            const auto& image = slot_images[image_id];
            const u64 hash = HashBackingMemory(image.info.guest_address, image.info.guest_size);
            if (image.gpu_hash == hash) {
                download_queue.push_back(image_id);
            } else {
                DeleteImage(image_id);
            }
        }
    }

    for (const auto& image_id : download_queue) {
        buffer_cache.ReadEdgeImagePages(slot_images[image_id]);
    }
    for (const auto& image_id : download_queue) {
        DownloadImageMemory(image_id, DownloadMemoryFlags::DiscardBufferCache);
    }
    VideoCore::MemStats::gc_downloads.fetch_add(download_queue.size(), std::memory_order_relaxed);

    if (!download_queue.empty()) {
        // We need to make downloads synchronous. It is possible that the contents
        // of the image are requested before they are downloaded in which case
        // outdated buffer cache contents are used instead.
        DbgWatchdog::Mark(DbgWatchdog::Slot::Gpu, "readback:tex");
        scheduler.Finish();
        scheduler.PopPendingOperations();
    }

    for (const auto& image_id : download_queue) {
        DeleteImage(image_id);
    }

    if (system_level != 0) {
        LOG_WARNING(Render_Vulkan,
                    "GcPressure: level={} available_mib={} freed={} freed_mib={} image_mib={}",
                    system_level,
                    VideoCore::MemStats::system_available_bytes.load(std::memory_order_relaxed) >>
                        20,
                    freed_count,
                    used_before > total_used_memory ? (used_before - total_used_memory) >> 20 : 0,
                    total_used_memory >> 20);
    }
}

void TextureCache::GarbageCollectSamplers() {
    total_used_samplers = samplers.size();
    if (total_used_samplers < trigger_gc_samplers) {
        return;
    }
    bool pressured = false;
    bool aggresive = false;
    u64 ticks_to_destroy = 0;
    size_t num_deletions = 0;

    const auto configure = [&](bool allow_aggressive) {
        pressured = total_used_samplers >= pressure_gc_samplers;
        aggresive = allow_aggressive && total_used_samplers >= critical_gc_samplers;
        ticks_to_destroy = aggresive ? 160 : pressured ? 80 : 16;
        ticks_to_destroy = std::min(ticks_to_destroy, gc_tick);
        num_deletions = aggresive ? 40 : pressured ? 20 : 10;
    };
    const auto clean_up = [&](Sampler& sampler) {
        if (num_deletions == 0) {
            return true;
        }
        --num_deletions;
        sampler_lru_cache.Free(sampler);
        samplers.erase(sampler.hash);
        const auto sampler_id = slot_samplers.GetSlotId(sampler);
        slot_samplers.Erase(sampler_id);
        return false;
    };

    // Try to remove anything old enough and not high priority.
    configure(false);
    sampler_lru_cache.ForEachItemBelow(gc_tick - ticks_to_destroy, clean_up);

    if (total_used_samplers >= critical_gc_samplers) {
        // If we are still over the critical limit, run an aggressive GC
        configure(true);
        sampler_lru_cache.ForEachItemBelow(gc_tick - ticks_to_destroy, clean_up);
    }
}

void TextureCache::RunGarbageCollector() {
    GarbageCollectImages();
    GarbageCollectSamplers();
    ++gc_tick;
}

void TextureCache::TouchImage(Image& image) {
    image_lru_cache.Touch(image, gc_tick);
}

void TextureCache::DeleteImage(ImageId image_id) {
    Image& image = slot_images[image_id];
    ASSERT_MSG(image.IsUntracked(), "Image was not untracked");
    ASSERT_MSG(False(image.flags & ImageFlagBits::Registered), "Image was not unregistered");

    // Remove any registered meta areas.
    const auto& meta_info = image.info.meta_info;
    if (meta_info.cmask_addr) {
        UnregisterMeta(meta_info.cmask_addr, image.image_uid);
    }
    if (meta_info.fmask_addr) {
        UnregisterMeta(meta_info.fmask_addr, image.image_uid);
    }
    if (meta_info.htile_addr) {
        UnregisterMeta(meta_info.htile_addr, image.image_uid);
    }

    {
        std::unique_lock lk{download_images_mutex};
        if (download_images.contains(image_id)) {
            download_images.erase(image_id);
        }
    }

    // Reclaim image and any image views it references.
    scheduler.DeferOperation([this, image_id] {
        Image& image = slot_images[image_id];
        for (auto& backing : image.backing_images) {
            for (const ImageViewId image_view_id : backing.image_view_ids) {
                slot_image_views.Erase(image_view_id);
            }
        }
        slot_images.Erase(image_id);
    });
}

} // namespace VideoCore
