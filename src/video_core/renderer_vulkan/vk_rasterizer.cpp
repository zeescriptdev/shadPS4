// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "video_core/buffer_cache/mem_stats.h"
#ifdef __APPLE__
#include <mach/mach.h>
#include <sys/sysctl.h>
#endif
#include "common/debug.h"
#include "core/debug_state.h"
#include "core/emulator_settings.h"
#include "core/memory/kernel.h"
#include "shader_recompiler/resource.h"
#include "shader_recompiler/runtime_info.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/renderer_vulkan/vk_breadcrumb.h"
#include "video_core/renderer_vulkan/liverpool_to_vk.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"
#include <optional>
#include "video_core/dbg_prof.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_hle.h"
#include "video_core/renderer_vulkan/vk_xray.h"
#include "video_core/texture_cache/image_view.h"
#include "video_core/texture_cache/texture_cache.h"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <vulkan/vulkan_format_traits.hpp>

namespace Vulkan {

static Shader::PushData MakeUserData(const AmdGpu::Regs& regs) {
    // TODO(roamic): Add support for multiple viewports and geometry shaders when ViewportIndex
    // is encountered and implemented in the recompiler.
    Shader::PushData push_data{};
    push_data.xoffset = regs.viewport_control.xoffset_enable ? regs.viewports[0].xoffset : 0.f;
    push_data.xscale = regs.viewport_control.xscale_enable ? regs.viewports[0].xscale : 1.f;
    push_data.yoffset = regs.viewport_control.yoffset_enable ? regs.viewports[0].yoffset : 0.f;
    push_data.yscale = regs.viewport_control.yscale_enable ? regs.viewports[0].yscale : 1.f;
    return push_data;
}

static std::atomic<VideoCore::TextureCache*> dbg_texture_cache_ptr{nullptr};

static bool CsFlushBarrierEnabled();
static bool TableIncrementalEnabled();
static bool CpuIndirectEnabled();
static bool MappedFastEnabled();

Rasterizer::Rasterizer(const Instance& instance_, Scheduler& scheduler_, Runtime& runtime_,
                       AmdGpu::Liverpool* liverpool_)
    : instance{instance_}, scheduler{scheduler_}, runtime{runtime_}, page_manager{this},
      buffer_cache{instance, scheduler, runtime, liverpool_, texture_cache, page_manager},
      texture_cache{instance, scheduler, runtime, liverpool_, buffer_cache, page_manager},
      liverpool{liverpool_}, memory{Core::Memory::Instance()},
      pipeline_cache{instance, scheduler, liverpool, buffer_cache,
                     buffer_cache.GetSparsePageShift()},
      host_markers_enabled{EmulatorSettings.IsVkHostMarkersEnabled()},
      guest_markers_enabled{EmulatorSettings.IsVkGuestMarkersEnabled()},
      submit_draw_interval{[] {
          const char* env = std::getenv("SHADPS4_DBG_SUBMIT_INTERVAL");
          if (env) {
              return static_cast<u32>(std::strtoul(env, nullptr, 10));
          }
          const u32 configured = EmulatorSettings.GetSubmitDrawInterval();
          return configured != 0 ? configured : 200u;
      }()} {
    if (!EmulatorSettings.IsNullGPU()) {
        liverpool->BindRasterizer(this);
    }
    memory->SetRasterizer(this);
    dbg_texture_cache_ptr = &texture_cache;
    CsFlushBarrierEnabled();

    scheduler.SetSubmitCallback([this](Vulkan::SubmitInfo& info) {
        runtime.FlushBarriers();
        buffer_cache.SubmitPendingArenaBinds(info);
    });
    Xray::Init(*this);
    TableIncrementalEnabled();
    CpuIndirectEnabled();
    MappedFastEnabled();
    VideoCore::TextureCache::LazyGpuHashEnabled();
}

Rasterizer::~Rasterizer() = default;

bool Rasterizer::FilterDraw() {
    const auto& regs = liverpool->regs;
    if (regs.color_control.mode == AmdGpu::ColorControl::OperationMode::EliminateFastClear) {
        // Clears the render target if FCE is launched before any draws
        EliminateFastClear();
        return false;
    }
    if (regs.color_control.mode == AmdGpu::ColorControl::OperationMode::FmaskDecompress) {
        // TODO: check for a valid MRT1 to promote the draw to the resolve pass.
        LOG_TRACE(Render_Vulkan, "FMask decompression pass skipped");
        ScopedMarkerInsert("FmaskDecompress");
        EliminateFastClear();
        return false;
    }
    if (regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Resolve) {
        LOG_TRACE(Render_Vulkan, "Resolve pass");
        Resolve();
        return false;
    }
    if (regs.primitive_type == AmdGpu::PrimitiveType::None) {
        LOG_TRACE(Render_Vulkan, "Primitive type 'None' skipped");
        ScopedMarkerInsert("PrimitiveTypeNone");
        return false;
    }

    const bool cb_disabled =
        regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Disable;
    const auto depth_copy =
        regs.depth_render_override.force_z_dirty && regs.depth_render_override.force_z_valid &&
        regs.depth_buffer.DepthValid() && regs.depth_buffer.DepthWriteValid() &&
        regs.depth_buffer.DepthAddress() != regs.depth_buffer.DepthWriteAddress();
    const auto stencil_copy =
        regs.depth_render_override.force_stencil_dirty &&
        regs.depth_render_override.force_stencil_valid && regs.depth_buffer.StencilValid() &&
        regs.depth_buffer.StencilWriteValid() &&
        regs.depth_buffer.StencilAddress() != regs.depth_buffer.StencilWriteAddress();
    if (cb_disabled && (depth_copy || stencil_copy)) {
        // Games may disable color buffer and enable force depth/stencil dirty and valid to
        // do a copy from one depth-stencil surface to another, without a pixel shader.
        // We need to detect this case and perform the copy, otherwise it will have no effect.
        LOG_TRACE(Render_Vulkan, "Performing depth-stencil override copy");
        DepthStencilCopy(depth_copy, stencil_copy);
        return false;
    }

    return true;
}

void Rasterizer::PrepareRenderState(const GraphicsPipeline* pipeline) {
    DbgProf::Scope prof_scope{DbgProf::PrepareRenderState};
    // Prefetch render targets to handle overlaps with bound textures (e.g. mipgen)
    const auto& key = pipeline->GetGraphicsKey();
    const auto& regs = liverpool->regs;
    if (regs.color_control.degamma_enable) {
        LOG_WARNING(Render_Vulkan, "Color buffers require gamma correction");
    }

    const bool skip_cb_binding =
        regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Disable;
    for (s32 cb = 0; cb < std::bit_width(key.mrt_mask); ++cb) {
        auto& [image_id, desc] = cb_descs[cb];
        const auto& col_buf = regs.color_buffers[cb];
        const u32 target_mask =
            regs.color_target_mask.GetMask(cb) & regs.color_shader_mask.GetMask(cb);
        if (skip_cb_binding || !col_buf || !target_mask || (key.mrt_mask & (1 << cb)) == 0) {
            image_id = {};
            continue;
        }
        const auto& hint = liverpool->last_cb_extent[cb];
        std::construct_at(&desc, col_buf, hint);
        image_id = bound_images.emplace_back(texture_cache.FindImage(desc));
        auto& image = texture_cache.GetImage(image_id);
        image.binding.is_target = 1u;
    }

    if ((regs.depth_control.depth_enable && regs.depth_buffer.DepthValid()) ||
        (regs.depth_control.stencil_enable && regs.depth_buffer.StencilValid())) {
        const auto htile_address = regs.depth_htile_data_base.GetAddress();
        const auto& hint = liverpool->last_db_extent;
        auto& [image_id, desc] = db_desc;
        std::construct_at(&desc, regs.depth_buffer, regs.depth_view, regs.depth_control,
                          htile_address, hint);
        image_id = bound_images.emplace_back(texture_cache.FindImage(desc));
        auto& image = texture_cache.GetImage(image_id);
        image.binding.is_target = 1u;
    } else {
        db_desc.image_id = {};
    }
}

static std::pair<u32, u32> GetDrawOffsets(const AmdGpu::Regs& regs, const Shader::Info& info,
                                          const Shader::Gcn::FetchShaderData& fetch_shader) {
    u32 vertex_offset = regs.index_offset;
    u32 instance_offset = 0;
    if (!fetch_shader.Empty()) {
        if (vertex_offset == 0 && fetch_shader.vertex_offset_sgpr != -1) {
            vertex_offset = info.user_data[fetch_shader.vertex_offset_sgpr];
        }
        if (fetch_shader.instance_offset_sgpr != -1) {
            instance_offset = info.user_data[fetch_shader.instance_offset_sgpr];
        }
    }
    return {vertex_offset, instance_offset};
}

void Rasterizer::EliminateFastClear() {
    auto& col_buf = liverpool->regs.color_buffers[0];
    if (!col_buf || !col_buf.info.fast_clear) {
        return;
    }
    VideoCore::TextureCache::ImageDesc desc(col_buf, liverpool->last_cb_extent[0]);
    const auto image_id = texture_cache.FindImage(desc);
    const auto& image_view = texture_cache.FindRenderTarget(image_id, desc);
    if (!texture_cache.IsMetaCleared(col_buf.CmaskAddress(), col_buf.view.slice_start)) {
        return;
    }
    for (u32 slice = col_buf.view.slice_start; slice <= col_buf.view.slice_max; ++slice) {
        texture_cache.TouchMeta(col_buf.CmaskAddress(), slice, false);
    }
    auto& image = texture_cache.GetImage(image_id);
    const auto clear_value = LiverpoolToVK::ColorBufferClearValue(col_buf);

    ScopeMarkerBegin(fmt::format("EliminateFastClear:MRT={:#x}:M={:#x}", col_buf.Address(),
                                 col_buf.CmaskAddress()));
    runtime.ClearImage(&image, desc.view_info.range, clear_value);
    ScopeMarkerEnd();
}

namespace {
std::atomic<u64> dbg_flip_count{0};
std::atomic<u64> dbg_prof_flips{0};
std::array<std::atomic<u64>, 5> dbg_rebuild_reason{};
std::atomic<u64> dbg_draw_count{0};
std::atomic<u64> dbg_dispatch_count{0};
std::atomic<u64> dbg_table_draw_count{0};
std::array<std::atomic<u64>, 4> dbg_csf_events{};
std::atomic<u64> dbg_csf_forced{0};
std::atomic<u64> dbg_csf_merged{0};
std::atomic<s64> dbg_fps_last_ns{0};
struct IndirectStats {
    std::atomic<u64> calls{}, direct{}, skipped{}, clear_only{}, direct_cmds{}, zero_cmds{},
        gpu_args{}, gpu_count{}, range{}, other{}, count_calls{}, count_exact{}, count_gpu{},
        count_max_sum{}, exact_cmds{};
};
IndirectStats dbg_ind;
struct TableIncStats {
    std::atomic<u64> full{}, kept{}, rewrite{}, seen{}, redone{}, dwords{}, event{}, layout{},
        dirty{}, wide{}, other{};
};
TableIncStats dbg_inc;
void Bump(std::atomic<u64>& counter, u64 value = 1) {
    counter.fetch_add(value, std::memory_order_relaxed);
}
struct CsStat {
    u64 count{};
    u64 ns{};
    u32 buffers{};
    u32 written{};
    u32 images{};
    u64 dim{};
    std::array<u64, 6> parts{};
};
constexpr std::array<DbgProf::Cat, 6> dbg_cs_cats = {DbgProf::MarkGpuDirty, DbgProf::BindBuffers,
                                                      DbgProf::PrepareTextures, DbgProf::DispatchCall,
                                                      DbgProf::Finish, DbgProf::GetPipeline};
std::mutex dbg_cs_mutex;
std::map<u64, CsStat> dbg_cs_stats;
struct CsTimer {
    u64 start{DbgProf::Enabled() ? DbgProf::Now() : 0};
    const Shader::Info* info{};
    std::array<u64, 6> before{};
    CsTimer() {
        if (start) {
            for (size_t i = 0; i < before.size(); ++i) {
                before[i] = DbgProf::Get().ns[dbg_cs_cats[i]].load(std::memory_order_relaxed);
            }
        }
    }
    ~CsTimer() {
        if (!start || !info) {
            return;
        }
        const u64 elapsed = DbgProf::Now() - start;
        std::scoped_lock lock{dbg_cs_mutex};
        auto& stat = dbg_cs_stats[info->pgm_hash];
        ++stat.count;
        stat.ns += elapsed;
        stat.buffers = static_cast<u32>(info->buffers.size());
        stat.written = 0;
        for (const auto& buffer : info->buffers) {
            stat.written += buffer.is_written;
        }
        stat.images = static_cast<u32>(info->images.size());
        for (size_t i = 0; i < before.size(); ++i) {
            const u64 after = DbgProf::Get().ns[dbg_cs_cats[i]].load(std::memory_order_relaxed);
            stat.parts[i] += after >= before[i] ? after - before[i] : 0;
        }
    }
};
}

static bool CsFlushBarrierEnabled() {
    static const bool enabled = [] {
        const char* env = std::getenv("SHADPS4_CS_FLUSH_BARRIER");
        const bool value = !(env && std::string_view{env} == "0");
        LOG_WARNING(Render_Vulkan, "CsFlushBarrier: active={}", value ? 1 : 0);
        return value;
    }();
    return enabled;
}

static bool PerfSwitch(const char* name, const char* env_name) {
    const char* env = std::getenv(env_name);
    const bool value = !(env && std::string_view{env} == "0");
    LOG_WARNING(Render_Vulkan, "{}: active={} ({})", name, value ? 1 : 0, env_name);
    return value;
}

static bool TableIncrementalEnabled() {
    static const bool enabled = PerfSwitch("TableIncremental", "SHADPS4_TBL_INCREMENTAL");
    return enabled;
}

static bool CpuIndirectEnabled() {
    static const bool enabled = PerfSwitch("CpuIndirect", "SHADPS4_CPU_INDIRECT");
    return enabled;
}

static bool CpuCountEnabled() {
    static const bool enabled = PerfSwitch("CpuCount", "SHADPS4_CPU_COUNT");
    return enabled;
}

static bool MappedFastEnabled() {
    static const bool enabled = PerfSwitch("MappedFast", "SHADPS4_MAPPED_FAST");
    return enabled;
}

static std::atomic<u64> dbg_tbl_promoted{0};
static std::atomic<u64> dbg_tbl_nulled{0};
static std::atomic<u64> dbg_tbl_promoted_total{0};
static std::atomic<u64> dbg_tbl_nulled_total{0};

static bool TablePromoteEnabled() {
    static const bool enabled = [] {
        const char* env = std::getenv("SHADPS4_TABLE_PROMOTE");
        const bool value = !(env && std::string_view{env} == "0");
        LOG_WARNING(Render_Vulkan, "TablePromote: active={}", value ? 1 : 0);
        return value;
    }();
    return enabled;
}

static void TableMismatchCount(bool promoted) {
    auto& total = promoted ? dbg_tbl_promoted_total : dbg_tbl_nulled_total;
    (promoted ? dbg_tbl_promoted : dbg_tbl_nulled).fetch_add(1, std::memory_order_relaxed);
    const u64 n = total.fetch_add(1, std::memory_order_relaxed) + 1;
    if ((n & (n - 1)) == 0) {
        LOG_WARNING(Render_Vulkan, "TablePromote: {} table elements so far (promoted={} nulled={})",
                    promoted ? "promoted" : "nulled", dbg_tbl_promoted_total.load(),
                    dbg_tbl_nulled_total.load());
    }
}

static void DebugMemLine() {
    namespace MS = VideoCore::MemStats;
    const auto mib = [](u64 v) { return v >> 20; };
    std::string host;
#ifdef __APPLE__
    {
        vm_statistics64_data_t vm{};
        mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
        static u64 last_swapins = 0;
        static u64 last_swapouts = 0;
        static u64 last_decomp = 0;
        static u64 last_comp = 0;
        if (host_statistics64(mach_host_self(), HOST_VM_INFO64,
                              reinterpret_cast<host_info64_t>(&vm), &count) == KERN_SUCCESS) {
            const u64 page = static_cast<u64>(vm_kernel_page_size);
            xsw_usage swap{};
            size_t swap_len = sizeof(swap);
            const bool has_swap = sysctlbyname("vm.swapusage", &swap, &swap_len, nullptr, 0) == 0;
            host = fmt::format(
                " host: wired_mib={} free_mib={} compressor_mib={} compressed_mib={} "
                "swap_used_mib={} swapins={} swapouts={} decompressions={} compressions={}",
                mib(u64(vm.wire_count) * page), mib(u64(vm.free_count) * page),
                mib(u64(vm.compressor_page_count) * page),
                mib(u64(vm.total_uncompressed_pages_in_compressor) * page),
                has_swap ? mib(swap.xsu_used) : 0, vm.swapins - last_swapins,
                vm.swapouts - last_swapouts, vm.decompressions - last_decomp,
                vm.compressions - last_comp);
            last_swapins = vm.swapins;
            last_swapouts = vm.swapouts;
            last_decomp = vm.decompressions;
            last_comp = vm.compressions;
        }
    }
#endif
    LOG_WARNING(Render_Vulkan,
                "DBG mem: arenas_live={} arena_mib={} arenas_created={} created_mib={} "
                "released={} merges={} merge_copy_mib={} retired_writes={} resident_mib={} "
                "fixed_mib={} images={} image_mib={} gc_usage_mib={} gc_trigger_mib={} "
                "gc_pressure_mib={} gc_critical_mib={}{} gc_mode={} dev_usage_mib={} gc_freed={} "
                "gc_downloads={} avail_mib={}",
                MS::arenas_live.load(), mib(MS::arena_bytes_live.load()),
                MS::arenas_created.load(), mib(MS::arena_bytes_created.load()),
                MS::arenas_released.load(), MS::arena_merges.load(),
                mib(MS::arena_merge_copy_bytes.load()), MS::retired_write_copies.load(),
                mib(MS::resident_bytes.load()), mib(MS::fixed_bytes.load()),
                static_cast<s64>(MS::image_count.load()),
                static_cast<s64>(MS::image_bytes.load()) / s64{1 << 20},
                mib(MS::gc_seen_usage.load()), mib(MS::gc_trigger.load()),
                mib(MS::gc_pressure.load()), mib(MS::gc_critical.load()), host,
                MS::gc_image_mode.load() ? "images" : "device", mib(MS::gc_device_usage.load()),
                MS::gc_freed.load(), MS::gc_downloads.load(), mib(MS::system_available_bytes.load()));
}

static void DebugFpsTick() {
    static const bool enabled = std::getenv("SHADPS4_DBG_FPS") != nullptr;
    if (!enabled) {
        return;
    }
    const s64 now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count();
    s64 last = dbg_fps_last_ns.load();
    if (last == 0) {
        dbg_fps_last_ns.compare_exchange_strong(last, now);
        return;
    }
    if (now - last >= 1000000000 && dbg_fps_last_ns.compare_exchange_strong(last, now)) {
        const double seconds = double(now - last) / 1e9;
        LOG_WARNING(Render_Vulkan,
                    "DBG fps: flips={:.1f}/s draws={:.0f}/s dispatches={:.0f}/s table_draws={:.0f}/s "
                    "ind_calls={} ind_direct={} ind_skipped={} ind_clear_only={} ind_direct_cmds={} "
                    "ind_zero_cmds={} ind_kept_gpu_args={} ind_kept_gpu_count={} ind_kept_range={} "
                    "ind_kept_other={} ind_count_calls={} ind_count_exact={} ind_count_gpu={} "
                    "ind_count_max_sum={} ind_exact_cmds={} (ind_* per {:.1f}s)",
                    dbg_flip_count.exchange(0) / seconds, dbg_draw_count.exchange(0) / seconds,
                    dbg_dispatch_count.exchange(0) / seconds,
                    dbg_table_draw_count.exchange(0) / seconds, dbg_ind.calls.exchange(0),
                    dbg_ind.direct.exchange(0), dbg_ind.skipped.exchange(0),
                    dbg_ind.clear_only.exchange(0), dbg_ind.direct_cmds.exchange(0),
                    dbg_ind.zero_cmds.exchange(0), dbg_ind.gpu_args.exchange(0),
                    dbg_ind.gpu_count.exchange(0), dbg_ind.range.exchange(0),
                    dbg_ind.other.exchange(0), dbg_ind.count_calls.exchange(0),
                    dbg_ind.count_exact.exchange(0), dbg_ind.count_gpu.exchange(0),
                    dbg_ind.count_max_sum.exchange(0), dbg_ind.exact_cmds.exchange(0), seconds);
        LOG_WARNING(Render_Vulkan,
                    "DBG csflush: ev_cs_partial={} ev_cache_flush={} ev_acquire_mem={} "
                    "ev_release_eop={} barrier_forced={} barrier_merged={} (per {:.1f}s)",
                    dbg_csf_events[0].exchange(0), dbg_csf_events[1].exchange(0),
                    dbg_csf_events[2].exchange(0), dbg_csf_events[3].exchange(0),
                    dbg_csf_forced.exchange(0), dbg_csf_merged.exchange(0), seconds);
        auto& hash_stats = VideoCore::TextureCache::gpu_hash_stats;
        LOG_WARNING(Render_Vulkan,
                    "DBG table: promoted={} nulled={} (per {:.1f}s) inc_full={} inc_kept={} "
                    "inc_rewrite={} slots_seen={} slots_redone={} redo_dwords={} redo_event={} "
                    "redo_layout={} redo_dirty={} full_wide={} full_other={} hash_deferred={} "
                    "hash_dropped={} hash_resolved={} hash_immediate={}",
                    dbg_tbl_promoted.exchange(0), dbg_tbl_nulled.exchange(0), seconds,
                    dbg_inc.full.exchange(0), dbg_inc.kept.exchange(0),
                    dbg_inc.rewrite.exchange(0), dbg_inc.seen.exchange(0),
                    dbg_inc.redone.exchange(0), dbg_inc.dwords.exchange(0),
                    dbg_inc.event.exchange(0), dbg_inc.layout.exchange(0),
                    dbg_inc.dirty.exchange(0), dbg_inc.wide.exchange(0),
                    dbg_inc.other.exchange(0), hash_stats.deferred.exchange(0),
                    hash_stats.dropped.exchange(0), hash_stats.resolved.exchange(0),
                    hash_stats.immediate.exchange(0));
        DebugMemLine();
        if (DbgProf::Enabled()) {
            auto& prof = DbgProf::Get();
            const double flips = std::max(1.0, double(dbg_prof_flips.exchange(0)));
            std::string line;
            for (u32 c = 0; c < DbgProf::Count; ++c) {
                const u64 ns = prof.ns[c].exchange(0);
                const u64 calls = prof.calls[c].exchange(0);
                if (calls == 0) {
                    continue;
                }
                line += fmt::format(" {}={:.2f}ms/{:.1f}", DbgProf::Names[c], ns / 1e6 / flips,
                                    calls / flips);
            }
            {
                std::scoped_lock lock{dbg_cs_mutex};
                std::vector<std::pair<u64, CsStat>> rows(dbg_cs_stats.begin(), dbg_cs_stats.end());
                dbg_cs_stats.clear();
                std::sort(rows.begin(), rows.end(),
                          [](const auto& a, const auto& b) { return a.second.ns > b.second.ns; });
                std::string cs_line;
                for (size_t i = 0; i < rows.size() && i < 8; ++i) {
                    const auto& [hash, stat] = rows[i];
                    cs_line += fmt::format(
                        " [{:#x} n={:.1f} ms={:.2f} buf={} wr={} img={} dirty={:.2f} bindbuf={:.2f} "
                        "tex={:.2f} call={:.2f} finish={:.2f} getpipe={:.2f}]",
                        hash, stat.count / flips, stat.ns / 1e6 / flips, stat.buffers, stat.written,
                        stat.images, stat.parts[0] / 1e6 / flips, stat.parts[1] / 1e6 / flips,
                        stat.parts[2] / 1e6 / flips, stat.parts[3] / 1e6 / flips,
                        stat.parts[4] / 1e6 / flips, stat.parts[5] / 1e6 / flips);
                }
                LOG_WARNING(Render_Vulkan, "DBG cs/frame (shaders={}):{}", rows.size(), cs_line);
            }
            LOG_WARNING(Render_Vulkan,
                        "DBG prof (ms/frame,calls/frame, frames={:.0f}):{} rebuild_reason/frame: "
                        "new={:.1f} gen={:.1f} frame={:.1f} tex_epoch={:.1f} layout={:.1f} "
                        "epoch_src/frame register={:.1f} unregister={:.1f} cpu_inval={:.1f} "
                        "gpu_dirty={:.1f}",
                        flips, line, dbg_rebuild_reason[0].exchange(0) / flips,
                        dbg_rebuild_reason[1].exchange(0) / flips,
                        dbg_rebuild_reason[2].exchange(0) / flips,
                        dbg_rebuild_reason[3].exchange(0) / flips,
                        dbg_rebuild_reason[4].exchange(0) / flips,
                        dbg_texture_cache_ptr.load() ? dbg_texture_cache_ptr.load()->EpochSource(0) / flips : 0.0,
                        dbg_texture_cache_ptr.load() ? dbg_texture_cache_ptr.load()->EpochSource(1) / flips : 0.0,
                        dbg_texture_cache_ptr.load() ? dbg_texture_cache_ptr.load()->EpochSource(2) / flips : 0.0,
                        dbg_texture_cache_ptr.load() ? dbg_texture_cache_ptr.load()->EpochSource(3) / flips : 0.0);
        }
    }
}

static void DebugFrameEmit(size_t which, const char* tag) {
    DbgProf::FrameLog::Emit(which, tag, [which](const char* t, u64 n, u64 draws, u64 idraws, u64 idx,
                                          u64 disp, u64 nullpipe, u64 filter, u64 notready,
                                          u64 zpass, u64 zaddrs, u64 dhash, u64 ihash) {
        LOG_WARNING(Render_Vulkan,
                    "DBG {} n={} draws={} idraws={} idx={} disp={} skip_nullpipe={} skip_filter={} "
                    "skip_notready={} zpass={} zpass_addrs={} dhash={:016x} ihash={:016x}{}",
                    t, n, draws, idraws, idx, disp, nullpipe, filter, notready, zpass, zaddrs,
                    dhash, ihash, which == 1 ? DbgProf::BufTrace::EndFrame() : std::string{});
    });
}

void DebugGuestFrame() {
    DebugFrameEmit(1, "gframe");
}

void DebugCountFlip() {
    DebugFrameEmit(0, "frame");
    ++dbg_flip_count;
    ++dbg_prof_flips;
    DebugFpsTick();
}

void Rasterizer::Draw(bool is_indexed, u32 index_offset) {
    DbgProf::Scope prof_scope{DbgProf::Draw};
    ++dbg_draw_count;
    DebugFpsTick();
    RENDERER_TRACE;
    {
        const auto& r = liverpool->regs;
        DbgProf::FrameLog::Draw(r.num_indices, r.num_instances.NumInstances(),
                                is_indexed ? r.index_base_address.Address<VAddr>() +
                                                 u64(index_offset)
                                           : 0);
    }

    FlushPeriodically();
    scheduler.PopPendingOperations();
    if (Xray::Active()) {
        Xray::Get().SafePoint();
    }

    if (!FilterDraw()) {
        DbgProf::FrameLog::SkipFilter();
        return;
    }

    const auto& regs = liverpool->regs;
    const GraphicsPipeline* pipeline = [&] {
        DbgProf::Scope prof_get{DbgProf::GetPipeline};
        return pipeline_cache.GetGraphicsPipeline();
    }();
    if (!pipeline) {
        DbgProf::FrameLog::SkipNullPipe();
        return;
    }
    if (DbgProf::FrameLog::Enabled()) {
        const auto& hashes = pipeline->GetGraphicsKey().stage_hashes;
        DbgProf::FrameLog::Shaders(hashes.data(), hashes.size());
    }

    {
        const auto stages = pipeline->GetStages();
        const auto* vertex = stages[u32(Shader::SwStage::Vertex)];
        const auto* fragment = stages[u32(Shader::SwStage::Fragment)];
        Breadcrumb::graphics.Record(vertex ? vertex->pgm_hash : 0,
                                    fragment ? fragment->pgm_hash : 0);
    }

    PrepareRenderState(pipeline);
    if (!BindResources(pipeline)) {
        return;
    }
    const auto state = BeginRendering(pipeline);

    BindVertexBuffers(pipeline);
    if (is_indexed) {
        BindIndexBuffer(index_offset);
    }

    if (needs_barrier) {
        runtime.FlushBarriers();
    }
    if (Xray::Capturing()) {
        Xray::Get().OnDraw(pipeline, is_indexed, false);
    }

    {
        DbgProf::Scope prof_bind{DbgProf::PipeBindRes};
        pipeline->BindResources(set_writes, push_data, table_sets);
    }
    UpdateDynamicState(pipeline, is_indexed);
    scheduler.BeginRendering(state);

    const auto& vs_info = pipeline->GetStage(Shader::SwStage::Vertex);
    const auto& fetch_shader = pipeline->GetFetchShader();
    const auto [vertex_offset, instance_offset] = GetDrawOffsets(regs, vs_info, fetch_shader);

    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, pipeline->Handle());
    std::optional<DbgProf::Scope> prof_call{std::in_place, DbgProf::DrawCall};

    if (is_indexed) {
        cmdbuf.drawIndexed(regs.num_indices, regs.num_instances.NumInstances(), 0,
                           s32(vertex_offset), instance_offset);
    } else {
        cmdbuf.draw(regs.num_indices, regs.num_instances.NumInstances(), vertex_offset,
                    instance_offset);
    }
    DebugState.IncDrawCall();

    prof_call.reset();
    ResetBindings(false);
}

bool Rasterizer::HasPendingTargetClear() const {
    const auto& regs = liverpool->regs;
    const bool depth_bound =
        (regs.depth_control.depth_enable && regs.depth_buffer.DepthValid()) ||
        (regs.depth_control.stencil_enable && regs.depth_buffer.StencilValid());
    if (depth_bound && (regs.depth_render_control.depth_clear_enable ||
                        regs.depth_render_control.stencil_clear_enable ||
                        texture_cache.IsMetaCleared(regs.depth_htile_data_base.GetAddress(),
                                                    regs.depth_view.slice_start))) {
        return true;
    }
    if (regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Disable) {
        return false;
    }
    for (u32 cb = 0; cb < AmdGpu::NUM_COLOR_BUFFERS; ++cb) {
        const auto& col_buf = regs.color_buffers[cb];
        if (col_buf && (regs.color_target_mask.GetMask(cb) & regs.color_shader_mask.GetMask(cb)) &&
            texture_cache.IsMetaCleared(col_buf.CmaskAddress(), col_buf.BaseSlice())) {
            return true;
        }
    }
    return false;
}

Rasterizer::IndirectMode Rasterizer::ReadIndirectArgs(bool is_indexed, VAddr args, u32 stride,
                                                      u32 max_count, VAddr count_address) {
    constexpr u32 MaxCommands = 1024;
    constexpr u64 MaxElements = u64{1} << 24;
    constexpr u32 MaxGuestInstances = 65536u;
    constexpr u64 MaxInvocations = u64{1} << 27;
    direct_draws.clear();
    indirect_exact_count = 0;
    const bool cpu_count = CpuCountEnabled();
    Bump(dbg_ind.calls);
    const u32 expected_stride =
        is_indexed ? sizeof(VkDrawIndexedIndirectCommand) : sizeof(VkDrawIndirectCommand);
    const u64 bytes = u64{stride} * max_count;
    if (stride != expected_stride || max_count == 0 || max_count > MaxCommands || args == 0 ||
        !memory->IsValidGpuMapping(args, bytes) ||
        (count_address != 0 && !memory->IsValidGpuMapping(count_address, sizeof(u32)))) {
        Bump(dbg_ind.other);
        return IndirectMode::Indirect;
    }
    if (count_address != 0) {
        Bump(dbg_ind.count_calls);
    }
    const auto read_count = [&] {
        u32 guest_count = 0;
        memory->CopySparseMemory(count_address, reinterpret_cast<u8*>(&guest_count),
                                 sizeof(guest_count));
        return std::min(guest_count, max_count);
    };
    const auto keep_count_draw = [&] {
        Bump(dbg_ind.count_gpu);
        Bump(dbg_ind.count_max_sum, max_count);
    };
    if (buffer_cache.IsRegionGpuModified(args, bytes)) {
        if (cpu_count && count_address != 0) {
            if (!buffer_cache.IsRegionGpuModified(count_address, sizeof(u32))) {
                indirect_exact_count = read_count();
                Bump(dbg_ind.count_exact);
                Bump(dbg_ind.exact_cmds, indirect_exact_count);
                return IndirectMode::IndirectExact;
            }
            keep_count_draw();
        }
        Bump(dbg_ind.gpu_args);
        return IndirectMode::Indirect;
    }
    u32 count = max_count;
    if (count_address != 0) {
        if (buffer_cache.IsRegionGpuModified(count_address, sizeof(u32))) {
            keep_count_draw();
            Bump(dbg_ind.gpu_count);
            return IndirectMode::Indirect;
        }
        count = read_count();
    }
    u64 bound_indices = 0;
    if (is_indexed && count != 0) {
        const auto& regs = liverpool->regs;
        const u64 index_size =
            regs.index_buffer_type.index_type == AmdGpu::IndexType::Index16 ? sizeof(u16)
                                                                            : sizeof(u32);
        const VAddr index_base = regs.index_base_address.Address<VAddr>();
        const u64 requested = u64{regs.max_index_size} * index_size;
        bound_indices = index_base != 0 ? MappedSize(index_base, requested) / index_size : 0;
    }
    indirect_scratch.resize(u64{count} * stride);
    if (count != 0) {
        memory->CopySparseMemory(args, indirect_scratch.data(), indirect_scratch.size());
    }
    u64 zero = 0;
    for (u32 i = 0; i < count; ++i) {
        const u8* src = indirect_scratch.data() + u64{i} * stride;
        DirectDraw draw{};
        if (is_indexed) {
            VkDrawIndexedIndirectCommand cmd;
            std::memcpy(&cmd, src, sizeof(cmd));
            draw = {cmd.indexCount, cmd.instanceCount, cmd.firstIndex, cmd.vertexOffset,
                    cmd.firstInstance};
        } else {
            VkDrawIndirectCommand cmd;
            std::memcpy(&cmd, src, sizeof(cmd));
            draw = {cmd.vertexCount, cmd.instanceCount, cmd.firstVertex, 0, cmd.firstInstance};
        }
        if (draw.count == 0 || draw.instances == 0) {
            ++zero;
            continue;
        }
        const bool out_of_range = is_indexed && u64{draw.first} + draw.count > bound_indices;
        if (!out_of_range && draw.instances > MaxGuestInstances) {
            Bump(dbg_ind.range);
            static std::atomic<u64> dropped{0};
            const u64 n = dropped.fetch_add(1, std::memory_order_relaxed) + 1;
            if ((n & (n - 1)) == 0) {
                LOG_WARNING(Render_Vulkan,
                            "CpuIndirect: dropped indirect #{} reason=size args={:#x} cmd={} "
                            "count={} instances={} first={} bound_indices={}",
                            n, args, i, draw.count, draw.instances, draw.first, bound_indices);
            }
            continue;
        }
        if (out_of_range || draw.count > MaxElements ||
            u64{draw.count} * draw.instances > MaxInvocations) {
            direct_draws.clear();
            Bump(dbg_ind.range);
            static std::atomic<u64> reported{0};
            const u64 n = reported.fetch_add(1, std::memory_order_relaxed) + 1;
            if ((n & (n - 1)) == 0) {
                LOG_WARNING(Render_Vulkan,
                            "CpuIndirect: kept indirect #{} reason={} args={:#x} cmd={} count={} "
                            "instances={} first={} bound_indices={}",
                            n, out_of_range ? "index-range" : "size", args, i, draw.count,
                            draw.instances, draw.first, bound_indices);
            }
            return IndirectMode::Indirect;
        }
        direct_draws.push_back(draw);
    }
    Bump(dbg_ind.zero_cmds, zero);
    if (direct_draws.empty()) {
        if (!HasPendingTargetClear()) {
            Bump(dbg_ind.skipped);
            return IndirectMode::Skip;
        }
        Bump(dbg_ind.clear_only);
    }
    Bump(dbg_ind.direct);
    Bump(dbg_ind.direct_cmds, direct_draws.size());
    return IndirectMode::Direct;
}

void Rasterizer::DrawIndirect(bool is_indexed, VAddr arg_address, u32 offset, u32 stride,
                              u32 max_count, VAddr count_address, u16 vertex_sgpr_offset,
                              u16 instance_sgpr_offset) {
    DbgProf::Scope prof_scope{DbgProf::Draw};
    RENDERER_TRACE;
    ++dbg_draw_count;
    DebugFpsTick();
    DbgProf::FrameLog::IDraw(arg_address, offset, stride, max_count);

    FlushPeriodically();
    scheduler.PopPendingOperations();
    if (Xray::Active()) {
        Xray::Get().SafePoint();
    }

    if (!FilterDraw()) {
        DbgProf::FrameLog::SkipFilter();
        return;
    }

    const IndirectMode indirect_mode =
        CpuIndirectEnabled() ? ReadIndirectArgs(is_indexed, arg_address + offset, stride,
                                                max_count, count_address)
                             : IndirectMode::Indirect;
    if (indirect_mode == IndirectMode::Skip) {
        return;
    }
    const bool is_direct = indirect_mode == IndirectMode::Direct;
    const bool is_exact =
        indirect_mode == IndirectMode::IndirectExact && indirect_exact_count != 0;
    if (indirect_mode == IndirectMode::IndirectExact && indirect_exact_count == 0) {
        if (!HasPendingTargetClear()) {
            Bump(dbg_ind.skipped);
            return;
        }
        Bump(dbg_ind.clear_only);
    }

    const DrawIndirectParams params = {
        .vertex_sgpr_offset = vertex_sgpr_offset,
        .instance_sgpr_offset = instance_sgpr_offset,
        .is_indirect = true,
    };
    const GraphicsPipeline* pipeline = [&] {
        DbgProf::Scope prof_get{DbgProf::GetPipeline};
        return pipeline_cache.GetGraphicsPipeline(params);
    }();
    if (!pipeline) {
        DbgProf::FrameLog::SkipNullPipe();
        return;
    }
    if (DbgProf::FrameLog::Enabled()) {
        const auto& hashes = pipeline->GetGraphicsKey().stage_hashes;
        DbgProf::FrameLog::Shaders(hashes.data(), hashes.size());
    }

    {
        const auto stages = pipeline->GetStages();
        const auto* vertex = stages[u32(Shader::SwStage::Vertex)];
        const auto* fragment = stages[u32(Shader::SwStage::Fragment)];
        Breadcrumb::graphics.Record(vertex ? vertex->pgm_hash : 0,
                                    fragment ? fragment->pgm_hash : 0);
    }

    PrepareRenderState(pipeline);
    if (!BindResources(pipeline)) {
        return;
    }
    const auto state = BeginRendering(pipeline);

    BindVertexBuffers(pipeline);
    if (is_indexed) {
        BindIndexBuffer(0, true);
    }

    const auto size = stride * max_count;
    if (DbgProf::BufTrace::Enabled()) {
        const bool gm = buffer_cache.IsRegionGpuModified(arg_address + offset, size);
        const bool stream = size <= 16384 && !gm;
        const u64 bytes = std::min<u64>(size, 65536);
        std::vector<u8> tmp(bytes);
        memory->CopySparseMemory(arg_address + offset, tmp.data(), bytes);
        DbgProf::BufTrace::IndirectArgs(tmp.data(), bytes, stride, is_indexed, stream, gm);
    }
    const VideoCore::Buffer* buffer{};
    u64 base{};
    if (!is_direct) {
        std::tie(buffer, base) = buffer_cache.ObtainBuffer(arg_address + offset, size);
        needs_barrier |= runtime.IsBufferAccessed(buffer, base, size);
        bound_buffers.emplace_back(buffer, base, size, vk::AccessFlagBits2::eIndirectCommandRead);
    }

    const VideoCore::Buffer* count_buffer{};
    u64 count_offset{};
    if (!is_direct && !is_exact && count_address != 0) {
        std::tie(count_buffer, count_offset) = buffer_cache.ObtainBuffer(count_address, 4);
        needs_barrier |= runtime.IsBufferAccessed(count_buffer, count_offset, 4);
        bound_buffers.emplace_back(count_buffer, count_offset, 4,
                                   vk::AccessFlagBits2::eIndirectCommandRead);
    }

    if (needs_barrier) {
        runtime.FlushBarriers();
    }
    if (Xray::Capturing()) {
        Xray::Get().OnDraw(pipeline, is_indexed, true);
    }

    {
        DbgProf::Scope prof_bind{DbgProf::PipeBindRes};
        pipeline->BindResources(set_writes, push_data, table_sets);
    }
    UpdateDynamicState(pipeline, is_indexed);
    scheduler.BeginRendering(state);

    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, pipeline->Handle());
    std::optional<DbgProf::Scope> prof_call{std::in_place, DbgProf::DrawCall};

    if (is_direct) {
        for (const auto& draw : direct_draws) {
            if (is_indexed) {
                cmdbuf.drawIndexed(draw.count, draw.instances, draw.first, draw.vertex_offset,
                                   draw.first_instance);
            } else {
                cmdbuf.draw(draw.count, draw.instances, draw.first, draw.first_instance);
            }
        }
        DebugState.IncDrawCall();
    } else if (is_indexed) {
        ASSERT(sizeof(VkDrawIndexedIndirectCommand) == stride);

        if (is_exact) {
            cmdbuf.drawIndexedIndirect(buffer->Handle(), base, indirect_exact_count, stride);
        } else if (count_address != 0) {
            cmdbuf.drawIndexedIndirectCount(buffer->Handle(), base, count_buffer->Handle(),
                                            count_offset, max_count, stride);
        } else {
            cmdbuf.drawIndexedIndirect(buffer->Handle(), base, max_count, stride);
        }
        DebugState.IncDrawCall();
    } else {
        ASSERT(sizeof(VkDrawIndirectCommand) == stride);

        if (is_exact) {
            cmdbuf.drawIndirect(buffer->Handle(), base, indirect_exact_count, stride);
        } else if (count_address != 0) {
            cmdbuf.drawIndirectCount(buffer->Handle(), base, count_buffer->Handle(), count_offset,
                                     max_count, stride);
        } else {
            cmdbuf.drawIndirect(buffer->Handle(), base, max_count, stride);
        }
        DebugState.IncDrawCall();
    }

    prof_call.reset();
    ResetBindings(false);
}

static void ReportPartialDispatch(const AmdGpu::ComputeProgram& program, u64 pgm_hash,
                                  bool indirect) {
    constexpr u32 PartialThreadGroups = 1u << 1;
    constexpr u32 UseThreadDimensions = 1u << 5;
    const auto is_partial = [](const auto& threads) {
        return threads.partial != 0 && threads.partial != threads.full;
    };
    const bool partial = is_partial(program.num_thread_x) || is_partial(program.num_thread_y) ||
                         is_partial(program.num_thread_z);
    if (!partial && (program.dispatch_initiator & (PartialThreadGroups | UseThreadDimensions)) == 0) {
        return;
    }
    static std::atomic<u64> reported{0};
    const u64 n = reported.fetch_add(1, std::memory_order_relaxed) + 1;
    if ((n & (n - 1)) != 0) {
        return;
    }
    LOG_WARNING(Render_Vulkan,
                "PartialDispatch #{}: shader={:#x} indirect={} initiator={:#x} dims={}x{}x{} "
                "full={}x{}x{} partial={}x{}x{}",
                n, pgm_hash, indirect, program.dispatch_initiator, program.dim_x, program.dim_y,
                program.dim_z, u32(program.num_thread_x.full), u32(program.num_thread_y.full),
                u32(program.num_thread_z.full), u32(program.num_thread_x.partial),
                u32(program.num_thread_y.partial), u32(program.num_thread_z.partial));
}

void Rasterizer::DispatchDirect() {
    DbgProf::Scope prof_scope{DbgProf::Dispatch};
    CsTimer cs_timer;
    ++dbg_dispatch_count;
    DbgProf::FrameLog::Dispatch();
    DebugFpsTick();
    RENDERER_TRACE;

    FlushPeriodically();
    scheduler.PopPendingOperations();
    if (Xray::Active()) {
        Xray::Get().SafePoint();
    }

    const auto& cs_program = liverpool->GetCsRegs();
    const ComputePipeline* pipeline = [&] {
        DbgProf::Scope prof_get{DbgProf::GetPipeline};
        return pipeline_cache.GetComputePipeline();
    }();
    if (!pipeline) {
        return;
    }

    const auto& cs = pipeline->GetStage(Shader::SwStage::Compute);
    cs_timer.info = &cs;
    ReportPartialDispatch(cs_program, cs.pgm_hash, false);
    if (ExecuteShaderHLE(cs, liverpool->regs, cs_program, *this)) {
        return;
    }

    if (!BindResources(pipeline)) {
        return;
    }

    ApplyGuestCsSync();
    if (needs_barrier) {
        runtime.FlushBarriers();
    }

    Breadcrumb::compute.Record(pipeline->GetStage(Shader::SwStage::Compute).pgm_hash, 0);
    scheduler.EndRendering();
    if (Xray::Capturing()) {
        Xray::Get().OnDispatch(pipeline, false);
    }
    {
        DbgProf::Scope prof_bind{DbgProf::PipeBindRes};
        pipeline->BindResources(set_writes, push_data, table_sets);
    }

    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline->Handle());
    std::optional<DbgProf::Scope> prof_call{std::in_place, DbgProf::DispatchCall};
    cmdbuf.dispatch(cs_program.dim_x, cs_program.dim_y, cs_program.dim_z);
    DebugState.IncDispatch();

    prof_call.reset();
    ResetBindings(true);
}

void Rasterizer::DispatchIndirect(VAddr address, u32 offset, u32 size) {
    DbgProf::Scope prof_scope{DbgProf::Dispatch};
    ++dbg_dispatch_count;
    DbgProf::FrameLog::Dispatch();
    DebugFpsTick();
    RENDERER_TRACE;

    FlushPeriodically();
    scheduler.PopPendingOperations();
    if (Xray::Active()) {
        Xray::Get().SafePoint();
    }

    const auto& cs_program = liverpool->GetCsRegs();
    const ComputePipeline* pipeline = [&] {
        DbgProf::Scope prof_get{DbgProf::GetPipeline};
        return pipeline_cache.GetComputePipeline();
    }();
    if (!pipeline) {
        return;
    }

    ReportPartialDispatch(cs_program, pipeline->GetStage(Shader::SwStage::Compute).pgm_hash, true);
    if (!BindResources(pipeline)) {
        return;
    }

    const auto [buffer, base] = buffer_cache.ObtainBuffer(address + offset, size);
    needs_barrier |= runtime.IsBufferAccessed(buffer, base, size);
    bound_buffers.emplace_back(buffer, base, size, vk::AccessFlagBits2::eIndirectCommandRead);

    ApplyGuestCsSync();
    if (needs_barrier) {
        runtime.FlushBarriers();
    }

    Breadcrumb::compute.Record(pipeline->GetStage(Shader::SwStage::Compute).pgm_hash, 0);
    scheduler.EndRendering();
    if (Xray::Capturing()) {
        Xray::Get().OnDispatch(pipeline, true);
    }
    {
        DbgProf::Scope prof_bind{DbgProf::PipeBindRes};
        pipeline->BindResources(set_writes, push_data, table_sets);
    }

    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline->Handle());
    std::optional<DbgProf::Scope> prof_call{std::in_place, DbgProf::DispatchCall};
    cmdbuf.dispatchIndirect(buffer->Handle(), base);
    DebugState.IncDispatch();

    prof_call.reset();
    ResetBindings(true);
}

void Rasterizer::FlushPeriodically() {
    if (submit_draw_interval == 0) {
        return;
    }
    if (const u64 tick = scheduler.CurrentTick(); tick != last_submit_tick) {
        last_submit_tick = tick;
        draws_since_submit = 0;
    }
    if (++draws_since_submit >= submit_draw_interval) {
        scheduler.Flush();
    }
}

u64 Rasterizer::Flush() {
    const u64 current_tick = scheduler.CurrentTick();
    SubmitInfo info{};
    scheduler.Flush(info);
    return current_tick;
}

void Rasterizer::Finish() {
    scheduler.Finish();
}

struct DbgLastTable {
    const Shader::Info* info{};
    u32 image_index{};
};
static DbgLastTable dbg_last_table;
static u64 dbg_current_tick = 0;
static std::map<u64, u32> dbg_index_bufs;

void Rasterizer::OnSubmit() {
    buffer_cache.TickFrame();
    pipeline_cache.OnSubmit();
    if (const auto dump_dir = texture_cache.DebugDumpRenderTargets(); !dump_dir.empty()) {
        DebugDumpTables(dump_dir);
    }
    texture_cache.ProcessDownloadImages();
    texture_cache.RunGarbageCollector();
    runtime.TickFrame();
}

void Rasterizer::DebugDumpTables(const std::string& dir) {
    namespace fs = std::filesystem;
    auto write_file = [&](const std::string& name, const void* data, u64 size) {
        std::ofstream out{fs::path{dir} / name, std::ios::binary};
        out.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
    };
    std::ofstream meta{fs::path{dir} / "table_meta.txt"};
    auto* memory = Core::Memory::Instance();
    if (dbg_last_table.info) {
        const auto& info = *dbg_last_table.info;
        const auto& image = info.images[dbg_last_table.image_index];
        const auto table = image.descriptor_table.GetSharp(info);
        const u64 base = table.base_address;
        const u64 size = table.GetSize();
        const bool modified = buffer_cache.IsRegionGpuModified(base, size);
        std::vector<u8> guest(size);
        const bool guest_ok = memory->IsValidGpuMapping(base, size) &&
                              (memory->CopySparseMemory(base, guest.data(), size), true);
        std::vector<u8> readdesc(size);
        const bool readdesc_ok =
            info.read_descriptor_memory && info.read_descriptor_memory(base, readdesc.data(), size);
        if (guest_ok) {
            write_file("table_guest.bin", guest.data(), size);
        }
        if (readdesc_ok) {
            write_file("table_readdesc.bin", readdesc.data(), size);
        }
        const u32 flat_offset = image.sharp_fetch.offsets[0];
        const u64 flat_dwords = u64{image.descriptor_count} * 8;
        if (flat_offset + flat_dwords <= info.flattened_ud_buf.size()) {
            write_file("table_flat.bin", info.flattened_ud_buf.data() + flat_offset,
                       flat_dwords * 4);
        }
        meta << fmt::format(
            "table_addr={:#x} size={:#x} stride_dw={} offset_dw={} count={} shader={:#x} "
            "gpu_modified={} guest_ok={} readdesc_ok={} flat_offset_dw={}\n",
            base, size, image.descriptor_stride_dw, image.descriptor_offset_dw,
            image.descriptor_count - 1, info.pgm_hash, modified, guest_ok, readdesc_ok,
            flat_offset);
    } else {
        meta << "no table bound\n";
    }
    for (const auto& [addr, size] : dbg_index_bufs) {
        const u64 dump_size = std::min<u64>(size, 8u << 20);
        const u64 gpu_dump_size = std::min<u64>(size, 32u << 20);
        const bool modified = buffer_cache.IsRegionGpuModified(addr, gpu_dump_size);
        bool ok = memory->IsValidGpuMapping(addr, gpu_dump_size);
        if (ok) {
            std::vector<u8> data(gpu_dump_size);
            memory->CopySparseMemory(addr, data.data(), gpu_dump_size);
            write_file(fmt::format("index_buffer_{:x}_cpu.bin", addr), data.data(), gpu_dump_size);
            buffer_cache.ReadMemory(addr, gpu_dump_size, false, false, true);
            memory->CopySparseMemory(addr, data.data(), gpu_dump_size);
            write_file(fmt::format("index_buffer_{:x}_gpu.bin", addr), data.data(), gpu_dump_size);
        }
        const bool modified_after = buffer_cache.IsRegionGpuModified(addr, gpu_dump_size);
        meta << fmt::format("index_buffer addr={:#x} size={:#x} dumped={:#x} gpu_modified_before={} "
                            "gpu_modified_after_readback={} ok={}\n",
                            addr, size, gpu_dump_size, modified, modified_after, ok);
    }
}

void Rasterizer::DebugProbeIndexBuffer(const Shader::Info& stage) {
    static const bool enabled = std::getenv("SHADPS4_RT_DUMP_DIR") != nullptr;
    static std::set<u64> probed;
    if (!enabled || probed.size() >= 24 || stage.dbg_index_buffers.empty() ||
        !probed.insert(stage.pgm_hash).second) {
        return;
    }
    constexpr VAddr base = 0xa019000000ull;
    constexpr u64 size = 16u << 20;
    auto* memory = Core::Memory::Instance();
    const bool modified = buffer_cache.IsRegionGpuModified(base, size);
    std::vector<u32> data(size / 4);
    memory->CopySparseMemory(base, reinterpret_cast<u8*>(data.data()), size);
    std::string before;
    for (u32 slot = 0; slot < 4; ++slot) {
        u64 nonzero = 0;
        for (u64 i = 0; i < (1u << 20); ++i) {
            nonzero += data[slot * (1u << 20) + i] != 0;
        }
        before += fmt::format(" {}", nonzero);
    }
    buffer_cache.ReadMemory(base, size, false, false, true);
    memory->CopySparseMemory(base, reinterpret_cast<u8*>(data.data()), size);
    std::string after;
    for (u32 slot = 0; slot < 4; ++slot) {
        u64 nonzero = 0;
        for (u64 i = 0; i < (1u << 20); ++i) {
            nonzero += data[slot * (1u << 20) + i] != 0;
        }
        after += fmt::format(" {}", nonzero);
    }
    LOG_WARNING(Render_Vulkan,
                "DBG index probe at draw: shader={:#x} gpu_modified={} nonzero_per_4MB_slot "
                "before_readback=[{} ] after_readback=[{} ]",
                stage.pgm_hash, modified, before, after);
}

void Rasterizer::OnFence() {
    texture_cache.ProcessDownloadImages();
}

void Rasterizer::OnGuestCsSync(u32 kind) {
    if (!CsFlushBarrierEnabled()) {
        return;
    }
    if (kind < dbg_csf_events.size()) {
        ++dbg_csf_events[kind];
    }
    if (cs_dispatched_since_sync) {
        cs_sync_pending = true;
        cs_dispatched_since_sync = false;
    }
}

void Rasterizer::ApplyGuestCsSync() {
    if (cs_sync_pending) {
        runtime.AddComputeWriteDependency();
        if (needs_barrier) {
            ++dbg_csf_merged;
        } else {
            ++dbg_csf_forced;
        }
        needs_barrier = true;
        cs_sync_pending = false;
    }
    cs_dispatched_since_sync = true;
}

static void DebugTableStats(const Shader::Info& stage) {
    static const bool enabled = std::getenv("SHADPS4_RT_DUMP_DIR") != nullptr;
    if (!enabled) {
        return;
    }
    static std::set<std::pair<u64, u32>> logged_buffers;
    for (u32 b = 0; b < stage.buffers.size(); ++b) {
        const auto sharp = stage.buffers[b].GetSharp(stage);
        const u64 base_address = sharp.base_address;
        const u64 size = sharp.GetSize();
        if (base_address < 0xa019000000ull + 0x2000000ull && base_address + size > 0xa019000000ull &&
            logged_buffers.insert({stage.pgm_hash, b}).second) {
            LOG_WARNING(Render_Vulkan,
                        "DBG index-range buffer: shader={:#x} stage={} binding={} base={:#x} "
                        "size={:#x} is_written={}",
                        stage.pgm_hash, static_cast<u32>(stage.hw_stage), b, base_address, size,
                        stage.buffers[b].is_written);
        }
    }
    for (const auto& image_desc : stage.images) {
        if (image_desc.descriptor_count == 0) {
            continue;
        }
        dbg_last_table = {&stage, static_cast<u32>(&image_desc - stage.images.data())};
    }
    static std::set<std::tuple<u64, u32, u64>> logged_bases;
    static std::map<u64, u32> bases_per_shader;
    for (u32 n = 0; n < stage.dbg_index_buffers.size(); ++n) {
        const auto& entry = stage.dbg_index_buffers[n];
        AmdGpu::Buffer buf{};
        if (entry.is_binding) {
            if (entry.binding < stage.buffers.size()) {
                buf = stage.buffers[entry.binding].GetSharp(stage);
            }
        } else {
            buf = entry.resource.GetSharp(stage);
        }
        const u64 base_address = buf.base_address;
        if (base_address != 0) {
            dbg_index_bufs[base_address] = buf.GetSize();
        }
        if (bases_per_shader[stage.pgm_hash] < 8 &&
            logged_bases.insert({stage.pgm_hash, n, base_address}).second) {
            ++bases_per_shader[stage.pgm_hash];
            LOG_WARNING(Render_Vulkan,
                        "DBG index buffer base: shader={:#x} n={} is_binding={} binding={} "
                        "base={:#x} size={:#x} tick={}",
                        stage.pgm_hash, n, entry.is_binding, entry.binding, base_address,
                        buf.GetSize(), dbg_current_tick);
        }
    }
}

bool Rasterizer::BindResources(const Pipeline* pipeline) {
    DbgProf::Scope prof_scope{DbgProf::BindResources};
    if (IsComputeImageCopy(pipeline) || IsComputeMetaClear(pipeline) ||
        IsComputeImageClear(pipeline)) {
        return false;
    }

    set_write_index = 0;
    set_writes.clear();
    buffer_infos.clear();
    image_infos.clear();
    stage_image_writes.clear();
    table_sets.clear();

    size_t num_image_descriptors{};
    for (const auto* stage : pipeline->GetStages()) {
        if (stage) {
            num_image_descriptors += stage->samplers.size();
            for (const auto& image : stage->images) {
                if (image.descriptor_count == 0) {
                    num_image_descriptors += image.ActiveBindings(*stage);
                }
            }
        }
    }
    image_infos.reserve(num_image_descriptors);
    image_bindings.resize(num_image_descriptors);

    bool uses_dma = false;
    u32 num_images = 0;

    // Bind resource buffers and textures.
    Shader::Backend::Bindings binding{};
    push_data = MakeUserData(liverpool->regs);
    for (const auto* stage : pipeline->GetStages()) {
        if (!stage) {
            continue;
        }
        size_t num_plain_images = 0;
        for (const auto& image : stage->images) {
            num_plain_images += image.descriptor_count == 0;
        }
        set_writes.resize(set_writes.size() + stage->buffers.size() + num_plain_images +
                          stage->samplers.size());
        BindBuffers(*stage, binding, push_data);
        PrepareTextures(*stage, binding, num_images);
        dbg_current_tick = scheduler.CurrentTick();
        for (const auto& table_image : stage->images) {
            if (table_image.descriptor_count != 0) {
                ++dbg_table_draw_count;
                break;
            }
        }
        DebugTableStats(*stage);
        uses_dma |= stage->uses_dma;
    }
    BindTextures(num_images);
    if (uses_dma) {
        buffer_cache.SynchronizeDmaBuffers();
    }

    return true;
}

void Rasterizer::BindVertexBuffers(const GraphicsPipeline* pipeline) {
    DbgProf::Scope prof_scope{DbgProf::VertexIndexBind};
    Common::RecursiveSharedLock lock{mapped_ranges_mutex};
    const auto& regs = liverpool->regs;
    VertexInputs<vk::VertexInputAttributeDescription2EXT> attributes;
    VertexInputs<vk::VertexInputBindingDescription2EXT> bindings;
    VertexInputs<vk::VertexInputBindingDivisorDescriptionEXT> divisors;
    VertexInputs<AmdGpu::Buffer> guest_buffers;
    pipeline->GetVertexInputs(attributes, bindings, divisors, guest_buffers,
                              regs.vgt_instance_step_rate_0, regs.vgt_instance_step_rate_1);

    if (instance.IsVertexInputDynamicState()) {
        // Update current vertex inputs.
        const auto cmdbuf = scheduler.CommandBuffer();
        cmdbuf.setVertexInputEXT(bindings, attributes);
    }

    if (bindings.empty()) {
        // If there are no bindings, there is nothing further to do.
        return;
    }

    struct BufferRange {
        VAddr base_address;
        VAddr end_address;
        const VideoCore::Buffer* buffer;
        u64 offset;

        [[nodiscard]] size_t GetSize() const {
            return end_address - base_address;
        }
    };

    // Build list of ranges covering the requested buffers
    VertexInputs<BufferRange> ranges{};
    for (const auto& buffer : guest_buffers) {
        const u64 mapped_size =
            buffer.base_address != 0 ? MappedSize(buffer.base_address, buffer.GetSize()) : 0;
        if (mapped_size != 0) {
            ranges.emplace_back(buffer.base_address, buffer.base_address + mapped_size);
        }
    }

    // Merge connecting ranges together
    VertexInputs<BufferRange> ranges_merged{};
    if (!ranges.empty()) {
        std::ranges::sort(ranges, [](const BufferRange& lhv, const BufferRange& rhv) {
            return lhv.base_address < rhv.base_address;
        });
        ranges_merged.emplace_back(ranges[0]);
        for (auto range : ranges) {
            auto& prev_range = ranges_merged.back();
            if (prev_range.end_address < range.base_address) {
                ranges_merged.emplace_back(range);
            } else {
                prev_range.end_address = std::max(prev_range.end_address, range.end_address);
            }
        }
    }

    // Map buffers for merged ranges
    for (auto& range : ranges_merged) {
        const u64 size = range.GetSize();
        std::tie(range.buffer, range.offset) = buffer_cache.ObtainBuffer(range.base_address, size);
        needs_barrier |= runtime.IsBufferAccessed(range.buffer, range.offset, size);
        bound_buffers.emplace_back(range.buffer, range.offset, size,
                                   vk::AccessFlagBits2::eVertexAttributeRead);
    }

    // Bind vertex buffers
    VertexInputs<vk::Buffer> host_buffers;
    VertexInputs<vk::DeviceSize> host_offsets;
    VertexInputs<vk::DeviceSize> host_sizes;
    VertexInputs<vk::DeviceSize> host_strides;
    for (const auto& buffer : guest_buffers) {
        const auto host_buffer_info =
            std::ranges::find_if(ranges_merged, [&](const BufferRange& range) {
                return buffer.base_address >= range.base_address &&
                       buffer.base_address < range.end_address;
            });
        const u64 mapped_size =
            buffer.base_address != 0 ? MappedSize(buffer.base_address, buffer.GetSize()) : 0;
        if (mapped_size != 0 && host_buffer_info != ranges_merged.cend()) {
            host_buffers.emplace_back(host_buffer_info->buffer->Handle());
            host_offsets.push_back(host_buffer_info->offset + buffer.base_address -
                                   host_buffer_info->base_address);
        } else {
            host_buffers.emplace_back(VK_NULL_HANDLE);
            host_offsets.push_back(0);
        }
        host_sizes.push_back(mapped_size);
        host_strides.push_back(buffer.GetStride());
    }

    const auto cmdbuf = scheduler.CommandBuffer();
    const auto num_buffers = guest_buffers.size();
    if (instance.IsVertexInputDynamicState()) {
        cmdbuf.bindVertexBuffers(0, num_buffers, host_buffers.data(), host_offsets.data());
    } else {
        cmdbuf.bindVertexBuffers2(0, num_buffers, host_buffers.data(), host_offsets.data(),
                                  host_sizes.data(), host_strides.data());
    }
}

void Rasterizer::BindIndexBuffer(u32 index_offset, bool is_indirect) {
    DbgProf::Scope prof_scope{DbgProf::VertexIndexBind};
    const auto& regs = liverpool->regs;

    // Figure out index type and size.
    const bool is_index16 = regs.index_buffer_type.index_type == AmdGpu::IndexType::Index16;
    const vk::IndexType index_type = is_index16 ? vk::IndexType::eUint16 : vk::IndexType::eUint32;
    const u32 index_size = is_index16 ? sizeof(u16) : sizeof(u32);
    const VAddr base_address = regs.index_base_address.Address<VAddr>();
    const VAddr index_address = base_address + u64(index_offset) * index_size;

    // Bind index buffer.
    const u32 num_indices =
        is_indirect ? regs.max_index_size : std::min(regs.num_indices, regs.max_index_size);
    const u64 requested_size = u64(num_indices) * index_size;
    const u64 mapped_size = base_address != 0 ? MappedSize(index_address, requested_size) : 0;
    u32 index_buffer_size = static_cast<u32>(Common::AlignDown(mapped_size, index_size));
    vk::Buffer index_buffer{};
    u64 buffer_offset{};
    if (index_buffer_size != 0) {
        const auto [buffer, offset] = buffer_cache.ObtainBuffer(index_address, index_buffer_size);
        needs_barrier |= runtime.IsBufferAccessed(buffer, offset, index_buffer_size);
        bound_buffers.emplace_back(buffer, offset, index_buffer_size,
                                   vk::AccessFlagBits2::eIndexRead);
        index_buffer = buffer->Handle();
        buffer_offset = offset;
    } else if (!instance.IsMaintenance6Supported()) {
        const auto* null_buffer = buffer_cache.GetNullIndexBuffer();
        index_buffer_size = static_cast<u32>(null_buffer->SizeBytes());
        needs_barrier |= runtime.IsBufferAccessed(null_buffer, 0, index_buffer_size);
        bound_buffers.emplace_back(null_buffer, 0, index_buffer_size,
                                   vk::AccessFlagBits2::eIndexRead);
        index_buffer = null_buffer->Handle();
    }

    const auto cmdbuf = scheduler.CommandBuffer();
    if (instance.IsMaintenance5Supported()) {
        cmdbuf.bindIndexBuffer2KHR(index_buffer, buffer_offset, index_buffer_size, index_type);
    } else {
        cmdbuf.bindIndexBuffer(index_buffer, buffer_offset, index_type);
    }
}

void Rasterizer::ResetBindings(bool is_compute) {
    DbgProf::Scope prof_scope{DbgProf::ResetBindings};
    for (auto& image_id : bound_images) {
        auto& image = texture_cache.GetImage(image_id);
        if (image.binding.is_target || image.binding.is_storage) {
            image.InvalidateSubrects();
        }
        image.binding = {};
    }
    for (const auto& bound : bound_buffers) {
        if (bound.src_access & vk::AccessFlagBits2::eShaderWrite) {
            buffer_cache.ResolveRetiredWrite(bound.buffer, bound.offset, bound.size);
        }
    }
    buffer_cache.ReleaseRetiredArenas();
    for (const auto [buffer, offset, size, src_access] : bound_buffers) {
        const auto dst_stage = is_compute ? vk::PipelineStageFlagBits2::eComputeShader
                                          : vk::PipelineStageFlagBits2::eAllGraphics;
        runtime.AccessBuffer(buffer, offset, size, dst_stage, src_access);
    }
    bound_images.clear();
    bound_buffers.clear();
    needs_barrier = false;
}

bool Rasterizer::IsComputeMetaClear(const Pipeline* pipeline) {
    if (!pipeline->IsCompute()) {
        return false;
    }

    // Most of the time when a metadata is updated with a shader it gets cleared. It means
    // we can skip the whole dispatch and update the tracked state instead. Also, it is not
    // intended to be consumed and in such rare cases (e.g. HTile introspection, CRAA) we
    // will need its full emulation anyways.
    const auto& info = pipeline->GetStage(Shader::SwStage::Compute);

    // Assume if a shader reads metadata, it is a copy shader.
    for (const auto& desc : info.buffers) {
        const VAddr address = desc.GetSharp(info).base_address;
        if (!desc.IsSpecial() && !desc.is_written && texture_cache.IsMeta(address)) {
            return false;
        }
    }

    // Metadata surfaces are tiled and thus need address calculation to be written properly.
    // If a shader wants to encode HTILE, for example, from a depth image it will have to compute
    // proper tile address from dispatch invocation id. This address calculation contains an xor
    // operation so use it as a heuristic for metadata writes that are probably not clears.
    if (!info.has_bitwise_xor) {
        // Assume if a shader writes metadata without address calculation, it is a clear shader.
        for (const auto& desc : info.buffers) {
            const VAddr address = desc.GetSharp(info).base_address;
            if (!desc.IsSpecial() && desc.is_written && texture_cache.ClearMeta(address)) {
                // Assume all slices were updates
                LOG_TRACE(Render_Vulkan, "Metadata update skipped");
                return true;
            }
        }
    }
    return false;
}

bool Rasterizer::IsComputeImageCopy(const Pipeline* pipeline) {
    if (!pipeline->IsCompute()) {
        return false;
    }

    // Ensure shader only has 2 bound buffers
    const auto& cs_pgm = liverpool->GetCsRegs();
    const auto& info = pipeline->GetStage(Shader::SwStage::Compute);
    if (cs_pgm.num_thread_x.full != 64 || info.buffers.size() < 2 || info.buffers.size() > 3 ||
        !info.images.empty()) {
        return false;
    }

    // Those 2 buffers must both be formatted. One must be source and another destination.
    const auto& desc0 = info.buffers[0];
    const auto& desc1 = info.buffers[1];
    if (!desc0.is_formatted || !desc1.is_formatted || desc0.is_written == desc1.is_written) {
        return false;
    }
    if (info.buffers.size() == 3 && info.buffers[2].buffer_type != Shader::BufferType::Flatbuf) {
        return false;
    }

    // Buffers must have the same size and each thread of the dispatch must copy 1 dword of data
    const AmdGpu::Buffer buf0 = desc0.GetSharp(info);
    const AmdGpu::Buffer buf1 = desc1.GetSharp(info);
    if (buf0.GetSize() != buf1.GetSize() || cs_pgm.dim_x != (buf0.GetSize() / 256)) {
        return false;
    }

    // Find images the buffer alias
    const auto image0_id = texture_cache.FindImageFromRange(buf0.base_address, buf0.GetSize());
    if (!image0_id) {
        return false;
    }
    const auto image1_id =
        texture_cache.FindImageFromRange(buf1.base_address, buf1.GetSize(), false);
    if (!image1_id) {
        return false;
    }

    // Image copy must be valid
    VideoCore::Image& image0 = texture_cache.GetImage(image0_id);
    VideoCore::Image& image1 = texture_cache.GetImage(image1_id);
    if (image0.info.guest_size != image1.info.guest_size ||
        image0.info.pitch != image1.info.pitch || image0.info.guest_size != buf0.GetSize() ||
        image0.info.num_bits != image1.info.num_bits) {
        return false;
    }

    // Perform image copy
    VideoCore::Image& src_image = desc0.is_written ? image1 : image0;
    VideoCore::Image& dst_image = desc0.is_written ? image0 : image1;
    runtime.CopyColorAndDepth(&src_image, &dst_image);
    if (Xray::Capturing()) {
        Xray::Get().OnImageCopy("compute", src_image, desc0.is_written ? image0_id : image1_id);
    }
    return true;
}

bool Rasterizer::IsComputeImageClear(const Pipeline* pipeline) {
    if (!pipeline->IsCompute()) {
        return false;
    }

    // Ensure shader only has 2 bound buffers
    const auto& cs_pgm = liverpool->GetCsRegs();
    const auto& info = pipeline->GetStage(Shader::SwStage::Compute);
    if (cs_pgm.num_thread_x.full != 64 || info.buffers.size() < 2 || info.buffers.size() > 3 ||
        !info.images.empty()) {
        return false;
    }

    // From those 2 buffers, first must hold the clear vector and second the image being cleared
    const auto& desc0 = info.buffers[0];
    const auto& desc1 = info.buffers[1];
    if (desc0.is_formatted || !desc1.is_formatted || desc0.is_written || !desc1.is_written) {
        return false;
    }
    if (info.buffers.size() == 3 && info.buffers[2].buffer_type != Shader::BufferType::Flatbuf) {
        return false;
    }

    // First buffer must have size of vec4 and second the size of a single layer
    const AmdGpu::Buffer buf0 = desc0.GetSharp(info);
    const AmdGpu::Buffer buf1 = desc1.GetSharp(info);
    const u32 buf1_bpp = AmdGpu::NumBitsPerBlock(buf1.GetDataFmt());
    if (buf0.GetSize() != 16 || (cs_pgm.dim_x * 128ULL * (buf1_bpp / 8)) != buf1.GetSize()) {
        return false;
    }

    // Find image the buffer alias
    const auto image1_id =
        texture_cache.FindImageFromRange(buf1.base_address, buf1.GetSize(), false);
    if (!image1_id) {
        return false;
    }

    // Image clear must be valid and number of component must match
    VideoCore::Image& image1 = texture_cache.GetImage(image1_id);
    if (image1.info.guest_size != buf1.GetSize() || image1.info.num_bits != buf1_bpp ||
        image1.info.props.is_depth ||
        AmdGpu::NumComponents(buf1.GetDataFmt()) != vk::componentCount(image1.info.pixel_format)) {
        return false;
    }

    // Perform image clear
    const float* values = reinterpret_cast<float*>(buf0.base_address);
    const vk::ClearValue clear = {
        .color = {.float32 = std::array<float, 4>{values[0], values[1], values[2], values[3]}},
    };
    const VideoCore::SubresourceRange range = {
        .base =
            {
                .level = 0,
                .layer = 0,
            },
        .extent = image1.info.resources,
    };
    runtime.ClearImage(&image1, range, clear);
    return true;
}

void Rasterizer::BindBuffers(const Shader::Info& stage, Shader::Backend::Bindings& binding,
                             Shader::PushData& push_data) {
    DbgProf::Scope prof_scope{DbgProf::BindBuffers};
    Common::RecursiveSharedLock lock{mapped_ranges_mutex};
    const u64 alignment = instance.StorageMinAlignment();
    for (const auto& desc : stage.buffers) {
        const auto src_access =
            vk::AccessFlagBits2::eShaderRead |
            (desc.is_written ? vk::AccessFlagBits2::eShaderWrite : vk::AccessFlagBits2::eNone);
        if (desc.IsSpecial()) {
            if (desc.buffer_type == Shader::BufferType::GdsBuffer) {
                const auto* gds_buf = buffer_cache.GetGdsBuffer();
                buffer_infos.emplace_back(gds_buf->Handle(), 0, gds_buf->SizeBytes());
                needs_barrier |=
                    runtime.IsBufferAccessed(gds_buf, 0, gds_buf->SizeBytes(), desc.is_written);
                bound_buffers.emplace_back(gds_buf, 0, gds_buf->SizeBytes(), src_access);
            } else if (desc.buffer_type == Shader::BufferType::Flatbuf) {
                auto& vk_buffer = buffer_cache.GetStreamBuffer();
                const u32 ubo_size =
                    std::max(1u, std::min<u32>(stage.DeviceFlatDwords(), stage.flattened_ud_buf.size())) *
                    sizeof(u32);
                DbgProf::Scope prof_flat{DbgProf::FlatbufCopy};
                const u64 offset =
                    vk_buffer.Copy(stage.flattened_ud_buf.data(), ubo_size, alignment);
                buffer_infos.emplace_back(vk_buffer.Handle(), offset, ubo_size);
            } else if (desc.buffer_type == Shader::BufferType::ClipPlanes) {
                // Permutations compiled without enabled planes never read the buffer, so the
                // declared binding is satisfied with a null descriptor instead of a copy.
                if (liverpool->regs.clipper_control.user_clip_plane_enable == 0) {
                    buffer_infos.emplace_back(VK_NULL_HANDLE, 0, VK_WHOLE_SIZE);
                } else {
                    auto& vk_buffer = buffer_cache.GetStreamBuffer();
                    std::array<float, AmdGpu::NUM_CLIP_PLANES * 4> planes{};
                    for (u32 i = 0; i < AmdGpu::NUM_CLIP_PLANES; ++i) {
                        const auto& plane = liverpool->regs.clip_user_data[i];
                        planes[i * 4 + 0] = std::bit_cast<float>(plane.data_x);
                        planes[i * 4 + 1] = std::bit_cast<float>(plane.data_y);
                        planes[i * 4 + 2] = std::bit_cast<float>(plane.data_z);
                        planes[i * 4 + 3] = std::bit_cast<float>(plane.data_w);
                    }
                    const u32 ubo_size = static_cast<u32>(sizeof(planes));
                    const u64 offset = vk_buffer.Copy(planes.data(), ubo_size, alignment);
                    buffer_infos.emplace_back(vk_buffer.Handle(), offset, ubo_size);
                }
            } else if (desc.buffer_type == Shader::BufferType::BdaPagetable) {
                const auto* bda_buffer = buffer_cache.GetBdaPageTableBuffer();
                buffer_infos.emplace_back(bda_buffer->Handle(), 0, bda_buffer->SizeBytes());
            } else if (desc.buffer_type == Shader::BufferType::FaultBuffer) {
                const auto* fault_buffer = buffer_cache.GetFaultBuffer();
                buffer_infos.emplace_back(fault_buffer->Handle(), 0, fault_buffer->SizeBytes());
            } else if (desc.buffer_type == Shader::BufferType::SharedMemory) {
                auto& lds_buffer = buffer_cache.GetStreamBuffer();
                const auto& cs_program = liverpool->GetCsRegs();
                const auto lds_size = cs_program.SharedMemSize() * cs_program.NumWorkgroups();
                const auto [data, offset] = lds_buffer.Map(lds_size, alignment);
                std::memset(data, 0, lds_size);
                lds_buffer.Commit();
                buffer_infos.emplace_back(lds_buffer.Handle(), offset, lds_size);
            } else {
                UNREACHABLE_MSG("Unexpected buffer type {}", u32(desc.buffer_type));
            }
        } else {
            const auto vsharp = desc.GetSharp(stage);
            std::optional<DbgProf::Scope> prof_mapped{std::in_place, DbgProf::MappedCalc};
            const auto [clamped_size, extent_size] =
                vsharp.base_address != 0
                    ? MappedSizeAndExtent(vsharp.base_address, vsharp.GetSize())
                    : std::pair<u64, u64>{0, 0};
            prof_mapped.reset();
            if (vsharp.base_address != 0) {
                DebugLogMappedClamp(stage, vsharp.base_address, vsharp.GetSize(), clamped_size,
                                    extent_size);
            }
            const u64 size = desc.is_written ? clamped_size : extent_size;
            if (size == 0) {
                buffer_infos.emplace_back(VK_NULL_HANDLE, 0, VK_WHOLE_SIZE);
            } else {
                if (size != vsharp.GetSize()) {
                    LOG_DEBUG(Render, "Clamped size from {} to {} for stage {:#x}",
                              vsharp.GetSize(), size, stage.pgm_hash);
                }
                VideoCore::ObtainBufferFlags flags = {};
                if (desc.is_written) {
                    flags |= VideoCore::ObtainBufferFlags::IsWritten;
                }
                if (desc.is_formatted) {
                    flags |= VideoCore::ObtainBufferFlags::IsTexelBuffer;
                }
                const bool invalidate_first =
                    desc.is_written && VideoCore::TextureCache::LazyGpuHashEnabled();
                if (invalidate_first) {
                    DbgProf::Scope prof_inv{DbgProf::InvalidateFromGpu};
                    texture_cache.InvalidateMemoryFromGPU(vsharp.base_address, size);
                }
                const auto [buffer, offset] =
                    buffer_cache.ObtainBuffer(vsharp.base_address, size, flags);
                const u64 offset_aligned = Common::AlignDown(offset, alignment);
                const u64 adjust = offset - offset_aligned;
                if (adjust % 4 != 0) {
                    LOG_WARNING(Render_Vulkan, "Buffer binding in shader {:#x} isn't dword aligned",
                                stage.pgm_hash);
                }
                push_data.AddOffset(binding.buffer, adjust);
                buffer_infos.emplace_back(buffer->Handle(), offset_aligned, size + adjust);
                bound_buffers.emplace_back(buffer, offset, size, src_access);
                if (desc.is_written && !invalidate_first) {
                    // Raw storage-buffer writes can also make an aliased cached image stale.
                    DbgProf::Scope prof_inv{DbgProf::InvalidateFromGpu};
                    texture_cache.InvalidateMemoryFromGPU(vsharp.base_address, size);
                }
                DbgProf::Scope prof_acc{DbgProf::BufAccessed};
                needs_barrier |= runtime.IsBufferAccessed(buffer, offset, size, desc.is_written);
            }
        }

        auto& set_write = set_writes[set_write_index++];
        set_write.dstSet = VK_NULL_HANDLE;
        set_write.dstBinding = binding.unified++;
        set_write.dstArrayElement = 0;
        set_write.descriptorCount = 1;
        set_write.descriptorType = vk::DescriptorType::eStorageBuffer;
        set_write.pBufferInfo = &buffer_infos.back();
        ++binding.buffer;
    }
}

void Rasterizer::ResolveImageBinding(const Shader::Info& stage,
                                     const Shader::ImageResource& image_desc, u32 image_idx,
                                     u32 i, const AmdGpu::Image& representative,
                                     ImageBinding& out) {
    const u32 num_bindings = image_desc.NumBindings(stage);
    const auto tsharp = image_desc.GetSharp(stage, image_desc.descriptor_count != 0 ? i : 0);
    const auto data_fmt = tsharp.GetDataFmt();
    const auto num_fmt = tsharp.GetNumberFmt();
    bool promote_to_array = false;
    if (image_desc.descriptor_count != 0 && tsharp) {
        const auto elem_view = tsharp.GetViewType(image_desc.is_array);
        const auto rep_view = representative.GetViewType(image_desc.is_array);
        const bool same_class =
            AmdGpu::IsInteger(num_fmt) == AmdGpu::IsInteger(representative.GetNumberFmt()) &&
            tsharp.GetNumberConversion() == representative.GetNumberConversion();
        if (elem_view != rep_view || !same_class) {
            promote_to_array = same_class && TablePromoteEnabled() &&
                               elem_view == AmdGpu::ImageType::Color2D &&
                               rep_view == AmdGpu::ImageType::Color2DArray &&
                               tsharp.Address() != 0 &&
                               data_fmt != AmdGpu::DataFormat::FormatInvalid;
            static std::mutex reported_mutex;
            static std::set<std::tuple<u64, u32, int>> reported;
            bool report = false;
            {
                std::scoped_lock lk{reported_mutex};
                report = reported.insert({stage.pgm_hash, image_idx, static_cast<int>(elem_view)})
                             .second;
            }
            if (report) {
                LOG_WARNING(Render_Vulkan,
                            "Incompatible image descriptor array element {} in shader {:#x} "
                            "resource {} (view {} vs {}, int {} vs {}, conv {} vs {}, fmt {} vs {}, "
                            "nfmt {}, elem {}x{}x{} levels {} addr {:#x}, expected_type {}, "
                            "action {}), further mismatches of this view type are not reported",
                            i, stage.pgm_hash, image_idx, static_cast<int>(elem_view),
                            static_cast<int>(rep_view), AmdGpu::IsInteger(num_fmt),
                            AmdGpu::IsInteger(representative.GetNumberFmt()),
                            static_cast<int>(tsharp.GetNumberConversion()),
                            static_cast<int>(representative.GetNumberConversion()),
                            static_cast<int>(data_fmt), static_cast<int>(representative.GetDataFmt()),
                            static_cast<int>(num_fmt), u32(tsharp.width) + 1,
                            u32(tsharp.height) + 1, u32(tsharp.depth) + 1, tsharp.NumLevels(),
                            tsharp.Address(), image_desc.descriptor_expected_type,
                            promote_to_array ? "promote-2darray" : "null");
            }
            TableMismatchCount(promote_to_array);
            if (!promote_to_array) {
                out.image_id = {};
                return;
            }
        }
    }
    if (tsharp.Address() == 0 || data_fmt == AmdGpu::DataFormat::FormatInvalid) {
        out.image_id = {};
        return;
    }

    if (!memory->IsValidGpuMapping(tsharp.Address(), 0) || !magic_enum::enum_contains(data_fmt) ||
        !magic_enum::enum_contains(num_fmt)) {
        LOG_WARNING(Render_Vulkan,
                    "Rejecting invalid T# address={:#x}, pitch={}, width={}, "
                    "data_format={}, num_format={}",
                    tsharp.Address(), tsharp.pitch, tsharp.width, static_cast<u32>(data_fmt),
                    static_cast<u32>(num_fmt));
        out.image_id = {};
        return;
    }

    const Shader::MipStorageFallbackMode mip_fallback_mode = image_desc.mip_fallback_mode;
    auto& [image_id, desc] = out;
    std::construct_at(&desc, tsharp, image_desc);
    if (promote_to_array) {
        desc.view_info.type = AmdGpu::ImageType::Color2DArray;
    }

    if (mip_fallback_mode == Shader::MipStorageFallbackMode::ConstantIndex) {
        ASSERT(num_bindings == 1);
        desc.view_info.range.base.level += image_desc.constant_mip_index;
        desc.view_info.range.extent.levels = 1;
    } else if (mip_fallback_mode == Shader::MipStorageFallbackMode::DynamicIndex) {
        desc.view_info.range.base.level += i;
        desc.view_info.range.extent.levels = 1;
    }

    image_id = texture_cache.FindImage(desc);
    auto* image = &texture_cache.GetImage(image_id);
    if (auto depth_image_id = texture_cache.GetAssociatedDepth(*image)) {
        // If this image has an associated depth image, it's a stencil attachment.
        // Redirect the access to the actual depth-stencil buffer.
        image_id = depth_image_id;
        image = &texture_cache.GetImage(image_id);
    }
    if (desc.IsSubrectTexture(image->info)) {
        return;
    }
    if (image->binding.is_bound) {
        // The image is already bound. In case if it is about to be used as storage we
        // need to force general layout on it.
        image->binding.force_general |= image_desc.is_written;
    }
    image->binding.is_bound = 1u;
}

void Rasterizer::PrepareTextures(const Shader::Info& stage, Shader::Backend::Bindings& binding,
                                 u32& num_images) {
    DbgProf::Scope prof_scope{DbgProf::PrepareTextures};
    u32 num_plain_images = 0;
    for (const auto& image : stage.images) {
        num_plain_images += image.descriptor_count == 0;
    }
    auto& stage_writes = stage_image_writes.emplace_back(StageImageWrites{
        .first_image_binding = num_images,
        .first_set_write = set_write_index,
        .num_set_writes = num_plain_images,
    });
    set_write_index += stage_writes.num_set_writes;
    u32 write_slot = 0;

    // To emulate storing to explicit mip levels, build a descriptor array with each mip level.
    const auto write_image_descriptor = [&](u32 array_size, u32 span, bool is_storage) {
        auto& set_write = set_writes[stage_writes.first_set_write + write_slot++];
        set_write.dstSet = VK_NULL_HANDLE;
        set_write.dstBinding = binding.unified;
        set_write.dstArrayElement = 0;
        set_write.descriptorCount = array_size;
        set_write.descriptorType =
            is_storage ? vk::DescriptorType::eStorageImage : vk::DescriptorType::eSampledImage;
        binding.unified += span;
    };

    for (u32 image_idx = 0; image_idx < stage.images.size(); ++image_idx) {
        const auto& image_desc = stage.images[image_idx];
        if (image_desc.descriptor_count != 0) {
            table_sets.push_back(AcquireTableSet(stage, image_desc));
            continue;
        }
        const u32 num_bindings = image_desc.NumBindings(stage);
        const u32 active_bindings = image_desc.ActiveBindings(stage);
        for (u32 i = 0; i < active_bindings; ++i) {
            ResolveImageBinding(stage, image_desc, image_idx, i, AmdGpu::Image{},
                                image_bindings[num_images++]);
        }

        write_image_descriptor(active_bindings, num_bindings, image_desc.is_written);
    }

    for (const auto& sampler : stage.samplers) {
        auto ssharp = sampler.GetSharp(stage);
        if (!ssharp.Valid() || (ssharp.border_color_type.Value() == AmdGpu::BorderColor::Custom &&
                                liverpool->regs.ta_bc_base.Address() == 0)) {
            LOG_WARNING(Render_Vulkan,
                        "Rejecting invalid S# max_aniso={}, filter_mode={}, mip_filter={}, "
                        "border_color_type={}, border_color_base={:#x}",
                        static_cast<u32>(ssharp.max_aniso.Value()),
                        static_cast<u32>(ssharp.filter_mode.Value()),
                        static_cast<u32>(ssharp.mip_filter.Value()),
                        static_cast<u32>(ssharp.border_color_type.Value()),
                        liverpool->regs.ta_bc_base.Address());
            ssharp = AmdGpu::Sampler{};
        }
        const auto vk_sampler =
            texture_cache.GetSampler(ssharp, liverpool->regs.ta_bc_base, sampler.is_depth);
        image_infos.emplace_back(vk_sampler, VK_NULL_HANDLE, vk::ImageLayout::eGeneral);
        auto& set_write = set_writes[set_write_index++];
        set_write.dstSet = VK_NULL_HANDLE;
        set_write.dstBinding = binding.unified++;
        set_write.dstArrayElement = 0;
        set_write.descriptorCount = 1;
        set_write.descriptorType = vk::DescriptorType::eSampler;
        set_write.pImageInfo = &image_infos.back();
    }
}

Rasterizer::TableSlot Rasterizer::MakeTableSlot(ImageBinding& entry) {
    TableSlot slot{};
    const auto info = MakeImageInfo(entry, true);
    slot.view = info.imageView;
    slot.layout = info.imageLayout;
    if (!entry.image_id) {
        return slot;
    }
    const auto& image = texture_cache.GetImage(entry.image_id);
    slot.image_id = entry.image_id;
    slot.image_uid = image.image_uid;
    slot.image_begin = image.info.guest_address;
    slot.image_end = slot.image_begin + std::max<u64>(image.info.guest_size, 1);
    slot.desc_begin = entry.desc.info.guest_address;
    slot.desc_end = slot.desc_begin + std::max<u64>(entry.desc.info.guest_size, 1);
    return slot;
}

void Rasterizer::IndexTableSlots(ResolvedTable& resolved) {
    resolved.images.clear();
    resolved.image_set.clear();
    resolved.ranges.clear();
    resolved.image_uids.clear();
    resolved.range_lo = ~VAddr{0};
    resolved.range_hi = 0;
    const auto add_range = [&](VAddr begin, VAddr end) {
        if (!resolved.ranges.empty() &&
            resolved.ranges.back() == std::pair<VAddr, VAddr>{begin, end}) {
            return;
        }
        resolved.ranges.emplace_back(begin, end);
        resolved.range_lo = std::min(resolved.range_lo, begin);
        resolved.range_hi = std::max(resolved.range_hi, end);
    };
    u64 last_uid = 0;
    for (const auto& slot : resolved.slots) {
        if (!slot.image_id) {
            continue;
        }
        if (resolved.images.empty() || slot.image_uid != last_uid) {
            last_uid = slot.image_uid;
            if (resolved.image_uids.insert(slot.image_uid).second) {
                resolved.images.push_back(slot.image_id);
                resolved.image_set.insert(slot.image_id);
            }
        }
        add_range(slot.image_begin, slot.image_end);
        add_range(slot.desc_begin, slot.desc_end);
    }
}

std::unique_ptr<VideoCore::Buffer> Rasterizer::AcquireTableRecords(u64 bytes) {
    for (auto it = free_table_buffers.begin(); it != free_table_buffers.end(); ++it) {
        if (*it && (*it)->size_bytes == bytes && (*it)->mapped_data.size() >= bytes) {
            auto buffer = std::move(*it);
            free_table_buffers.erase(it);
            return buffer;
        }
    }
    if (free_table_buffers.size() >= 32) {
        free_table_buffers.erase(free_table_buffers.begin());
    }
    return std::make_unique<VideoCore::Buffer>(instance, 0, bytes, VideoCore::MemoryType::Stream,
                                               "TableRecords");
}

Rasterizer::TableUpdate Rasterizer::UpdateTableSlots(const Shader::Info& stage,
                                                     const Shader::ImageResource& image_desc,
                                                     ResolvedTable& resolved,
                                                     const AmdGpu::Image& representative,
                                                     u32 extent) {
    constexpr u32 MaxRounds = 4;
    constexpr size_t MaxTrackedIds = 64;
    const auto give_up = [](std::atomic<u64>& counter) {
        Bump(counter);
        return TableUpdate::Full;
    };
    const u32 count = image_desc.descriptor_count;
    const auto& fetch = image_desc.sharp_fetch;
    const u32 first = fetch.offsets[0];
    bool contiguous = std::to_underlying(fetch.summary) !=
                      std::to_underlying(std::remove_cvref_t<decltype(fetch)>::Summary::Invalid);
    if (fetch.summary != std::remove_cvref_t<decltype(fetch)>::Summary::SingleLoad) {
        contiguous &= fetch.load_mask == 0xff;
        for (u32 k = 0; k < fetch.offsets.size(); ++k) {
            contiguous &= fetch.offsets[k] == first + k;
        }
    }
    const size_t record_dwords = size_t{count} * 8;
    if (!contiguous || extent == 0 || extent > count ||
        stage.flattened_ud_buf.size() < first + record_dwords ||
        resolved.records.size() != record_dwords) {
        return give_up(dbg_inc.other);
    }
    const u32* records = stage.flattened_ud_buf.data() + first;
    const u32 image_idx = static_cast<u32>(&image_desc - stage.images.data());

    const u64 dirty_end = texture_cache.GpuDirtyPosition();
    if (resolved.dirty_position < texture_cache.GpuDirtyBase()) {
        return give_up(dbg_inc.other);
    }
    table_dirty_ids.clear();
    for (u64 at = resolved.dirty_position; at < dirty_end; ++at) {
        const auto image_id = texture_cache.GpuDirtyAt(at);
        if (resolved.image_set.contains(image_id) &&
            std::ranges::find(table_dirty_ids, image_id) == table_dirty_ids.end()) {
            table_dirty_ids.push_back(image_id);
        }
    }

    u64 event_position = resolved.event_position;
    u64 layout_position = resolved.layout_position;
    const auto collect = [&]() {
        table_events.clear();
        table_layout_uids.clear();
        if (!texture_cache.CollectEvents(event_position, resolved.range_lo, resolved.range_hi,
                                         table_events)) {
            return false;
        }
        const u64 layout_base = VideoCore::Image::table_layout_base;
        const auto& layout_log = VideoCore::Image::table_layout_log;
        if (layout_position < layout_base) {
            return false;
        }
        for (u64 at = layout_position; at < layout_base + layout_log.size(); ++at) {
            const u64 uid = layout_log[at - layout_base];
            if (resolved.image_uids.contains(uid) &&
                std::ranges::find(table_layout_uids, uid) == table_layout_uids.end()) {
                table_layout_uids.push_back(uid);
            }
        }
        layout_position = layout_base + layout_log.size();
        if (table_layout_uids.size() > MaxTrackedIds || table_dirty_ids.size() > MaxTrackedIds) {
            return false;
        }
        std::ranges::sort(table_events);
        size_t merged = 0;
        for (size_t i = 0; i < table_events.size(); ++i) {
            if (merged != 0 && table_events[i].first <= table_events[merged - 1].second) {
                table_events[merged - 1].second =
                    std::max(table_events[merged - 1].second, table_events[i].second);
            } else {
                table_events[merged++] = table_events[i];
            }
        }
        table_events.resize(merged);
        return true;
    };
    const auto hit_by_event = [&](VAddr begin, VAddr end) {
        const auto it = std::ranges::upper_bound(table_events, begin, {},
                                                 &std::pair<VAddr, VAddr>::second);
        return it != table_events.end() && it->first < end;
    };

    const u32 old_extent = static_cast<u32>(resolved.slots.size());
    table_redo.assign(extent, 0);
    table_redo_list.clear();
    const auto mark = [&](u32 index, std::atomic<u64>& counter) {
        table_redo[index] = 1;
        table_redo_list.push_back(index);
        Bump(counter);
    };
    const auto mark_kept = [&](bool with_dirty) {
        const bool check_events = !table_events.empty();
        const bool check_layouts = !table_layout_uids.empty();
        const bool check_dirty = with_dirty && !table_dirty_ids.empty();
        if (!check_events && !check_layouts && !check_dirty) {
            return;
        }
        for (u32 i = 0; i < std::min(extent, old_extent); ++i) {
            const auto& slot = resolved.slots[i];
            if (table_redo[i] || !slot.image_id) {
                continue;
            }
            if (check_events && (hit_by_event(slot.image_begin, slot.image_end) ||
                                 hit_by_event(slot.desc_begin, slot.desc_end))) {
                mark(i, dbg_inc.event);
            } else if (check_layouts && std::ranges::find(table_layout_uids, slot.image_uid) !=
                                            table_layout_uids.end()) {
                mark(i, dbg_inc.layout);
            } else if (check_dirty && std::ranges::find(table_dirty_ids, slot.image_id) !=
                                          table_dirty_ids.end()) {
                mark(i, dbg_inc.dirty);
            }
        }
    };

    if (!collect()) {
        return give_up(dbg_inc.other);
    }
    const bool data_changed =
        std::memcmp(records, resolved.records.data(), record_dwords * sizeof(u32)) != 0;
    if (data_changed || extent > old_extent) {
        for (u32 i = 0; i < extent; ++i) {
            if (i >= old_extent || std::memcmp(records + size_t{i} * 8,
                                               resolved.records.data() + size_t{i} * 8,
                                               8 * sizeof(u32)) != 0) {
                mark(i, dbg_inc.dwords);
            }
        }
    }
    mark_kept(true);
    Bump(dbg_inc.seen, extent);
    if (table_redo_list.size() > 32 && table_redo_list.size() * 4 > size_t{extent} * 3) {
        return give_up(dbg_inc.wide);
    }

    bool infos_changed = extent != old_extent;
    bool images_changed = infos_changed;
    resolved.slots_valid = false;
    resolved.slots.resize(extent);
    size_t done = 0;
    for (u32 round = 0; done < table_redo_list.size(); ++round) {
        if (round == MaxRounds) {
            return give_up(dbg_inc.other);
        }
        const size_t end = table_redo_list.size();
        table_entries.resize(end - done);
        for (size_t k = done; k < end; ++k) {
            ResolveImageBinding(stage, image_desc, image_idx, table_redo_list[k], representative,
                                table_entries[k - done]);
        }
        RefreshBoundImages(table_entries);
        for (size_t k = done; k < end; ++k) {
            auto& slot = resolved.slots[table_redo_list[k]];
            const TableSlot fresh = MakeTableSlot(table_entries[k - done]);
            const bool same_image =
                fresh.image_id == slot.image_id && fresh.image_uid == slot.image_uid;
            infos_changed |= !same_image || fresh.view != slot.view || fresh.layout != slot.layout;
            images_changed |= !same_image || fresh.image_begin != slot.image_begin ||
                              fresh.image_end != slot.image_end ||
                              fresh.desc_begin != slot.desc_begin ||
                              fresh.desc_end != slot.desc_end;
            slot = fresh;
        }
        Bump(dbg_inc.redone, end - done);
        done = end;
        if (!collect()) {
            return give_up(dbg_inc.other);
        }
        mark_kept(false);
    }
    for (const u32 index : table_redo_list) {
        const auto& slot = resolved.slots[index];
        if (!slot.image_id) {
            continue;
        }
        const auto* image = texture_cache.PeekImage(slot.image_id);
        if (!image || !image->IsRegistered() || image->image_uid != slot.image_uid) {
            return give_up(dbg_inc.other);
        }
    }
    if (images_changed) {
        IndexTableSlots(resolved);
    }
    resolved.dirty_position = dirty_end;
    resolved.event_position = event_position;
    resolved.layout_position = layout_position;
    resolved.slots_valid = true;
    return infos_changed || data_changed ? TableUpdate::Rewrite : TableUpdate::Kept;
}

vk::DescriptorSet Rasterizer::AcquireTableSet(const Shader::Info& stage,
                                              const Shader::ImageResource& image_desc) {
    const u64 prof_start = DbgProf::Enabled() ? DbgProf::Now() : 0;
    const auto prof_done = [&](DbgProf::Cat cat) {
        if (prof_start) {
            DbgProf::Get().ns[cat].fetch_add(DbgProf::Now() - prof_start,
                                             std::memory_order_relaxed);
            DbgProf::Get().calls[cat].fetch_add(1, std::memory_order_relaxed);
        }
    };
    auto& heap = pipeline_cache.GetDescHeap();
    while (!pending_table_frees.empty() && scheduler.IsFree(pending_table_frees.front().tick)) {
        heap.FreeTableSet(pending_table_frees.front().count, pending_table_frees.front().set);
        pending_table_frees.pop_front();
    }
    while (!pending_table_buffers.empty() &&
           scheduler.IsFree(pending_table_buffers.front().tick)) {
        if (TableIncrementalEnabled() && free_table_buffers.size() < 32) {
            free_table_buffers.push_back(std::move(pending_table_buffers.front().buffer));
        }
        pending_table_buffers.pop_front();
    }

    const auto table = image_desc.descriptor_table.GetSharp(stage);
    const u32 count = image_desc.descriptor_count;
    const u64 size = std::min<u64>(table.GetSize(), u64{count - 1} * image_desc.descriptor_stride_dw * 4);
    const u32 flags = u32{image_desc.is_array} | (u32{image_desc.is_depth} << 1) |
                      (u32{image_desc.is_r128} << 2) | (u32{image_desc.is_written} << 3) |
                      (static_cast<u32>(image_desc.mip_fallback_mode) << 4);
    const TableKey key{static_cast<u64>(table.base_address),
                       size,
                       image_desc.descriptor_stride_dw,
                       image_desc.descriptor_offset_dw,
                       count,
                       image_desc.descriptor_expected_type,
                       flags,
                       static_cast<u32>(image_desc.post_op),
                       image_desc.post_op_dw1_mask};
    auto& resolved = resolved_tables[key];
    const u64 generation = stage.TableGeneration(image_desc);
    const u64 frame = pipeline_cache.FrameCounter();
    const auto refresh_dirty = [&]() {
        const u64 position = texture_cache.GpuDirtyPosition();
        if (resolved.dirty_position == position) {
            return true;
        }
        if (resolved.dirty_position < texture_cache.GpuDirtyBase()) {
            return false;
        }
        for (u64 at = resolved.dirty_position; at < position; ++at) {
            const auto image_id = texture_cache.GpuDirtyAt(at);
            if (!resolved.image_set.contains(image_id)) {
                continue;
            }
            auto& image = texture_cache.GetImage(image_id);
            if (!image.IsRegistered()) {
                return false;
            }
            const u64 saved_layout_epoch = VideoCore::Image::table_epoch;
            texture_cache.UpdateImage(image_id);
            const auto layout = image.info.props.is_depth
                                    ? vk::ImageLayout::eDepthStencilReadOnlyOptimal
                                    : vk::ImageLayout::eShaderReadOnlyOptimal;
            needs_barrier |= runtime.Transit(&image, layout, vk::PipelineStageFlagBits2::eAllCommands,
                                             vk::AccessFlagBits2::eShaderRead);
            VideoCore::Image::table_epoch = saved_layout_epoch;
        }
        resolved.dirty_position = position;
        return true;
    };
    u32 invalid_reason = 0;
    const auto events_clean = [&]() {
        u64 event_end = resolved.event_position;
        if (texture_cache.EventPosition() != event_end) {
            table_events.clear();
            if (!texture_cache.CollectEvents(event_end, resolved.range_lo, resolved.range_hi,
                                             table_events)) {
                invalid_reason = 3;
                return false;
            }
            for (const auto& [begin, end] : table_events) {
                for (const auto& range : resolved.ranges) {
                    if (begin < range.second && range.first < end) {
                        invalid_reason = 3;
                        return false;
                    }
                }
            }
        }
        const u64 layout_end = VideoCore::Image::table_layout_base +
                               VideoCore::Image::table_layout_log.size();
        if (resolved.layout_position != layout_end) {
            if (resolved.layout_position < VideoCore::Image::table_layout_base) {
                invalid_reason = 4;
                return false;
            }
            for (u64 at = resolved.layout_position; at < layout_end; ++at) {
                if (resolved.image_uids.contains(
                        VideoCore::Image::table_layout_log[at - VideoCore::Image::table_layout_base])) {
                    invalid_reason = 4;
                    return false;
                }
            }
        }
        resolved.event_position = event_end;
        resolved.layout_position = layout_end;
        return true;
    };
    if (resolved.set && generation != ~0ull && resolved.generation == generation &&
        events_clean() && refresh_dirty()) {
        if (resolved.frame != frame) {
            DbgProf::Scope prof_touch{DbgProf::TableTouch};
            for (const auto image_id : resolved.images) {
                texture_cache.TouchImageId(image_id);
            }
            resolved.frame = frame;
        }
        prof_done(DbgProf::TableHit);
        if (Xray::Capturing()) {
            Xray::Get().OnTable(stage, image_desc, true);
        }
        return resolved.set;
    }

    if (DbgProf::Enabled()) {
        const u32 reason = !resolved.set ? 0
                           : generation == ~0ull || resolved.generation != generation ? 1
                           : invalid_reason != 0                                        ? invalid_reason
                                                                                       : 2;
        ++dbg_rebuild_reason[reason];
    }
    const u64 dirty_position_at_start = texture_cache.GpuDirtyPosition();
    const u32 extent = stage.TableExtent(image_desc);
    const u32 image_idx = static_cast<u32>(&image_desc - stage.images.data());
    const AmdGpu::Image representative = image_desc.GetSharp(stage);
    std::optional<DbgProf::Scope> prof_resolve{std::in_place, DbgProf::TblResolve};
    const u32 first_record = image_desc.sharp_fetch.offsets[0];
    const std::tuple<u32, bool, u32> representative_class{
        static_cast<u32>(representative.GetViewType(image_desc.is_array)),
        AmdGpu::IsInteger(representative.GetNumberFmt()),
        static_cast<u32>(representative.GetNumberConversion())};
    TableUpdate update = TableUpdate::Full;
    if (TableIncrementalEnabled() && !Xray::Capturing() && generation != ~0ull && resolved.set &&
        resolved.slots_valid && resolved.count == count &&
        resolved.representative == representative_class) {
        update = UpdateTableSlots(stage, image_desc, resolved, representative, extent);
    }
    if (update == TableUpdate::Kept) {
        prof_resolve.reset();
        Bump(dbg_inc.kept);
        resolved.generation = generation;
        resolved.data_generation = generation;
        if (resolved.frame != frame) {
            for (const auto image_id : resolved.images) {
                texture_cache.TouchImageId(image_id);
            }
            resolved.frame = frame;
        }
        prof_done(DbgProf::TableRebuild);
        return resolved.set;
    }
    if (update == TableUpdate::Full) {
        Bump(dbg_inc.full);
        resolved.slots_valid = false;
        table_entries.resize(extent);
        for (u32 i = 0; i < extent; ++i) {
            ResolveImageBinding(stage, image_desc, image_idx, i, representative, table_entries[i]);
        }
        RefreshBoundImages(table_entries);
        if (Xray::Capturing()) {
            Xray::Get().OnTable(stage, image_desc, false);
        }
        resolved.slots.clear();
        resolved.slots.reserve(extent);
        for (auto& entry : table_entries) {
            resolved.slots.push_back(MakeTableSlot(entry));
        }
        resolved.dirty_position = dirty_position_at_start;
        resolved.event_position = texture_cache.EventPosition();
        resolved.layout_position = VideoCore::Image::table_layout_base +
                                   VideoCore::Image::table_layout_log.size();
        IndexTableSlots(resolved);
    } else {
        Bump(dbg_inc.rewrite);
        if (resolved.frame != frame) {
            for (const auto image_id : resolved.images) {
                texture_cache.TouchImageId(image_id);
            }
        }
    }
    table_infos.clear();
    table_infos.reserve(count);
    u32 resolved_images = 0;
    for (const auto& slot : resolved.slots) {
        resolved_images += slot.image_id ? 1 : 0;
        table_infos.emplace_back(VK_NULL_HANDLE, slot.view, slot.layout);
    }
    table_infos.resize(count, vk::DescriptorImageInfo{VK_NULL_HANDLE, VK_NULL_HANDLE,
                                                      vk::ImageLayout::eGeneral});
    prof_resolve.reset();

    if (!resolved.data || generation == ~0ull || resolved.data_generation != generation) {
        const u64 bytes = u64{count} * 8 * sizeof(u32);
        auto fresh = AcquireTableRecords(bytes);
        ASSERT_MSG(fresh->mapped_data.size() >= bytes, "Table record buffer is not host mapped");
        const u32 first = first_record;
        ASSERT(stage.flattened_ud_buf.size() >= first + count * 8u);
        std::memcpy(fresh->mapped_data.data(), stage.flattened_ud_buf.data() + first, bytes);
        if (!fresh->is_coherent) {
            fresh->Flush(0, bytes);
        }
        if (resolved.data) {
            pending_table_buffers.push_back({scheduler.CurrentTick(), std::move(resolved.data)});
        }
        resolved.data = std::move(fresh);
        resolved.data_generation = generation;
    }
    if (TableIncrementalEnabled()) {
        const u32* records = stage.flattened_ud_buf.data() + first_record;
        resolved.records.assign(records, records + u64{count} * 8);
        resolved.representative = representative_class;
        resolved.slots_valid = true;
    }

    std::optional<DbgProf::Scope> prof_write{std::in_place, DbgProf::TblWrite};
    const vk::DescriptorSet set = heap.AllocateTableSet(count);
    const vk::DescriptorBufferInfo record_info{resolved.data->Handle(), 0,
                                               u64{count} * 8 * sizeof(u32)};
    const std::array<vk::WriteDescriptorSet, 2> writes = {{
        {
            .dstSet = set,
            .dstBinding = 0,
            .dstArrayElement = 0,
            .descriptorCount = count,
            .descriptorType = vk::DescriptorType::eSampledImage,
            .pImageInfo = table_infos.data(),
        },
        {
            .dstSet = set,
            .dstBinding = 1,
            .dstArrayElement = 0,
            .descriptorCount = 1,
            .descriptorType = vk::DescriptorType::eStorageBuffer,
            .pBufferInfo = &record_info,
        },
    }};
    instance.GetDevice().updateDescriptorSets(writes, {});
    prof_write.reset();
    if (resolved.set) {
        pending_table_frees.push_back({scheduler.CurrentTick(), resolved.count, resolved.set});
    }
    resolved.set = set;
    resolved.count = count;
    resolved.generation = generation;
    resolved.frame = frame;
    resolved.texture_epoch = texture_cache.Epoch();
    resolved.layout_epoch = VideoCore::Image::table_epoch;

    prof_done(DbgProf::TableRebuild);
    static const bool debug_enabled = std::getenv("SHADPS4_RT_DUMP_DIR") != nullptr;
    if (debug_enabled && (dbg_table_resolves++ % 64) == 0) {
        LOG_WARNING(Render_Vulkan,
                    "DBG table resolve: shader={:#x} table={:#x} count={} extent={} resolved={} "
                    "generation={} resolves={}",
                    stage.pgm_hash, static_cast<u64>(table.base_address), count, extent,
                    resolved_images, generation, dbg_table_resolves);
    }
    return set;
}

void Rasterizer::RefreshBoundImages(std::span<ImageBinding> bindings) {
    for (auto& [image_id, desc] : bindings) {
        if (!image_id) {
            continue;
        }
        auto& image = texture_cache.GetImage(image_id);
        if (!image.IsRegistered()) {
            image.binding = {};
            image_id = texture_cache.FindImage(desc);
        }
    }

    for (auto& [image_id, desc] : bindings) {
        if (!image_id) {
            continue;
        }
        auto& image = texture_cache.GetImage(image_id);
        if (desc.IsSubrectTexture(image.info)) {
            texture_cache.UpdateImage(image_id);
            runtime.RefreshSubrect(image, desc.info);
        }
    }
}

vk::DescriptorImageInfo Rasterizer::MakeImageInfo(ImageBinding& image_binding, bool table_image) {
    auto& [image_id, desc] = image_binding;
    const bool is_storage = desc.type == VideoCore::TextureCache::BindingType::Storage;
    if (!image_id) {
        return {VK_NULL_HANDLE, VK_NULL_HANDLE, vk::ImageLayout::eGeneral};
    }
    bound_images.emplace_back(image_id);

    auto& image = texture_cache.GetImage(image_id);
    DEBUG_ASSERT(image.IsRegistered());
    image.table_bound |= table_image;

    if (desc.IsSubrectTexture(image.info)) {
        auto& backing = image.FindBacking({desc.info.size.width, desc.info.size.height, 1},
                                          desc.info.num_samples);
        ASSERT(backing.subrect_valid);
        auto& view = image.FindView(desc.view_info, backing);
        needs_barrier |= runtime.Transit(
            &image, &backing, vk::ImageLayout::eShaderReadOnlyOptimal,
            vk::PipelineStageFlagBits2::eAllCommands, vk::AccessFlagBits2::eShaderRead);
        return {VK_NULL_HANDLE, *view.image_view, vk::ImageLayout::eShaderReadOnlyOptimal};
    }
    auto& image_view = texture_cache.FindTexture(image_id, desc);
    image.binding.is_storage |= is_storage;
    const auto binding = image.binding;

    // The image is either bound as storage in a separate descriptor or bound as render
    // target in feedback loop. Depth images are excluded because they can't be bound as
    // storage and feedback loop doesn't make sense for them
    if ((binding.force_general || binding.is_target) && !image.info.props.is_depth) {
        if (instance.IsAttachmentFeedbackLoopLayoutSupported() && image.binding.is_target) {
            needs_barrier |= runtime.Transit(
                &image, vk::ImageLayout::eAttachmentFeedbackLoopOptimalEXT,
                vk::PipelineStageFlagBits2::eAllGraphics, vk::AccessFlagBits2::eShaderRead);
        } else {
            needs_barrier |= runtime.Transit(
                &image, vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eAllCommands,
                vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
                desc.view_info.range);
        }
    } else {
        if (is_storage) {
            needs_barrier |= runtime.Transit(
                &image, vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eAllCommands,
                vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
                desc.view_info.range);
        } else {
            const auto new_layout = image.info.props.is_depth
                                        ? vk::ImageLayout::eDepthStencilReadOnlyOptimal
                                        : vk::ImageLayout::eShaderReadOnlyOptimal;
            needs_barrier |=
                runtime.Transit(&image, new_layout, vk::PipelineStageFlagBits2::eAllCommands,
                                vk::AccessFlagBits2::eShaderRead, desc.view_info.range);
        }
    }
    image.usage.storage |= is_storage;
    image.usage.texture |= !is_storage;

    return {VK_NULL_HANDLE, *image_view.image_view, image.backing->state.layout};
}

void Rasterizer::BindTextures(u32 num_images) {
    DbgProf::Scope prof_scope{DbgProf::BindTextures};
    const u32 first_image_info = image_infos.size();

    RefreshBoundImages(std::span{image_bindings.data(), num_images});
    for (u32 i = 0; i < num_images; ++i) {
        image_infos.push_back(MakeImageInfo(image_bindings[i], false));
    }

    for (const auto& stage_writes : stage_image_writes) {
        u32 image_binding_idx = stage_writes.first_image_binding;
        for (u32 i = 0; i < stage_writes.num_set_writes; ++i) {
            auto& set_write = set_writes[stage_writes.first_set_write + i];
            set_write.pImageInfo = &image_infos[first_image_info + image_binding_idx];
            image_binding_idx += set_write.descriptorCount;
        }
    }
}

RenderState Rasterizer::BeginRendering(const GraphicsPipeline* pipeline) {
    DbgProf::Scope prof_scope{DbgProf::BeginRendering};
    attachment_feedback_loop = false;
    const auto& regs = liverpool->regs;
    const auto& key = pipeline->GetGraphicsKey();
    RenderState state;
    state.width = instance.GetMaxFramebufferWidth();
    state.height = instance.GetMaxFramebufferHeight();
    state.num_layers = std::numeric_limits<u16>::max();
    state.num_color_attachments = std::bit_width(key.mrt_mask);
    bool has_attachment = false;
    for (auto cb = 0u; cb < state.num_color_attachments; ++cb) {
        auto& [image_id, desc] = cb_descs[cb];
        if (!image_id) {
            state.color_attachments[cb] = {};
            continue;
        }
        has_attachment = true;
        auto* image = &texture_cache.GetImage(image_id);
        if (!image->IsRegistered()) {
            image_id = bound_images.emplace_back(texture_cache.FindImage(desc));
            image = &texture_cache.GetImage(image_id);
        }
        texture_cache.UpdateImage(image_id);
        runtime.SetBackingSamples(image, key.color_samples[cb]);
        const auto& image_view = texture_cache.FindRenderTarget(image_id, desc);
        const auto slice = image_view.info.range.base.layer;
        const auto mip = image_view.info.range.base.level;

        const auto& col_buf = regs.color_buffers[cb];
        const bool is_clear = texture_cache.IsMetaCleared(col_buf.CmaskAddress(), slice);
        texture_cache.TouchMeta(col_buf.CmaskAddress(), slice, false);

        if (image->binding.is_bound) {
            ASSERT_MSG(!image->binding.force_general,
                       "Having image both as storage and render target is unsupported");
            runtime.FlushBarriers();
            needs_barrier |=
                runtime.Transit(image,
                                instance.IsAttachmentFeedbackLoopLayoutSupported()
                                    ? vk::ImageLayout::eAttachmentFeedbackLoopOptimalEXT
                                    : vk::ImageLayout::eGeneral,
                                vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                                vk::AccessFlagBits2::eColorAttachmentWrite |
                                    vk::AccessFlagBits2::eColorAttachmentRead);
            attachment_feedback_loop = true;
        } else {
            needs_barrier |= runtime.Transit(image, vk::ImageLayout::eColorAttachmentOptimal,
                                             vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                                             vk::AccessFlagBits2::eColorAttachmentWrite |
                                                 vk::AccessFlagBits2::eColorAttachmentRead,
                                             desc.view_info.range);
        }

        state.width = std::min<u32>(state.width, std::max(image->info.size.width >> mip, 1u));
        state.height = std::min<u32>(state.height, std::max(image->info.size.height >> mip, 1u));
        state.num_layers = std::min<u32>(state.num_layers, image_view.info.range.extent.layers);

        const auto clear_value =
            is_clear ? LiverpoolToVK::ColorBufferClearValue(col_buf) : vk::ClearValue{};
        auto& attachment = state.color_attachments[cb];
        attachment.image_view = *image_view.image_view;
        attachment.image_layout = image->backing->state.layout;
        attachment.clear_value = clear_value.color.uint32;
        attachment.is_clear = is_clear;

        image->usage.render_target = 1u;
    }
    for (u32 cb = state.num_color_attachments; cb < state.color_attachments.size(); ++cb) {
        state.color_attachments[cb] = {};
    }

    if (auto image_id = db_desc.image_id; image_id) {
        has_attachment = true;
        auto& desc = db_desc.desc;
        const auto htile_address = regs.depth_htile_data_base.GetAddress();
        const auto& image_view = texture_cache.FindDepthTarget(image_id, desc);
        auto& image = texture_cache.GetImage(image_id);

        const auto slice = image_view.info.range.base.layer;
        const bool is_depth_clear =
            (regs.depth_render_control.depth_clear_enable && regs.depth_control.depth_enable &&
             regs.depth_control.depth_write_enable) ||
            texture_cache.IsMetaCleared(htile_address, slice);
        const bool is_stencil_clear = regs.depth_render_control.stencil_clear_enable;
        texture_cache.TouchMeta(htile_address, slice, false);
        ASSERT(desc.view_info.range.extent.levels == 1 && image.IsRegistered());

        const bool has_stencil = image.info.props.has_stencil;
        // Stencil writes can be enabled while depth writes are off.
        const bool stencil_write =
            has_stencil && regs.depth_control.stencil_enable && !desc.view_info.is_storage;
        const auto new_layout = desc.view_info.is_storage
                                    ? has_stencil ? vk::ImageLayout::eDepthStencilAttachmentOptimal
                                                  : vk::ImageLayout::eDepthAttachmentOptimal
                                : stencil_write
                                    ? vk::ImageLayout::eDepthReadOnlyStencilAttachmentOptimal
                                : has_stencil ? vk::ImageLayout::eDepthStencilReadOnlyOptimal
                                              : vk::ImageLayout::eDepthReadOnlyOptimal;
        needs_barrier |= runtime.Transit(&image, new_layout,
                                         vk::PipelineStageFlagBits2::eEarlyFragmentTests |
                                             vk::PipelineStageFlagBits2::eLateFragmentTests,
                                         vk::AccessFlagBits2::eDepthStencilAttachmentWrite |
                                             vk::AccessFlagBits2::eDepthStencilAttachmentRead,
                                         desc.view_info.range);

        state.width = std::min<u32>(state.width, image.info.size.width);
        state.height = std::min<u32>(state.height, image.info.size.height);
        state.num_layers = std::min<u32>(state.num_layers, image_view.info.range.extent.layers);

        auto& attachment = state.depth_stencil_attachment;
        attachment.image_view = *image_view.image_view;
        attachment.image_layout = image.backing->state.layout;
        attachment.clear_value = {};
        attachment.is_clear = 0;

        if (regs.depth_buffer.DepthValid()) {
            attachment.clear_value[0] = is_depth_clear ? std::bit_cast<u32>(regs.depth_clear) : 0u;
            attachment.has_depth = true;
            attachment.depth_clear = is_depth_clear;
        }
        if (regs.depth_buffer.StencilValid()) {
            attachment.clear_value[1] = is_stencil_clear ? regs.stencil_clear : 0u;
            attachment.has_stencil = true;
            attachment.stencil_clear = is_stencil_clear;
        }

        image.usage.depth_target = true;
    } else {
        state.depth_stencil_attachment = {};
    }

    // Without attachments the area stays at the max framebuffer size. Draws cannot pass the
    // scissors, so bound it by them.
    if (!has_attachment) {
        state.num_layers = 1;
        const AmdGpu::Scissor scissor = regs.GetCombinedScissor();
        if (scissor.bottom_right_x > 0 && scissor.bottom_right_y > 0) {
            state.width = std::min<u32>(state.width, scissor.bottom_right_x);
            state.height = std::min<u32>(state.height, scissor.bottom_right_y);
        }
    }

    return state;
}

void Rasterizer::Resolve() {
    const auto& mrt0_hint = liverpool->last_cb_extent[0];
    const auto& mrt1_hint = liverpool->last_cb_extent[1];
    VideoCore::TextureCache::ImageDesc mrt0_desc{liverpool->regs.color_buffers[0], mrt0_hint};
    VideoCore::TextureCache::ImageDesc mrt1_desc{liverpool->regs.color_buffers[1], mrt1_hint};
    auto& mrt0_image = texture_cache.GetImage(texture_cache.FindImage(mrt0_desc, true));
    auto& mrt1_image = texture_cache.GetImage(texture_cache.FindImage(mrt1_desc, true));

    ScopeMarkerBegin(fmt::format("Resolve:MRT0={:#x}:MRT1={:#x}",
                                 liverpool->regs.color_buffers[0].Address(),
                                 liverpool->regs.color_buffers[1].Address()));
    runtime.ResolveImage(&mrt0_image, &mrt1_image, mrt0_desc.view_info.range,
                         mrt1_desc.view_info.range);
    ScopeMarkerEnd();
}

void Rasterizer::DepthStencilCopy(bool is_depth, bool is_stencil) {
    auto& regs = liverpool->regs;

    auto read_desc = VideoCore::TextureCache::ImageDesc(
        regs.depth_buffer, regs.depth_view, regs.depth_control,
        regs.depth_htile_data_base.GetAddress(), liverpool->last_db_extent, false);
    auto write_desc = VideoCore::TextureCache::ImageDesc(
        regs.depth_buffer, regs.depth_view, regs.depth_control,
        regs.depth_htile_data_base.GetAddress(), liverpool->last_db_extent, true);

    auto& read_image = texture_cache.GetImage(texture_cache.FindImage(read_desc));
    const auto write_id = texture_cache.FindImage(write_desc);
    auto& write_image = texture_cache.GetImage(write_id);
    // The copy destination is never bound as a target, so its stencil plane is linked here.
    texture_cache.AssociateStencil(write_id, write_desc.info);

    VideoCore::SubresourceRange sub_range;
    sub_range.base.layer = liverpool->regs.depth_view.slice_start;
    sub_range.extent.layers = liverpool->regs.depth_view.NumSlices() - sub_range.base.layer;

    ScopeMarkerBegin(fmt::format(
        "DepthStencilCopy:DR={:#x}:SR={:#x}:DW={:#x}:SW={:#x}", regs.depth_buffer.DepthAddress(),
        regs.depth_buffer.StencilAddress(), regs.depth_buffer.DepthWriteAddress(),
        regs.depth_buffer.StencilWriteAddress()));

    runtime.CopyDepthStencil(&read_image, &write_image, sub_range);
    if (Xray::Capturing()) {
        Xray::Get().OnImageCopy("depth_stencil", read_image, write_id);
    }

    ScopeMarkerEnd();
}

static void DebugIndexRangeWrite(const char* kind, VAddr dst, VAddr src, u32 num_bytes,
                                 const char* path) {
    static const bool enabled = std::getenv("SHADPS4_RT_DUMP_DIR") != nullptr;
    if (!enabled || dst >= 0xa019000000ull + 0x2000000ull || dst + num_bytes <= 0xa019000000ull) {
        return;
    }
    static std::map<std::string, u64> counts;
    const u64 count = counts[std::string{kind} + "/" + path]++;
    if (count == 0 || count % 2000 == 0) {
        LOG_WARNING(Render_Vulkan,
                    "DBG index-range write: kind={} path={} dst={:#x} src={:#x} size={:#x} "
                    "occurrence={}",
                    kind, path, dst, src, num_bytes, count);
    }
}

void Rasterizer::FillBuffer(VAddr address, u32 num_bytes, u32 value, bool is_gds) {
    if (!is_gds) {
        DebugIndexRangeWrite("fill", address, value, num_bytes,
                             buffer_cache.IsRegionGpuModified(address, num_bytes) ? "gpu"
                                                                                   : "host");
    }
    ASSERT_MSG(address % 4 == 0 && num_bytes % 4 == 0,
               "FillBuffer address and size must be a multiple of 4 bytes");
    if (!is_gds) {
        texture_cache.ClearMeta(address);
        if (!buffer_cache.IsRegionGpuModified(address, num_bytes)) {
            u32* buffer = std::bit_cast<u32*>(address);
            std::fill(buffer, buffer + (num_bytes / sizeof(u32)), value);
            return;
        }
    }
    const auto [buffer, offset] = [&] -> std::pair<const VideoCore::Buffer*, u64> {
        if (is_gds) {
            return {buffer_cache.GetGdsBuffer(), address};
        }
        return buffer_cache.ObtainBuffer(address, num_bytes,
                                         VideoCore::ObtainBufferFlags::IsWritten);
    }();
    runtime.FillBuffer(buffer, offset, num_bytes, value);
}

void Rasterizer::CopyBuffer(VAddr dst, VAddr src, u32 num_bytes, bool dst_gds, bool src_gds) {
    if (Xray::Capturing() && !dst_gds && !src_gds) {
        Xray::Get().OnBufferCopy(dst, src, num_bytes);
    }
    if (!dst_gds) {
        const bool host_copy = !buffer_cache.IsRegionGpuModified(dst, num_bytes) && !src_gds &&
                               !buffer_cache.IsRegionGpuModified(src, num_bytes) &&
                               !texture_cache.FindImageFromRange(src, num_bytes);
        DebugIndexRangeWrite("copy", dst, src, num_bytes, host_copy ? "host" : "gpu");
    }
    if (!dst_gds && !buffer_cache.IsRegionGpuModified(dst, num_bytes)) {
        if (!src_gds && !buffer_cache.IsRegionGpuModified(src, num_bytes) &&
            !texture_cache.FindImageFromRange(src, num_bytes)) {
            // Both buffers were not transferred to GPU yet. Can safely copy in host memory.
            std::memcpy(std::bit_cast<void*>(dst), std::bit_cast<void*>(src), num_bytes);
            return;
        }
    }
    texture_cache.InvalidateMemoryFromGPU(dst, num_bytes);
    const auto* gds_buffer = buffer_cache.GetGdsBuffer();
    const auto [src_buffer, src_offset] = [&] -> std::pair<const VideoCore::Buffer*, u64> {
        if (src_gds) {
            return {gds_buffer, src};
        }
        return buffer_cache.ObtainBuffer(src, num_bytes,
                                         VideoCore::ObtainBufferFlags::IsTexelBuffer);
    }();
    const auto [dst_buffer, dst_offset] = [&] -> std::pair<const VideoCore::Buffer*, u64> {
        if (dst_gds) {
            return {gds_buffer, dst};
        }
        return buffer_cache.ObtainBuffer(dst, num_bytes,
                                         VideoCore::ObtainBufferFlags::IsWritten |
                                             VideoCore::ObtainBufferFlags::IsTexelBuffer);
    }();
    const vk::BufferCopy copy = {
        .srcOffset = src_offset,
        .dstOffset = dst_offset,
        .size = num_bytes,
    };
    runtime.CopyBuffer(src_buffer, dst_buffer, std::span{&copy, 1});
}

u32 Rasterizer::ReadDataFromGds(u32 gds_offset) {
    auto* gds_buf = buffer_cache.GetGdsBuffer();
    u32 value;
    std::memcpy(&value, gds_buf->mapped_data.data() + gds_offset, sizeof(u32));
    return value;
}

bool Rasterizer::InvalidateMemory(VAddr addr, u64 size, bool assume_locks) {
    if (!IsMapped(addr, size)) {
        // Not GPU mapped memory, can skip invalidation logic entirely.
        return false;
    }
    buffer_cache.InvalidateMemory(addr, size, assume_locks);
    texture_cache.InvalidateMemory(addr, size);
    return true;
}

bool Rasterizer::ReadMemory(VAddr addr, u64 size, bool assume_locks) {
    if (!IsMapped(addr, size)) {
        // Not GPU mapped memory, can skip invalidation logic entirely.
        return false;
    }
    DbgProf::Scope prof_read{DbgProf::ReadGuestFault};
    buffer_cache.ReadMemory(addr, size, false, false, assume_locks);
    return true;
}

bool Rasterizer::IsMapped(VAddr addr, u64 size) {
    if (size == 0) {
        // There is no memory, so not mapped.
        return false;
    }
    if (static_cast<u64>(addr) > std::numeric_limits<u64>::max() - size) {
        // Memory range wrapped the address space, cannot be mapped.
        return false;
    }
    const auto range = decltype(mapped_ranges)::interval_type::right_open(addr, addr + size);

    Common::RecursiveSharedLock lock{mapped_ranges_mutex};
    return boost::icl::contains(mapped_ranges, range);
}

u64 Rasterizer::MappedSize(VAddr addr, u64 size) {
    Common::RecursiveSharedLock lock{mapped_ranges_mutex};
    const auto it = mapped_ranges.find(addr);
    if (it == mapped_ranges.end()) {
        return 0;
    }
    return std::min<u64>(size, it->upper() - addr);
}

std::pair<u64, u64> Rasterizer::MappedSizeAndExtent(VAddr addr, u64 size) {
    std::optional<Common::RecursiveSharedLock<Common::SxLock>> lock;
    if (!MappedFastEnabled()) {
        lock.emplace(mapped_ranges_mutex);
    }
    const u64 generation = mapped_generation.load(std::memory_order_relaxed);
    auto& entry = mapped_cache[((addr >> 4) ^ (size * 0x9E3779B97F4A7C15ull >> 40)) &
                               (mapped_cache.size() - 1)];
    if (entry.generation == generation && entry.addr == addr && entry.size == size) {
        return {entry.clamped, entry.extent};
    }
    const u64 clamped = MappedSize(addr, size);
    const u64 extent = MappedExtent(addr, size);
    entry = {addr, size, generation, clamped, extent};
    return {clamped, extent};
}

u64 Rasterizer::MappedExtent(VAddr addr, u64 size) {
    Common::RecursiveSharedLock lock{mapped_ranges_mutex};
    const auto it = mapped_ranges.find(addr);
    if (it == mapped_ranges.end()) {
        return 0;
    }
    const VAddr end = addr + size;
    auto last = it;
    for (auto next = std::next(it); next != mapped_ranges.end() && next->lower() < end; ++next) {
        last = next;
    }
    return std::min<u64>(size, last->upper() - addr);
}

void Rasterizer::DebugLogMappedClamp(const Shader::Info& stage, VAddr base, u64 vsharp_size,
                                     u64 clamped, u64 extent) {
    static const bool enabled = std::getenv("SHADPS4_RT_DUMP_DIR") != nullptr;
    static std::set<std::pair<u64, u64>> logged;
    if (!enabled || !logged.insert({stage.pgm_hash, base}).second) {
        return;
    }
    const bool is_index_buffer = base == 0xa019000000ull;
    if (!is_index_buffer && (extent <= clamped || extent - clamped <= 4096)) {
        return;
    }
    u32 islands = 0;
    std::string layout;
    ForEachMappedRangeInRange(base, vsharp_size, [&](const auto& range) {
        if (islands < 24) {
            layout += fmt::format(" [{:#x}+{:#x}]", u64{range.lower()},
                                  u64{range.upper() - range.lower()});
        }
        ++islands;
    });
    LOG_WARNING(Render_Vulkan,
                "DBG mapped clamp: shader={:#x} stage={} base={:#x} vsharp_size={:#x} "
                "clamped={:#x} extent={:#x} islands_in_range={} layout:{}",
                stage.pgm_hash, static_cast<u32>(stage.hw_stage), base, vsharp_size, clamped,
                extent, islands, layout);
}

void Rasterizer::MapMemory(VAddr addr, u64 size) {
    {
        std::scoped_lock lock{mapped_ranges_mutex};
        mapped_generation.fetch_add(1, std::memory_order_relaxed);
        mapped_ranges += decltype(mapped_ranges)::interval_type::right_open(addr, addr + size);
    }
}

void Rasterizer::RegisterMemory(VAddr addr, u64 size) {
    page_manager.OnGpuMap(addr, size);
    buffer_cache.InvalidateMemory(addr, size);
}

void Rasterizer::UnmapMemory(VAddr addr, u64 size) {
    buffer_cache.InvalidateMemory(addr, size);
    liverpool->SendCommand<true>([this, addr, size] { texture_cache.UnmapMemory(addr, size); });
    {
        std::scoped_lock lock{mapped_ranges_mutex};
        mapped_generation.fetch_add(1, std::memory_order_relaxed);
        mapped_ranges -= decltype(mapped_ranges)::interval_type::right_open(addr, addr + size);
    }
}

void Rasterizer::UpdateDynamicState(const GraphicsPipeline* pipeline, const bool is_indexed) const {
    DbgProf::Scope prof_scope{DbgProf::DynamicState};
    UpdateViewportScissorState();
    UpdateDepthStencilState();
    UpdatePrimitiveState(is_indexed);
    UpdateRasterizationState();
    UpdateColorBlendingState(pipeline);

    auto& dynamic_state = scheduler.GetDynamicState();
    dynamic_state.Commit(instance, scheduler.CommandBuffer());
}

void Rasterizer::UpdateViewportScissorState() const {
    const auto& regs = liverpool->regs;

    const AmdGpu::Scissor scsr = regs.GetCombinedScissor();

    boost::container::static_vector<vk::Viewport, AmdGpu::NUM_VIEWPORTS> viewports;
    boost::container::static_vector<vk::Rect2D, AmdGpu::NUM_VIEWPORTS> scissors;

    if (regs.polygon_control.enable_window_offset &&
        (regs.window_offset.window_x_offset != 0 || regs.window_offset.window_y_offset != 0)) {
        LOG_ERROR(Render_Vulkan,
                  "PA_SU_SC_MODE_CNTL.VTX_WINDOW_OFFSET_ENABLE support is not yet implemented.");
    }

    const auto& vp_ctl = regs.viewport_control;
    for (u32 i = 0; i < AmdGpu::NUM_VIEWPORTS; i++) {
        const auto& vp = regs.viewports[i];
        const auto& vp_d = regs.viewport_depths[i];
        if (vp.xscale == 0) {
            continue;
        }

        const auto zoffset = vp_ctl.zoffset_enable ? vp.zoffset : 0.f;
        const auto zscale = vp_ctl.zscale_enable ? vp.zscale : 1.f;

        vk::Viewport viewport{};

        // https://gitlab.freedesktop.org/mesa/mesa/-/blob/209a0ed/src/amd/vulkan/radv_pipeline_graphics.c#L688-689
        // https://gitlab.freedesktop.org/mesa/mesa/-/blob/209a0ed/src/amd/vulkan/radv_cmd_buffer.c#L3103-3109
        // When the clip space is ranged [-1...1], the zoffset is centered.
        // By reversing the above viewport calculations, we get the following:
        if (regs.clipper_control.clip_space == AmdGpu::ClipSpace::MinusWToW) {
            viewport.minDepth = zoffset - zscale;
            viewport.maxDepth = zoffset + zscale;
        } else {
            viewport.minDepth = zoffset;
            viewport.maxDepth = zoffset + zscale;
        }

        if (!instance.IsDepthRangeUnrestrictedSupported()) {
            // Unrestricted depth range not supported by device. Restrict to valid range.
            viewport.minDepth = std::max(viewport.minDepth, 0.f);
            viewport.maxDepth = std::min(viewport.maxDepth, 1.f);
        }

        if (regs.IsClipDisabled()) {
            // In case if clipping is disabled we patch the shader to convert vertex position
            // from screen space coordinates to NDC by defining a render space as full hardware
            // window range [0..16383, 0..16383] and setting the viewport to its size.
            viewport.x = 0.f;
            viewport.y = 0.f;
            viewport.width = float(std::min<u32>(instance.GetMaxViewportWidth(), 16_KB));
            viewport.height = float(std::min<u32>(instance.GetMaxViewportHeight(), 16_KB));
        } else {
            const auto xoffset = vp_ctl.xoffset_enable ? vp.xoffset : 0.f;
            const auto xscale = vp_ctl.xscale_enable ? vp.xscale : 1.f;
            const auto yoffset = vp_ctl.yoffset_enable ? vp.yoffset : 0.f;
            const auto yscale = vp_ctl.yscale_enable ? vp.yscale : 1.f;

            viewport.x = xoffset - xscale;
            viewport.y = yoffset - yscale;
            viewport.width = xscale * 2.0f;
            viewport.height = yscale * 2.0f;
        }

        viewports.push_back(viewport);

        auto vp_scsr = scsr;
        if (regs.mode_control.vport_scissor_enable) {
            vp_scsr.top_left_x =
                std::max(vp_scsr.top_left_x, s16(regs.viewport_scissors[i].top_left_x));
            vp_scsr.top_left_y =
                std::max(vp_scsr.top_left_y, s16(regs.viewport_scissors[i].top_left_y));
            vp_scsr.bottom_right_x =
                std::min(vp_scsr.bottom_right_x, s16(regs.viewport_scissors[i].bottom_right_x));
            vp_scsr.bottom_right_y =
                std::min(vp_scsr.bottom_right_y, s16(regs.viewport_scissors[i].bottom_right_y));
        }
        scissors.push_back({
            .offset = {vp_scsr.top_left_x, vp_scsr.top_left_y},
            .extent = {vp_scsr.GetWidth(), vp_scsr.GetHeight()},
        });
    }

    if (viewports.empty()) {
        // Vulkan requires providing at least one viewport.
        constexpr vk::Viewport empty_viewport = {
            .x = -1.0f,
            .y = -1.0f,
            .width = 1.0f,
            .height = 1.0f,
            .minDepth = 0.0f,
            .maxDepth = 1.0f,
        };
        constexpr vk::Rect2D empty_scissor = {
            .offset = {0, 0},
            .extent = {1, 1},
        };
        viewports.push_back(empty_viewport);
        scissors.push_back(empty_scissor);
    }

    auto& dynamic_state = scheduler.GetDynamicState();
    dynamic_state.SetViewports(viewports);
    dynamic_state.SetScissors(scissors);
}

void Rasterizer::UpdateDepthStencilState() const {
    const auto& regs = liverpool->regs;
    auto& dynamic_state = scheduler.GetDynamicState();

    const auto depth_test_enabled =
        regs.depth_control.depth_enable && regs.depth_buffer.DepthValid();
    dynamic_state.SetDepthTestEnabled(depth_test_enabled);
    if (depth_test_enabled) {
        dynamic_state.SetDepthWriteEnabled(regs.depth_control.depth_write_enable &&
                                           !regs.depth_render_control.depth_clear_enable);
        dynamic_state.SetDepthCompareOp(LiverpoolToVK::CompareOp(regs.depth_control.depth_func));
    }

    const auto depth_bounds_test_enabled = regs.depth_control.depth_bounds_enable;
    dynamic_state.SetDepthBoundsTestEnabled(depth_bounds_test_enabled);
    if (depth_bounds_test_enabled) {
        dynamic_state.SetDepthBounds(regs.depth_bounds_min, regs.depth_bounds_max);
    }

    const auto depth_bias_enabled = regs.polygon_control.NeedsBias();
    dynamic_state.SetDepthBiasEnabled(depth_bias_enabled);
    if (depth_bias_enabled) {
        const bool front = regs.polygon_control.enable_polygon_offset_front;
        dynamic_state.SetDepthBias(
            front ? regs.poly_offset.front_offset : regs.poly_offset.back_offset,
            regs.poly_offset.depth_bias,
            (front ? regs.poly_offset.front_scale : regs.poly_offset.back_scale) / 16.f);
    }

    const auto stencil_test_enabled =
        regs.depth_control.stencil_enable && regs.depth_buffer.StencilValid();
    dynamic_state.SetStencilTestEnabled(stencil_test_enabled);
    if (stencil_test_enabled) {
        const StencilOps front_ops{
            .fail_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_fail_front),
            .pass_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_zpass_front),
            .depth_fail_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_zfail_front),
            .compare_op = LiverpoolToVK::CompareOp(regs.depth_control.stencil_ref_func),
        };
        const StencilOps back_ops = regs.depth_control.backface_enable ? StencilOps{
            .fail_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_fail_back),
            .pass_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_zpass_back),
            .depth_fail_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_zfail_back),
            .compare_op = LiverpoolToVK::CompareOp(regs.depth_control.stencil_bf_func),
        } : front_ops;
        dynamic_state.SetStencilOps(front_ops, back_ops);

        const bool stencil_clear = regs.depth_render_control.stencil_clear_enable;
        const auto front = regs.stencil_ref_front;
        const auto back =
            regs.depth_control.backface_enable ? regs.stencil_ref_back : regs.stencil_ref_front;
        // GCN REPLACE_OP writes DB_STENCILREFMASK.STENCILOPVAL, so a face whose stencil ops
        // include ReplaceOp takes its Vulkan reference from op_val.
        const auto& sc = regs.stencil_control;
        const auto uses_op_val = [](AmdGpu::StencilFunc fail, AmdGpu::StencilFunc zpass,
                                    AmdGpu::StencilFunc zfail) {
            return fail == AmdGpu::StencilFunc::ReplaceOp ||
                   zpass == AmdGpu::StencilFunc::ReplaceOp ||
                   zfail == AmdGpu::StencilFunc::ReplaceOp;
        };
        const bool front_op =
            uses_op_val(sc.stencil_fail_front, sc.stencil_zpass_front, sc.stencil_zfail_front);
        const bool back_op =
            regs.depth_control.backface_enable
                ? uses_op_val(sc.stencil_fail_back, sc.stencil_zpass_back, sc.stencil_zfail_back)
                : front_op;
        const auto ref_conflict = [](AmdGpu::CompareFunc func, const AmdGpu::StencilRefMask& ref) {
            return func != AmdGpu::CompareFunc::Always && func != AmdGpu::CompareFunc::Never &&
                   ref.stencil_test_val != ref.stencil_op_val;
        };
        if ((front_op && ref_conflict(regs.depth_control.stencil_ref_func, front)) ||
            (back_op && regs.depth_control.backface_enable &&
             ref_conflict(regs.depth_control.stencil_bf_func, back))) {
            LOG_WARNING(Render_Vulkan, "Stencil test requires test_val while ReplaceOp requires "
                                       "op_val; the stencil test will use op_val");
        }
        dynamic_state.SetStencilReferences(front_op ? front.stencil_op_val : front.stencil_test_val,
                                           back_op ? back.stencil_op_val : back.stencil_test_val);
        dynamic_state.SetStencilWriteMasks(!stencil_clear ? front.stencil_write_mask : 0U,
                                           !stencil_clear ? back.stencil_write_mask : 0U);
        dynamic_state.SetStencilCompareMasks(front.stencil_mask, back.stencil_mask);
    }
}

void Rasterizer::UpdatePrimitiveState(const bool is_indexed) const {
    const auto& regs = liverpool->regs;
    auto& dynamic_state = scheduler.GetDynamicState();

    const auto is_list_topology = [](const AmdGpu::PrimitiveType type) {
        const auto topology = LiverpoolToVK::PrimitiveType(type);
        return topology == vk::PrimitiveTopology::ePointList ||
               topology == vk::PrimitiveTopology::eLineList ||
               topology == vk::PrimitiveTopology::eTriangleList ||
               topology == vk::PrimitiveTopology::eLineListWithAdjacency ||
               topology == vk::PrimitiveTopology::eTriangleListWithAdjacency;
    };
    const auto is_patch_list_topology = [](const AmdGpu::PrimitiveType type) {
        // Quad and rect lists are emulated using tessellation.
        return type == AmdGpu::PrimitiveType::PatchPrimitive ||
               type == AmdGpu::PrimitiveType::QuadList || type == AmdGpu::PrimitiveType::RectList;
    };

    const auto prim_restart =
        (regs.enable_primitive_restart & 1) != 0 &&
        (instance.IsListRestartSupported() || !is_list_topology(regs.primitive_type)) &&
        (instance.IsPatchListRestartSupported() || !is_patch_list_topology(regs.primitive_type));
    ASSERT_MSG(!is_indexed || !prim_restart || regs.primitive_restart_index == 0xFFFF ||
                   regs.primitive_restart_index == 0xFFFFFFFF,
               "Primitive restart index other than -1 is not supported yet");

    const auto cull_mode = LiverpoolToVK::IsPrimitiveCulled(regs.primitive_type)
                               ? LiverpoolToVK::CullMode(regs.polygon_control.CullingMode())
                               : vk::CullModeFlagBits::eNone;
    const auto front_face = LiverpoolToVK::FrontFace(regs.polygon_control.front_face);

    dynamic_state.SetPrimitiveRestartEnabled(prim_restart);
    dynamic_state.SetRasterizerDiscardEnabled(regs.clipper_control.dx_rasterization_kill);
    dynamic_state.SetCullMode(cull_mode);
    dynamic_state.SetFrontFace(front_face);
}

void Rasterizer::UpdateRasterizationState() const {
    const auto& regs = liverpool->regs;
    auto& dynamic_state = scheduler.GetDynamicState();
    dynamic_state.SetLineWidth(regs.line_control.Width());
}

void Rasterizer::UpdateColorBlendingState(const GraphicsPipeline* pipeline) const {
    const auto& regs = liverpool->regs;
    auto& dynamic_state = scheduler.GetDynamicState();
    dynamic_state.SetBlendConstants(regs.blend_constants);
    dynamic_state.SetColorWriteMasks(pipeline->GetGraphicsKey().write_masks);
    dynamic_state.SetAttachmentFeedbackLoopEnabled(attachment_feedback_loop);
}

void Rasterizer::ScopeMarkerBegin(const std::string_view& str, bool from_guest) {
    if ((from_guest && !EmulatorSettings.IsVkGuestMarkersEnabled()) ||
        (!from_guest && !EmulatorSettings.IsVkHostMarkersEnabled())) {
        return;
    }
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.beginDebugUtilsLabelEXT(vk::DebugUtilsLabelEXT{
        .pLabelName = str.data(),
    });
}

void Rasterizer::ScopeMarkerEnd(bool from_guest) {
    if ((from_guest && !EmulatorSettings.IsVkGuestMarkersEnabled()) ||
        (!from_guest && !EmulatorSettings.IsVkHostMarkersEnabled())) {
        return;
    }
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.endDebugUtilsLabelEXT();
}

void Rasterizer::ScopedMarkerInsert(const std::string_view& str, bool from_guest) {
    if ((from_guest && !EmulatorSettings.IsVkGuestMarkersEnabled()) ||
        (!from_guest && !EmulatorSettings.IsVkHostMarkersEnabled())) {
        return;
    }
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.insertDebugUtilsLabelEXT(vk::DebugUtilsLabelEXT{
        .pLabelName = str.data(),
    });
}

void Rasterizer::ScopedMarkerInsertColor(const std::string_view& str, const u32 color,
                                         bool from_guest) {
    if ((from_guest && !EmulatorSettings.IsVkGuestMarkersEnabled()) ||
        (!from_guest && !EmulatorSettings.IsVkHostMarkersEnabled())) {
        return;
    }
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.insertDebugUtilsLabelEXT(vk::DebugUtilsLabelEXT{
        .pLabelName = str.data(),
        .color = std::array<f32, 4>(
            {(f32)((color >> 16) & 0xff) / 255.0f, (f32)((color >> 8) & 0xff) / 255.0f,
             (f32)(color & 0xff) / 255.0f, (f32)((color >> 24) & 0xff) / 255.0f})});
}

std::thread::id Rasterizer::GetGpuCommandProcessorThread() {
    return liverpool->GetGpuCommandProcessorThread();
}

#ifdef __linux__
u32 Rasterizer::GetGpuCommandProcessorThreadId() {
    return liverpool->GetGpuCommandProcessorThreadId();
}
#endif

} // namespace Vulkan
