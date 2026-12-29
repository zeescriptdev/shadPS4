// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <deque>
#include <map>
#include <tuple>
#include "common/recursive_lock.h"
#include "common/sx_lock.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/page_manager.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/texture_cache/texture_cache.h"

namespace AmdGpu {
struct Liverpool;
}

namespace Core {
class MemoryManager;
}

namespace Vulkan {

class GraphicsPipeline;
class Runtime;

class Rasterizer {
public:
    explicit Rasterizer(const Instance& instance, Scheduler& scheduler, Runtime& runtime,
                        AmdGpu::Liverpool* liverpool);
    ~Rasterizer();

    [[nodiscard]] Scheduler& GetScheduler() noexcept {
        return scheduler;
    }

    [[nodiscard]] Runtime& GetRuntime() noexcept {
        return runtime;
    }

    [[nodiscard]] VideoCore::BufferCache& GetBufferCache() noexcept {
        return buffer_cache;
    }

    [[nodiscard]] VideoCore::TextureCache& GetTextureCache() noexcept {
        return texture_cache;
    }

    void Draw(bool is_indexed, u32 index_offset = 0);
    void DrawIndirect(bool is_indexed, VAddr arg_address, u32 offset, u32 size, u32 max_count,
                      VAddr count_address, u16 vertex_sgpr_offset, u16 instance_sgpr_offset);

    void DispatchDirect();
    void DispatchIndirect(VAddr address, u32 offset, u32 size);

    void ScopeMarker(fmt::string_view fmt, fmt::format_args args, auto&& func) {
        if (host_markers_enabled) {
            ScopeMarkerBegin(fmt::vformat(fmt, args));
            func();
            ScopeMarkerEnd();
        } else {
            func();
        }
    }

    void ScopeMarkerBegin(const std::string_view& str, bool from_guest = false);
    void ScopeMarkerEnd(bool from_guest = false);
    void ScopedMarkerInsert(const std::string_view& str, bool from_guest = false);
    void ScopedMarkerInsertColor(const std::string_view& str, const u32 color,
                                 bool from_guest = false);

    void FillBuffer(VAddr address, u32 num_bytes, u32 value, bool is_gds);
    void CopyBuffer(VAddr dst, VAddr src, u32 num_bytes, bool dst_gds, bool src_gds);
    u32 ReadDataFromGds(u32 gsd_offset);
    bool InvalidateMemory(VAddr addr, u64 size, bool assume_locks = false);
    bool ReadMemory(VAddr addr, u64 size, bool assume_locks = false);
    bool IsMapped(VAddr addr, u64 size);
    u64 MappedSize(VAddr addr, u64 size);
    u64 MappedExtent(VAddr addr, u64 size);
    std::pair<u64, u64> MappedSizeAndExtent(VAddr addr, u64 size);
    void DebugLogMappedClamp(const Shader::Info& stage, VAddr base, u64 vsharp_size,
                             u64 clamped, u64 extent);
    void MapMemory(VAddr addr, u64 size);
    void RegisterMemory(VAddr addr, u64 size);
    void UnmapMemory(VAddr addr, u64 size);

    u64 Flush();
    void Finish();
    void OnSubmit();
    void DebugDumpTables(const std::string& dir);
    void DebugProbeIndexBuffer(const Shader::Info& stage);
    void OnFence();
    void OnGuestCsSync(u32 kind);

    PipelineCache& GetPipelineCache() {
        return pipeline_cache;
    }

    template <typename Func>
    void ForEachMappedRangeInRange(VAddr addr, u64 size, Func&& func) {
        const auto range = decltype(mapped_ranges)::interval_type::right_open(addr, addr + size);
        Common::RecursiveSharedLock lock{mapped_ranges_mutex};
        const auto [begin, end] = mapped_ranges.equal_range(range);
        for (auto it = begin; it != end; ++it) {
            func(*it & range);
        }
    }

    std::thread::id GetGpuCommandProcessorThread();
#ifdef __linux__
    u32 GetGpuCommandProcessorThreadId();
#endif

private:
    void PrepareRenderState(const GraphicsPipeline* pipeline);
    RenderState BeginRendering(const GraphicsPipeline* pipeline);
    void Resolve();
    void DepthStencilCopy(bool is_depth, bool is_stencil);
    void EliminateFastClear();

    void UpdateDynamicState(const GraphicsPipeline* pipeline, bool is_indexed) const;
    void UpdateViewportScissorState() const;
    void UpdateDepthStencilState() const;
    void UpdatePrimitiveState(bool is_indexed) const;
    void UpdateRasterizationState() const;
    void UpdateColorBlendingState(const GraphicsPipeline* pipeline) const;

    bool FilterDraw();

    void BindBuffers(const Shader::Info& stage, Shader::Backend::Bindings& binding,
                     Shader::PushData& push_data);
    void PrepareTextures(const Shader::Info& stage, Shader::Backend::Bindings& binding,
                         u32& num_images);
    void BindTextures(u32 num_images);
    bool BindResources(const Pipeline* pipeline);

    void BindVertexBuffers(const GraphicsPipeline* pipeline);
    void BindIndexBuffer(u32 index_offset = 0, bool is_indirect = false);

    struct DirectDraw {
        u32 count;
        u32 instances;
        u32 first;
        s32 vertex_offset;
        u32 first_instance;
    };
    enum class IndirectMode : u32 {
        Indirect,
        Direct,
        Skip,
        IndirectExact,
    };
    IndirectMode ReadIndirectArgs(bool is_indexed, VAddr args, u32 stride, u32 max_count,
                                  VAddr count_address);
    bool HasPendingTargetClear() const;
    std::vector<DirectDraw> direct_draws;
    std::vector<u8> indirect_scratch;
    u32 indirect_exact_count{};

    void ResetBindings(bool is_compute);

    void FlushPeriodically();

    bool IsComputeMetaClear(const Pipeline* pipeline);
    bool IsComputeImageCopy(const Pipeline* pipeline);
    bool IsComputeImageClear(const Pipeline* pipeline);

private:
    friend class VideoCore::BufferCache;
    friend class Xray;

    const Instance& instance;
    Scheduler& scheduler;
    Runtime& runtime;
    VideoCore::PageManager page_manager;
    VideoCore::BufferCache buffer_cache;
    VideoCore::TextureCache texture_cache;
    AmdGpu::Liverpool* liverpool;
    Core::MemoryManager* memory;
    boost::icl::interval_set<VAddr> mapped_ranges;
    Common::SxLock mapped_ranges_mutex;
    std::atomic<u64> mapped_generation{1};
    struct MappedCacheEntry {
        VAddr addr{};
        u64 size{};
        u64 generation{};
        u64 clamped{};
        u64 extent{};
    };
    std::array<MappedCacheEntry, 1024> mapped_cache{};
    PipelineCache pipeline_cache;
    const bool host_markers_enabled;
    const bool guest_markers_enabled;
    const u32 submit_draw_interval;
    u64 last_submit_tick{};
    u32 draws_since_submit{};

    struct ImageBinding {
        VideoCore::ImageId image_id;
        VideoCore::TextureCache::ImageDesc desc;
    };
    std::vector<ImageBinding> image_bindings;

    void ResolveImageBinding(const Shader::Info& stage, const Shader::ImageResource& image_desc,
                             u32 image_idx, u32 i, const AmdGpu::Image& representative,
                             ImageBinding& out);
    void RefreshBoundImages(std::span<ImageBinding> bindings);
    vk::DescriptorImageInfo MakeImageInfo(ImageBinding& binding, bool table_image);
    vk::DescriptorSet AcquireTableSet(const Shader::Info& stage,
                                      const Shader::ImageResource& image_desc);

    struct StageImageWrites {
        u32 first_image_binding;
        u32 first_set_write;
        u32 num_set_writes;
    };
    boost::container::static_vector<StageImageWrites, Shader::MaxStageTypes> stage_image_writes;

    std::array<ImageBinding, AmdGpu::NUM_COLOR_BUFFERS> cb_descs;
    ImageBinding db_desc;

    std::vector<vk::DescriptorImageInfo> image_infos;
    using TableKey = std::tuple<u64, u64, u32, u32, u32, u32, u32, u32, u32>;
    struct TableSlot {
        VideoCore::ImageId image_id{};
        u64 image_uid{};
        VAddr image_begin{};
        VAddr image_end{};
        VAddr desc_begin{};
        VAddr desc_end{};
        vk::ImageView view{};
        vk::ImageLayout layout{vk::ImageLayout::eGeneral};
    };
    struct ResolvedTable {
        vk::DescriptorSet set{};
        u32 count{};
        u64 generation{~0ull};
        u64 frame{~0ull};
        u64 texture_epoch{~0ull};
        u64 layout_epoch{~0ull};
        u64 event_position{};
        u64 layout_position{};
        VAddr range_lo{~VAddr{0}};
        VAddr range_hi{0};
        std::vector<std::pair<VAddr, VAddr>> ranges;
        absl::flat_hash_set<u64> image_uids;
        std::vector<VideoCore::ImageId> images;
        absl::flat_hash_set<VideoCore::ImageId> image_set;
        u64 dirty_position{};
        std::unique_ptr<VideoCore::Buffer> data;
        u64 data_generation{~0ull};
        std::vector<TableSlot> slots;
        std::vector<u32> records;
        std::tuple<u32, bool, u32> representative{};
        bool slots_valid{};
    };
    enum class TableUpdate : u32 {
        Full,
        Kept,
        Rewrite,
    };
    TableSlot MakeTableSlot(ImageBinding& entry);
    TableUpdate UpdateTableSlots(const Shader::Info& stage,
                                 const Shader::ImageResource& image_desc, ResolvedTable& resolved,
                                 const AmdGpu::Image& representative, u32 extent);
    void IndexTableSlots(ResolvedTable& resolved);
    std::unique_ptr<VideoCore::Buffer> AcquireTableRecords(u64 bytes);
    struct PendingTableFree {
        u64 tick;
        u32 count;
        vk::DescriptorSet set;
    };
    std::map<TableKey, ResolvedTable> resolved_tables;
    std::deque<PendingTableFree> pending_table_frees;
    struct PendingTableBuffer {
        u64 tick;
        std::unique_ptr<VideoCore::Buffer> buffer;
    };
    std::deque<PendingTableBuffer> pending_table_buffers;
    std::vector<std::unique_ptr<VideoCore::Buffer>> free_table_buffers;
    std::vector<std::pair<VAddr, VAddr>> table_events;
    std::vector<u64> table_layout_uids;
    std::vector<VideoCore::ImageId> table_dirty_ids;
    std::vector<u8> table_redo;
    std::vector<u32> table_redo_list;
    std::vector<ImageBinding> table_entries;
    std::vector<vk::DescriptorImageInfo> table_infos;
    boost::container::small_vector<vk::DescriptorSet, 4> table_sets;
    u64 dbg_table_resolves{};
    boost::container::static_vector<vk::DescriptorBufferInfo, Shader::NUM_BUFFERS> buffer_infos;

    struct BoundBuffer {
        const VideoCore::Buffer* buffer;
        u64 offset;
        u32 size;
        vk::AccessFlags2 src_access;
    };
    std::vector<BoundBuffer> bound_buffers;
    std::vector<VideoCore::ImageId> bound_images;

    u32 set_write_index{};
    Pipeline::DescriptorWrites set_writes;
    Shader::PushData push_data;

    bool attachment_feedback_loop{};
    bool needs_barrier{};
    bool cs_sync_pending{};
    bool cs_dispatched_since_sync{};

    void ApplyGuestCsSync();
};

} // namespace Vulkan
