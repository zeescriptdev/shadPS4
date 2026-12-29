#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <string_view>

#include <fmt/format.h>
#include <magic_enum/magic_enum.hpp>

#include "common/logging/log.h"
#include "shader_recompiler/info.h"
#include "shader_recompiler/resource.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/amdgpu/pixel_format.h"
#include "video_core/amdgpu/resource.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/renderer_vulkan/vk_compute_pipeline.h"
#include "video_core/renderer_vulkan/vk_graphics_pipeline.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_xray.h"
#include "video_core/texture_cache/texture_cache.h"

#include <vulkan/vulkan_format_traits.hpp>

namespace Vulkan {

namespace {

namespace fs = std::filesystem;

constexpr u64 MaxImageBytes = 64ull << 20;
constexpr u64 MaxFrameBytes = 6ull << 30;
constexpr u32 MaxFrameDumps = 600;
constexpr u64 MaxPendingBytes = 1ull << 30;
constexpr u32 MaxSlices = 64;
constexpr u32 MaxLayers = 6;
constexpr u32 MaxSmallLayers = 64;
constexpr u64 MaxSmallArrayBytes = 16ull << 20;
constexpr u64 MaxTexturePackBytes = 256ull << 20;
constexpr u64 MinLoggedCopyBytes = 4096;
constexpr u32 MaxListedNulled = 16;
constexpr u32 FullTableLimit = 32;

u64 NowNs() {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now().time_since_epoch())
                                .count());
}

u32 EnvU32(const char* name, u32 fallback) {
    const char* env = std::getenv(name);
    if (!env || !*env) {
        return fallback;
    }
    char* end = nullptr;
    const unsigned long value = std::strtoul(env, &end, 10);
    if (end == env) {
        LOG_WARNING(Render_Vulkan, "Xray: ignoring malformed {}, using {}", name, fallback);
        return fallback;
    }
    return static_cast<u32>(std::min<unsigned long>(value, 0xffffffffu));
}

bool PromoteEnabled() {
    static const bool enabled = [] {
        const char* env = std::getenv("SHADPS4_TABLE_PROMOTE");
        return !(env && std::string_view{env} == "0");
    }();
    return enabled;
}

std::string TypeName(AmdGpu::ImageType type) {
    return std::string{AmdGpu::NameOf(type)};
}

std::string StageName(Shader::SwStage stage) {
    return std::string{magic_enum::enum_name(stage)};
}

u64 DepthTexelBytes(vk::Format format) {
    switch (format) {
    case vk::Format::eD16Unorm:
    case vk::Format::eD16UnormS8Uint:
        return 2;
    default:
        return 4;
    }
}

bool IsBadLayout(vk::ImageLayout layout) {
    return layout == vk::ImageLayout::eUndefined || layout == vk::ImageLayout::ePreinitialized;
}

std::string ImageJson(const VideoCore::Image* img, const VideoCore::TextureCache::ImageDesc& desc) {
    std::string out = fmt::format(
        R"("addr":"{:#x}","view":"{}","view_fmt":"{}","mip_base":{},"mips_view":{},"layer_base":{},"layers_view":{},"null":{})",
        desc.info.guest_address, TypeName(desc.view_info.type),
        vk::to_string(desc.view_info.format), desc.view_info.range.base.level,
        desc.view_info.range.extent.levels, desc.view_info.range.base.layer,
        desc.view_info.range.extent.layers, img ? "false" : "true");
    if (img) {
        out += fmt::format(
            R"(,"type":"{}","fmt":"{}","w":{},"h":{},"d":{},"mips":{},"layers":{},"samples":{},"uid":{})",
            TypeName(img->info.type), vk::to_string(img->info.pixel_format), img->info.size.width,
            img->info.size.height, img->info.size.depth, img->info.resources.levels,
            img->info.resources.layers, img->info.num_samples, img->image_uid);
    }
    return out;
}

}

Xray::~Xray() {
    for (auto& p : pending) {
        static_cast<void>(p.buffer.release());
    }
    for (auto* f : files) {
        if (f) {
            std::fclose(f);
        }
    }
}

Xray& Xray::Get() {
    static Xray instance;
    return instance;
}

void Xray::Init(Rasterizer& rasterizer) {
    const char* env = std::getenv("SHADPS4_XRAY_DIR");
    if (!env || !*env) {
        return;
    }
    auto& x = Get();
    x.rast = &rasterizer;
    x.dir = fs::path{env};
    std::error_code ec;
    fs::create_directories(x.dir, ec);
    if (ec) {
        LOG_ERROR(Render_Vulkan, "Xray: cannot create dir={} ({}), disabled", x.dir.string(),
                  ec.message());
        return;
    }
    x.frames_wanted = std::clamp<u32>(EnvU32("SHADPS4_XRAY_FRAMES", 2), 1, 16);
    x.depth_dumps = EnvU32("SHADPS4_XRAY_DEPTH", 1) != 0;
    x.buffer_bytes_max =
        u64{std::clamp<u32>(EnvU32("SHADPS4_XRAY_BUFFER_KIB", 64), 4, 16384)} << 10;
    if (const char* list = std::getenv("SHADPS4_XRAY_BUFFERS"); list && *list) {
        const std::string text{list};
        if (text == "all") {
            x.buffers_all = true;
        } else {
            size_t pos = 0;
            while (pos <= text.size()) {
                size_t end = text.find(',', pos);
                if (end == std::string::npos) {
                    end = text.size();
                }
                const std::string item = text.substr(pos, end - pos);
                pos = end + 1;
                if (item.empty()) {
                    continue;
                }
                char* stop = nullptr;
                const unsigned long long v = std::strtoull(item.c_str(), &stop, 16);
                if (stop != item.c_str() && *stop == '\0') {
                    x.buffer_hashes.push_back(static_cast<u64>(v));
                } else {
                    LOG_WARNING(Render_Vulkan, "Xray: invalid buffer shader hash '{}'", item);
                }
            }
        }
    }
    std::string buffer_list;
    for (const u64 hash : x.buffer_hashes) {
        buffer_list += fmt::format("{}{:#x}", buffer_list.empty() ? "" : ",", hash);
    }
    LOG_WARNING(Render_Vulkan, "Xray: buffer dumps shaders={} max_kib={} (compute only)",
                x.buffers_all ? std::string{"all"}
                              : (buffer_list.empty() ? std::string{"none"} : buffer_list),
                x.buffer_bytes_max >> 10);
    x.table_lists = EnvU32("SHADPS4_XRAY_TABLES", 1) != 0;
    x.texture_dim_max = std::min<u32>(EnvU32("SHADPS4_XRAY_TEXTURES", 128), 1024);
    LOG_WARNING(Render_Vulkan, "Xray: table lists={} texture pack max_dim={} (0 = off)",
                x.table_lists ? 1 : 0, x.texture_dim_max);
    enabled = true;
    LOG_WARNING(Render_Vulkan, "Xray: active dir={} key=F1 frames={} depth={} trigger={}",
                x.dir.string(), x.frames_wanted, x.depth_dumps ? 1 : 0,
                (x.dir / "go").string());
}

void Xray::RequestCapture() {
    if (enabled) {
        requested.store(true, std::memory_order_relaxed);
        LOG_WARNING(Render_Vulkan, "Xray: capture requested by hotkey");
    }
}

bool Xray::OnGpuThread() {
    if (!gpu_thread_known && rast) {
        gpu_thread = rast->GetGpuCommandProcessorThread();
        gpu_thread_known = gpu_thread != std::thread::id{};
    }
    if (gpu_thread_known && std::this_thread::get_id() == gpu_thread) {
        return true;
    }
    if (!warned_thread) {
        warned_thread = true;
        LOG_WARNING(Render_Vulkan, "Xray: hook called off the GPU thread, skipped");
    }
    return false;
}

VideoCore::Image* Xray::Peek(VideoCore::ImageId id) {
    return rast->texture_cache.PeekImage(id);
}

void Xray::EventTo(u32 index, const std::string& line) {
    if (index >= files.size() || !files[index]) {
        return;
    }
    std::fputs(line.c_str(), files[index]);
    std::fputc('\n', files[index]);
    std::fflush(files[index]);
}

void Xray::Event(const std::string& line) {
    EventTo(frame, line);
}

void Xray::StartCapture(const char* source) {
    std::error_code ec;
    cap_dir.clear();
    for (u32 n = 0; n < 1000; ++n) {
        const auto candidate = dir / fmt::format("cap-{:03}", n);
        if (!fs::exists(candidate, ec)) {
            cap_index = n;
            cap_dir = candidate;
            break;
        }
    }
    if (cap_dir.empty()) {
        LOG_ERROR(Render_Vulkan, "Xray: no free cap-NNN slot in {}", dir.string());
        return;
    }
    files.assign(frames_wanted, nullptr);
    bool ok = true;
    for (u32 k = 0; k < frames_wanted && ok; ++k) {
        const auto frame_dir = cap_dir / fmt::format("frame-{}", k);
        fs::create_directories(frame_dir, ec);
        files[k] = std::fopen((frame_dir / "events.jsonl").string().c_str(), "w");
        ok = !ec && files[k] != nullptr;
    }
    if (!ok) {
        LOG_ERROR(Render_Vulkan, "Xray: cannot create capture files in {}", cap_dir.string());
        for (auto* f : files) {
            if (f) {
                std::fclose(f);
            }
        }
        files.clear();
        return;
    }
    capturing = true;
    active = true;
    frame = 0;
    seq = 0;
    dump_index = 0;
    frame_dumps = 0;
    frame_bytes = 0;
    cap_dumps = 0;
    cap_bytes = 0;
    pending_bytes = 0;
    frame_cap_logged = false;
    cap_start_ns = NowNs();
    last_colors.clear();
    last_depth = {};
    last_ps = 0;
    last_draw_seq = 0;
    run_active = false;
    run_storage.clear();
    tables.clear();
    listed_tables.clear();
    table_images.clear();
    packed_uids.clear();
    LOG_WARNING(Render_Vulkan, "Xray: capture {} started (source={}, frames={}, dir={})",
                cap_index, source, frames_wanted, cap_dir.string());
    Event(fmt::format(R"({{"ev":"frame_begin","cap":{},"frame":0,"source":"{}","depth":{}}})",
                      cap_index, source, depth_dumps ? 1 : 0));
}

void Xray::SafePoint() {
    tables.clear();
    if (!OnGpuThread()) {
        return;
    }
    Drain();
}

void Xray::OnFlipBegin() {
    if (!OnGpuThread()) {
        return;
    }
    Drain();
}

void Xray::Drain() {
    if (!pending.empty()) {
        rast->scheduler.Finish();
        for (auto& p : pending) {
            p.buffer->Invalidate(0, p.bytes);
            const auto path = cap_dir / fmt::format("frame-{}", p.frame) / p.file;
            bool ok = false;
            if (std::FILE* f = std::fopen(path.string().c_str(), "wb")) {
                ok = std::fwrite(p.buffer->mapped_data.data(), 1, p.bytes, f) == p.bytes;
                ok = std::fclose(f) == 0 && ok;
            }
            if (ok) {
                ++cap_dumps;
                cap_bytes += p.bytes;
            } else {
                LOG_ERROR(Render_Vulkan, "Xray: writing {} failed", path.string());
            }
            EventTo(p.frame, fmt::format(R"({{"ev":"dump",{},"ok":{}}})", p.meta,
                                         ok ? "true" : "false"));
        }
        pending.clear();
        pending_bytes = 0;
    }
    if (!capturing && active) {
        FinishCapture();
    }
}

void Xray::FinishCapture() {
    for (auto* f : files) {
        if (f) {
            std::fclose(f);
        }
    }
    files.clear();
    active = false;
    capturing = false;
    const u64 ms = (NowNs() - cap_start_ns) / 1000000;
    LOG_WARNING(Render_Vulkan,
                "Xray: capture {} finished (dumps={}, buffer_dumps={}, bytes={}, ms={}, dir={})",
                cap_index, cap_dumps, buffer_dumps, cap_bytes, ms, cap_dir.string());
}

void Xray::RecordDump(ImageRef ref, const char* what, u64 shader, u64 producer_seq) {
    auto& r = *rast;
    VideoCore::Image* img = Peek(ref.id);
    const u64 addr = img ? img->info.guest_address : 0;
    const auto skip = [&](const char* reason, u64 bytes) {
        Event(fmt::format(
            R"({{"ev":"skip","seq":{},"what":"{}","addr":"{:#x}","shader":"{:#x}","producer_seq":{},"reason":"{}","bytes":{}}})",
            seq, what, addr, shader, producer_seq, reason, bytes));
    };
    if (!img || img->image_uid != ref.uid) {
        return skip("gone", 0);
    }
    if (!img->backing || !img->backing->image.image) {
        return skip("no_backing", 0);
    }
    auto& backing = *img->backing;
    const auto& ci = backing.image.image_ci;
    if (backing.num_samples > 1 || ci.samples != vk::SampleCountFlagBits::e1) {
        return skip("msaa", 0);
    }
    const bool has_depth = static_cast<bool>(img->aspect_mask & vk::ImageAspectFlagBits::eDepth);
    const bool has_color = static_cast<bool>(img->aspect_mask & vk::ImageAspectFlagBits::eColor);
    if (!has_depth && !has_color) {
        return skip("stencil_only", 0);
    }
    if (has_depth && !depth_dumps) {
        return skip("depth_disabled", 0);
    }
    if (img->info.props.is_block) {
        return skip("block_format", 0);
    }
    const vk::Format format = ci.format;
    const u64 texel = has_depth ? DepthTexelBytes(format) : vk::blockSize(format);
    if (texel == 0) {
        return skip("unknown_format", 0);
    }
    const bool is_3d = ci.imageType == vk::ImageType::e3D;
    const u32 w = ci.extent.width;
    const u32 h = ci.extent.height;
    const u32 slices = is_3d ? std::clamp<u32>(ci.extent.depth, 1, MaxSlices) : 1;
    const bool small_array =
        u64{w} * h * std::min<u32>(ci.arrayLayers, MaxSmallLayers) * texel <= MaxSmallArrayBytes;
    const u32 layers =
        is_3d ? 1 : std::clamp<u32>(ci.arrayLayers, 1, small_array ? MaxSmallLayers : MaxLayers);
    const u64 bytes = u64{w} * h * slices * layers * texel;
    if (bytes == 0) {
        return skip("empty_extent", 0);
    }
    if (bytes > MaxImageBytes) {
        return skip("too_large", bytes);
    }
    if (frame_dumps >= MaxFrameDumps || frame_bytes + bytes > MaxFrameBytes) {
        if (!frame_cap_logged) {
            frame_cap_logged = true;
            LOG_WARNING(Render_Vulkan,
                        "Xray: frame {} pixel dump cap reached (dumps={}, bytes={}), metadata only",
                        frame, frame_dumps, frame_bytes);
        }
        return skip("frame_cap", bytes);
    }
    if (pending_bytes + bytes > MaxPendingBytes) {
        return skip("pending_cap", bytes);
    }
    const u32 levels = img->info.resources.levels;
    const u32 num_layers = img->info.resources.layers;
    const bool partial = !backing.subresource_states.empty();
    if (partial && backing.subresource_states.size() < u64{levels} * num_layers) {
        return skip("state_mismatch", 0);
    }
    if (!partial && IsBadLayout(backing.state.layout)) {
        return skip("undefined_layout", 0);
    }
    if (partial) {
        for (const auto& st : backing.subresource_states) {
            if (IsBadLayout(st.layout)) {
                return skip("undefined_layout", 0);
            }
        }
    }

    const std::string file = fmt::format("{:04}-{}-{:x}.raw", dump_index, what, addr);
    const std::string meta = fmt::format(
        R"("seq":{},"file":"{}","what":"{}","fmt":"{}","info_fmt":"{}","texel":{},"w":{},"h":{},"slices":{},"layers":{},"img_layers":{},"img_depth":{},"type":"{}","addr":"{:#x}","shader":"{:#x}","producer_seq":{},"bytes":{},"layout":"{}","uid":{})",
        seq, file, what, vk::to_string(format), vk::to_string(img->info.pixel_format), texel, w,
        h, slices, layers, ci.arrayLayers, ci.extent.depth, TypeName(img->info.type), addr, shader,
        producer_seq, bytes, vk::to_string(backing.state.layout), img->image_uid);
    Event(fmt::format(R"({{"ev":"about_to_dump",{}}})", meta));

    auto buffer = std::make_unique<VideoCore::Buffer>(r.instance, 0, bytes,
                                                      VideoCore::MemoryType::HostCached, "Xray");
    if (buffer->mapped_data.size() < bytes) {
        return skip("unmapped_buffer", bytes);
    }

    r.runtime.FlushBarriers();
    r.scheduler.EndRendering();
    const auto cmdbuf = r.scheduler.CommandBuffer();

    std::vector<vk::ImageMemoryBarrier2> pre;
    std::vector<vk::ImageMemoryBarrier2> post;
    const auto add = [&](const VideoCore::Image::State& st, u32 mip, u32 mip_count, u32 layer,
                         u32 layer_count) {
        const vk::ImageSubresourceRange range{
            .aspectMask = img->aspect_mask,
            .baseMipLevel = mip,
            .levelCount = mip_count,
            .baseArrayLayer = layer,
            .layerCount = layer_count,
        };
        pre.push_back(vk::ImageMemoryBarrier2{
            .srcStageMask = st.pl_stage,
            .srcAccessMask = st.access_mask,
            .dstStageMask = vk::PipelineStageFlagBits2::eCopy,
            .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
            .oldLayout = st.layout,
            .newLayout = vk::ImageLayout::eTransferSrcOptimal,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = backing.image.image,
            .subresourceRange = range,
        });
        post.push_back(vk::ImageMemoryBarrier2{
            .srcStageMask = vk::PipelineStageFlagBits2::eCopy,
            .srcAccessMask = vk::AccessFlagBits2::eNone,
            .dstStageMask = st.pl_stage,
            .dstAccessMask = st.access_mask,
            .oldLayout = vk::ImageLayout::eTransferSrcOptimal,
            .newLayout = st.layout,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = backing.image.image,
            .subresourceRange = range,
        });
    };
    if (!partial) {
        add(backing.state, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS);
    } else {
        for (u32 mip = 0; mip < levels; ++mip) {
            for (u32 layer = 0; layer < num_layers; ++layer) {
                add(backing.subresource_states[mip * num_layers + layer], mip, 1, layer, 1);
            }
        }
    }

    cmdbuf.pipelineBarrier2(vk::DependencyInfo{
        .imageMemoryBarrierCount = static_cast<u32>(pre.size()),
        .pImageMemoryBarriers = pre.data(),
    });
    const vk::BufferImageCopy region{
        .bufferOffset = 0,
        .bufferRowLength = 0,
        .bufferImageHeight = 0,
        .imageSubresource{
            .aspectMask =
                has_depth ? vk::ImageAspectFlagBits::eDepth : vk::ImageAspectFlagBits::eColor,
            .mipLevel = 0,
            .baseArrayLayer = 0,
            .layerCount = layers,
        },
        .imageOffset = {0, 0, 0},
        .imageExtent = {w, h, slices},
    };
    cmdbuf.copyImageToBuffer(backing.image.image, vk::ImageLayout::eTransferSrcOptimal,
                             buffer->Handle(), region);
    const vk::MemoryBarrier2 host_barrier{
        .srcStageMask = vk::PipelineStageFlagBits2::eCopy,
        .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eHost,
        .dstAccessMask = vk::AccessFlagBits2::eHostRead,
    };
    cmdbuf.pipelineBarrier2(vk::DependencyInfo{
        .memoryBarrierCount = 1,
        .pMemoryBarriers = &host_barrier,
        .imageMemoryBarrierCount = static_cast<u32>(post.size()),
        .pImageMemoryBarriers = post.data(),
    });

    ++dump_index;
    ++frame_dumps;
    frame_bytes += bytes;
    pending_bytes += bytes;
    pending.push_back(Pending{
        .buffer = std::move(buffer),
        .bytes = bytes,
        .frame = frame,
        .file = file,
        .meta = meta,
    });
}

void Xray::DumpTargets(bool colors, bool depth) {
    if (colors) {
        for (const auto& ref : last_colors) {
            RecordDump(ref, "color", last_ps, last_draw_seq);
        }
    }
    if (depth && last_depth.id) {
        RecordDump(last_depth, "depth", last_ps, last_draw_seq);
    }
}

void Xray::EndComputeRun() {
    for (const auto& ref : run_storage) {
        RecordDump(ref, "storage", run_hash, run_seq);
    }
    run_storage.clear();
    run_active = false;
}

void Xray::OnTable(const Shader::Info& stage, const Shader::ImageResource& d, bool cache_hit) {
    if (!OnGpuThread()) {
        return;
    }
    auto& r = *rast;
    const u32 extent = stage.TableExtent(d);
    const AmdGpu::Image rep = d.GetSharp(stage);
    const auto rep_view = rep.GetViewType(d.is_array);
    const bool list_all = extent <= FullTableLimit;
    u32 n_bound = 0;
    u32 n_promoted = 0;
    u32 n_nulled = 0;
    u32 n_empty = 0;
    u32 n_rejected = 0;
    u32 listed_nulled = 0;
    std::string elems;
    for (u32 i = 0; i < extent; ++i) {
        const AmdGpu::Image tsharp = d.GetSharp(stage, i);
        const auto data_fmt = tsharp.GetDataFmt();
        const auto num_fmt = tsharp.GetNumberFmt();
        const auto elem_view = tsharp.GetViewType(d.is_array);
        std::string_view act = "bound";
        if (tsharp) {
            const bool same_class =
                AmdGpu::IsInteger(num_fmt) == AmdGpu::IsInteger(rep.GetNumberFmt()) &&
                tsharp.GetNumberConversion() == rep.GetNumberConversion();
            if (elem_view != rep_view || !same_class) {
                const bool promote = same_class && PromoteEnabled() &&
                                     elem_view == AmdGpu::ImageType::Color2D &&
                                     rep_view == AmdGpu::ImageType::Color2DArray &&
                                     tsharp.Address() != 0 &&
                                     data_fmt != AmdGpu::DataFormat::FormatInvalid;
                act = promote ? "promoted" : "nulled";
            }
        }
        if (act != "nulled" &&
            (tsharp.Address() == 0 || data_fmt == AmdGpu::DataFormat::FormatInvalid)) {
            act = "empty";
        }
        const VideoCore::Image* host = nullptr;
        if (!cache_hit && i < r.table_entries.size()) {
            const auto id = r.table_entries[i].image_id;
            host = id ? Peek(id) : nullptr;
            if ((act == "bound" || act == "promoted") && !id) {
                act = "rejected";
            }
        }
        if (act == "bound") {
            ++n_bound;
        } else if (act == "promoted") {
            ++n_promoted;
        } else if (act == "nulled") {
            ++n_nulled;
        } else if (act == "empty") {
            ++n_empty;
        } else {
            ++n_rejected;
        }
        const bool list_nulled = act == "nulled" && listed_nulled < MaxListedNulled;
        if (!list_all && !list_nulled) {
            continue;
        }
        if (act == "nulled") {
            ++listed_nulled;
        }
        if (!elems.empty()) {
            elems += ',';
        }
        elems += fmt::format(
            R"({{"i":{},"act":"{}","addr":"{:#x}","expected":"{}","actual":"{}","dfmt":{},"nfmt":{},"w":{},"h":{},"d":{},"levels":{})",
            i, act, tsharp.Address(), TypeName(rep_view), TypeName(elem_view),
            static_cast<u32>(data_fmt), static_cast<u32>(num_fmt), u32(tsharp.width) + 1,
            u32(tsharp.height) + 1, u32(tsharp.depth) + 1, tsharp.NumLevels());
        if (host) {
            elems += fmt::format(R"(,"host_fmt":"{}","host_type":"{}","host_w":{},"host_h":{})",
                                 vk::to_string(host->info.pixel_format),
                                 TypeName(host->info.type), host->info.size.width,
                                 host->info.size.height);
        }
        elems += '}';
    }
    if (table_lists) {
        ListTable(stage, d);
    }
    const u32 image_idx = static_cast<u32>(&d - stage.images.data());
    tables.push_back(fmt::format(
        R"({{"stage":"{}","shader":"{:#x}","res":{},"cache_hit":{},"extent":{},"count":{},"expected_type":{},"rep":"{}","bound":{},"promoted":{},"nulled":{},"empty":{},"rejected":{},"elems":[{}]}})",
        StageName(stage.sw_stage), stage.pgm_hash, image_idx, cache_hit ? "true" : "false",
        extent, d.descriptor_count, d.descriptor_expected_type, TypeName(rep_view), n_bound,
        n_promoted, n_nulled, n_empty, n_rejected, elems));
}

void Xray::OnDraw(const GraphicsPipeline* pipeline, bool is_indexed, bool is_indirect) {
    if (!OnGpuThread()) {
        return;
    }
    auto& r = *rast;
    const u64 s = seq;
    if (run_active) {
        EndComputeRun();
    }
    const auto& key = pipeline->GetGraphicsKey();
    std::vector<ImageRef> colors;
    std::string rts;
    const u32 num_cb = std::min<u32>(std::bit_width(key.mrt_mask), r.cb_descs.size());
    for (u32 cb = 0; cb < num_cb; ++cb) {
        const auto& b = r.cb_descs[cb];
        if (!b.image_id) {
            continue;
        }
        const VideoCore::Image* img = Peek(b.image_id);
        if (!img) {
            continue;
        }
        colors.push_back({b.image_id, img->image_uid});
        if (!rts.empty()) {
            rts += ',';
        }
        rts += fmt::format(
            R"({{"cb":{},"addr":"{:#x}","fmt":"{}","w":{},"h":{},"mip":{},"layer":{},"layers":{},"uid":{}}})",
            cb, img->info.guest_address, vk::to_string(img->info.pixel_format),
            img->info.size.width, img->info.size.height, b.desc.view_info.range.base.level,
            b.desc.view_info.range.base.layer, b.desc.view_info.range.extent.layers,
            img->image_uid);
    }
    ImageRef depth{};
    std::string db = "null";
    if (r.db_desc.image_id) {
        if (const VideoCore::Image* img = Peek(r.db_desc.image_id)) {
            depth = {r.db_desc.image_id, img->image_uid};
            db = fmt::format(
                R"({{"addr":"{:#x}","fmt":"{}","w":{},"h":{},"mip":{},"layer":{},"layers":{},"uid":{}}})",
                img->info.guest_address, vk::to_string(img->info.pixel_format),
                img->info.size.width, img->info.size.height,
                r.db_desc.desc.view_info.range.base.level, r.db_desc.desc.view_info.range.base.layer,
                r.db_desc.desc.view_info.range.extent.layers, img->image_uid);
        }
    }
    const bool colors_changed = colors != last_colors;
    const bool depth_changed = !(depth == last_depth);
    if (colors_changed || depth_changed) {
        DumpTargets(colors_changed, depth_changed && depth_dumps);
    }

    std::string shaders;
    u64 ps = 0;
    std::string images;
    u32 n_img = 0;
    for (const auto* stage : pipeline->GetStages()) {
        if (!stage) {
            continue;
        }
        if (stage->sw_stage == Shader::SwStage::Fragment) {
            ps = stage->pgm_hash;
        }
        if (!shaders.empty()) {
            shaders += ',';
        }
        shaders += fmt::format(R"("{}":"{:#x}")", StageName(stage->sw_stage), stage->pgm_hash);
        for (u32 idx = 0; idx < stage->images.size(); ++idx) {
            const auto& d = stage->images[idx];
            if (!images.empty()) {
                images += ',';
            }
            if (d.descriptor_count != 0) {
                images += fmt::format(R"({{"stage":"{}","res":{},"table":true,"count":{}}})",
                                      StageName(stage->sw_stage), idx, d.descriptor_count);
                continue;
            }
            const u32 active_bindings = d.ActiveBindings(*stage);
            std::string group;
            for (u32 i = 0; i < active_bindings && n_img < r.image_bindings.size(); ++i) {
                const auto& b = r.image_bindings[n_img++];
                if (!group.empty()) {
                    group += ',';
                }
                group += fmt::format(R"({{"stage":"{}","res":{},"i":{},"written":{},{}}})",
                                     StageName(stage->sw_stage), idx, i,
                                     d.is_written ? "true" : "false",
                                     ImageJson(b.image_id ? Peek(b.image_id) : nullptr, b.desc));
            }
            if (group.empty()) {
                group = fmt::format(R"({{"stage":"{}","res":{},"inactive":true}})",
                                    StageName(stage->sw_stage), idx);
            }
            images += group;
        }
    }
    const auto& regs = r.liverpool->regs;
    std::string table_json;
    for (const auto& t : tables) {
        if (!table_json.empty()) {
            table_json += ',';
        }
        table_json += t;
    }
    tables.clear();
    Event(fmt::format(
        R"({{"ev":"draw","seq":{},"indexed":{},"indirect":{},"shaders":{{{}}},"rt":[{}],"db":{},"rt_changed":{},"db_changed":{},"count":{},"instances":{},"images":[{}],"tables":[{}]}})",
        s, is_indexed ? "true" : "false", is_indirect ? "true" : "false", shaders, rts, db,
        colors_changed ? "true" : "false", depth_changed ? "true" : "false",
        is_indirect ? 0u : static_cast<u32>(regs.num_indices),
        is_indirect ? 0u : static_cast<u32>(regs.num_instances.NumInstances()), images,
        table_json));
    last_colors = std::move(colors);
    last_depth = depth;
    last_ps = ps;
    last_draw_seq = s;
    DumpTexturePack();
    ++seq;
}

void Xray::OnDispatch(const ComputePipeline* pipeline, bool is_indirect) {
    if (!OnGpuThread()) {
        return;
    }
    auto& r = *rast;
    const u64 s = seq;
    const auto& cs = pipeline->GetStage(Shader::SwStage::Compute);
    if (run_active && run_hash != cs.pgm_hash) {
        EndComputeRun();
    }
    std::string sampled;
    std::string storage;
    u32 n_img = 0;
    for (u32 idx = 0; idx < cs.images.size(); ++idx) {
        const auto& d = cs.images[idx];
        if (d.descriptor_count != 0) {
            if (!sampled.empty()) {
                sampled += ',';
            }
            sampled += fmt::format(R"({{"res":{},"table":true,"count":{},"written":{}}})", idx,
                                   d.descriptor_count, d.is_written ? "true" : "false");
            continue;
        }
        const u32 active_bindings = d.ActiveBindings(cs);
        for (u32 i = 0; i < active_bindings && n_img < r.image_bindings.size(); ++i) {
            const auto& b = r.image_bindings[n_img++];
            const VideoCore::Image* img = b.image_id ? Peek(b.image_id) : nullptr;
            const bool written =
                d.is_written || b.desc.type == VideoCore::TextureCache::BindingType::Storage;
            auto& out = written ? storage : sampled;
            if (!out.empty()) {
                out += ',';
            }
            out += fmt::format(R"({{"res":{},"i":{},{}}})", idx, i, ImageJson(img, b.desc));
            if (written && img) {
                const ImageRef ref{b.image_id, img->image_uid};
                if (std::find(run_storage.begin(), run_storage.end(), ref) == run_storage.end()) {
                    run_storage.push_back(ref);
                }
            }
        }
    }
    if (!run_active) {
        run_active = true;
        run_hash = cs.pgm_hash;
    }
    run_seq = s;
    const auto& cs_regs = r.liverpool->GetCsRegs();
    std::string table_json;
    for (const auto& t : tables) {
        if (!table_json.empty()) {
            table_json += ',';
        }
        table_json += t;
    }
    tables.clear();
    Event(fmt::format(
        R"({{"ev":"dispatch","seq":{},"cs":"{:#x}","indirect":{},"groups":[{},{},{}],"buffers":{},"sampled":[{}],"storage":[{}],"tables":[{}]}})",
        s, cs.pgm_hash, is_indirect ? "true" : "false",
        is_indirect ? 0u : static_cast<u32>(cs_regs.dim_x),
        is_indirect ? 0u : static_cast<u32>(cs_regs.dim_y),
        is_indirect ? 0u : static_cast<u32>(cs_regs.dim_z), cs.buffers.size(), sampled, storage,
        table_json));
    if (buffers_all || std::find(buffer_hashes.begin(), buffer_hashes.end(), cs.pgm_hash) !=
                           buffer_hashes.end()) {
        DumpBuffers(cs.pgm_hash);
    }
    DumpTexturePack();
    ++seq;
}

void Xray::DumpBuffers(u64 shader) {
    auto& r = *rast;
    u32 index = 0;
    for (const auto& bound : r.bound_buffers) {
        const u32 slot = index++;
        const VideoCore::Buffer* src = bound.buffer;
        const u64 cpu_addr = src ? src->CpuAddr() : 0;
        const u64 addr = cpu_addr + bound.offset;
        const auto skip = [&](const char* reason, u64 bytes) {
            Event(fmt::format(
                R"({{"ev":"skip","seq":{},"what":"buffer","slot":{},"addr":"{:#x}","shader":"{:#x}","reason":"{}","bytes":{}}})",
                seq, slot, addr, shader, reason, bytes));
        };
        if (!src || src->Handle() == VK_NULL_HANDLE) {
            skip("null_buffer", 0);
            continue;
        }
        const u64 avail = src->SizeBytes() > bound.offset ? src->SizeBytes() - bound.offset : 0;
        const u64 bytes = std::min<u64>({u64{bound.size}, buffer_bytes_max, avail}) & ~u64{3};
        if (bytes == 0) {
            skip("empty", bound.size);
            continue;
        }
        if (frame_dumps >= MaxFrameDumps || frame_bytes + bytes > MaxFrameBytes) {
            skip("frame_cap", bytes);
            continue;
        }
        if (pending_bytes + bytes > MaxPendingBytes) {
            skip("pending_cap", bytes);
            continue;
        }
        const bool written = static_cast<bool>(bound.src_access &
                                               vk::AccessFlagBits2::eShaderWrite);
        const std::string file =
            fmt::format("{:04}-buffer-{:x}-s{}-{:x}.raw", dump_index, shader, slot, addr);
        const std::string meta = fmt::format(
            R"("seq":{},"file":"{}","what":"buffer","slot":{},"addr":"{:#x}","host_base":"{:#x}","offset":{},"bound_size":{},"bytes":{},"written":{},"shader":"{:#x}","producer_seq":{})",
            seq, file, slot, addr, cpu_addr, bound.offset, bound.size, bytes,
            written ? "true" : "false", shader, seq);
        Event(fmt::format(R"({{"ev":"about_to_dump",{}}})", meta));
        auto staging = std::make_unique<VideoCore::Buffer>(r.instance, 0, bytes,
                                                           VideoCore::MemoryType::HostCached,
                                                           "XrayBuf");
        if (staging->mapped_data.size() < bytes) {
            skip("unmapped_buffer", bytes);
            continue;
        }
        r.runtime.FlushBarriers();
        r.scheduler.EndRendering();
        const auto cmdbuf = r.scheduler.CommandBuffer();
        const vk::MemoryBarrier2 pre{
            .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
            .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eCopy,
            .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
        };
        cmdbuf.pipelineBarrier2(vk::DependencyInfo{
            .memoryBarrierCount = 1,
            .pMemoryBarriers = &pre,
        });
        const vk::BufferCopy region{
            .srcOffset = bound.offset,
            .dstOffset = 0,
            .size = bytes,
        };
        cmdbuf.copyBuffer(src->Handle(), staging->Handle(), region);
        const std::array<vk::MemoryBarrier2, 2> post{
            vk::MemoryBarrier2{
                .srcStageMask = vk::PipelineStageFlagBits2::eCopy,
                .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eHost,
                .dstAccessMask = vk::AccessFlagBits2::eHostRead,
            },
            vk::MemoryBarrier2{
                .srcStageMask = vk::PipelineStageFlagBits2::eCopy,
                .srcAccessMask = vk::AccessFlagBits2::eNone,
                .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                .dstAccessMask = vk::AccessFlagBits2::eNone,
            },
        };
        cmdbuf.pipelineBarrier2(vk::DependencyInfo{
            .memoryBarrierCount = static_cast<u32>(post.size()),
            .pMemoryBarriers = post.data(),
        });
        ++dump_index;
        ++frame_dumps;
        ++buffer_dumps;
        frame_bytes += bytes;
        pending_bytes += bytes;
        pending.push_back(Pending{
            .buffer = std::move(staging),
            .bytes = bytes,
            .frame = frame,
            .file = file,
            .meta = meta,
        });
    }
}

void Xray::OnImageCopy(const char* kind, const VideoCore::Image& src, VideoCore::ImageId dst_id) {
    if (!OnGpuThread()) {
        return;
    }
    const VideoCore::Image* dst = Peek(dst_id);
    if (!dst) {
        return;
    }
    if (run_active) {
        EndComputeRun();
    }
    Event(fmt::format(
        R"({{"ev":"image_copy","seq":{},"kind":"{}","src":"{:#x}","src_uid":{},"src_fmt":"{}","src_w":{},"src_h":{},"src_flags":{},"dst":"{:#x}","dst_uid":{},"dst_fmt":"{}","dst_w":{},"dst_h":{},"dst_flags":{}}})",
        seq, kind, src.info.guest_address, src.image_uid, vk::to_string(src.info.pixel_format),
        src.info.size.width, src.info.size.height, static_cast<u32>(src.flags),
        dst->info.guest_address, dst->image_uid, vk::to_string(dst->info.pixel_format),
        dst->info.size.width, dst->info.size.height, static_cast<u32>(dst->flags)));
    RecordDump({dst_id, dst->image_uid}, "copy", 0, seq);
}

void Xray::OnBufferCopy(VAddr dst, VAddr src, u64 bytes) {
    if (bytes < MinLoggedCopyBytes || !OnGpuThread()) {
        return;
    }
    Event(fmt::format(
        R"({{"ev":"buffer_copy","seq":{},"src":"{:#x}","dst":"{:#x}","bytes":{}}})", seq, src, dst,
        bytes));
}

void Xray::ListTable(const Shader::Info& stage, const Shader::ImageResource& d) {
    auto& r = *rast;
    const auto table = d.descriptor_table.GetSharp(stage);
    const u32 extent = stage.TableExtent(d);
    const auto rep_view = d.GetSharp(stage).GetViewType(d.is_array);
    const std::string name =
        fmt::format("table-{:x}-o{}-{}-{}.tsv", static_cast<u64>(table.base_address),
                    d.descriptor_offset_dw, TypeName(rep_view), extent);
    if (std::find(listed_tables.begin(), listed_tables.end(), name) != listed_tables.end()) {
        return;
    }
    listed_tables.push_back(name);
    const auto path = cap_dir / fmt::format("frame-{}", frame) / name;
    std::FILE* f = std::fopen(path.string().c_str(), "w");
    if (!f) {
        LOG_ERROR(Render_Vulkan, "Xray: cannot write {}", path.string());
        return;
    }
    std::fputs("i\taddr\tview\tdfmt\tnfmt\tw\th\td\tpitch\tbase_level\tlast_level\tmin_lod\t"
               "tiling\tpow2\tbase_array\tdst_sel\thost_match\thost_uid\thost_addr\thost_fmt\t"
               "host_w\thost_h\thost_levels\thost_flags\n",
               f);
    for (u32 i = 0; i < extent; ++i) {
        const AmdGpu::Image t = d.GetSharp(stage, i);
        const VAddr addr = t.Address();
        const VideoCore::Image* host = nullptr;
        VideoCore::ImageId host_id{};
        bool exact = false;
        if (addr != 0) {
            r.texture_cache.ForEachImageInRegion(
                addr, 1, [&](VideoCore::ImageId id, VideoCore::Image& image) {
                    const bool same = image.info.guest_address == addr &&
                                      image.info.size.width == u32(t.width) + 1 &&
                                      image.info.size.height == u32(t.height) + 1;
                    if (!host || (same && !exact)) {
                        host = &image;
                        host_id = id;
                        exact = same;
                    }
                });
        }
        std::string line = fmt::format(
            "{}\t{:#x}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}{}{}{}", i, addr,
            TypeName(t.GetViewType(d.is_array)), static_cast<u32>(t.GetDataFmt()),
            static_cast<u32>(t.GetNumberFmt()), u32(t.width) + 1, u32(t.height) + 1,
            u32(t.depth) + 1, t.Pitch(), u32(t.base_level), u32(t.last_level), u32(t.min_lod),
            u32(t.tiling_index), u32(t.pow2pad), u32(t.base_array), u32(t.dst_sel_x),
            u32(t.dst_sel_y), u32(t.dst_sel_z), u32(t.dst_sel_w));
        if (host) {
            line += fmt::format("\t{}\t{}\t{:#x}\t{}\t{}\t{}\t{}\t{}\n",
                                exact ? "exact" : "overlap", host->image_uid,
                                host->info.guest_address, vk::to_string(host->info.pixel_format),
                                host->info.size.width, host->info.size.height,
                                host->info.resources.levels, static_cast<u32>(host->flags));
            if (frame == 0 && texture_dim_max != 0 &&
                packed_uids.insert(host->image_uid).second) {
                table_images.push_back({host_id, host->image_uid});
            }
        } else {
            line += "\tnone\t0\t0x0\t-\t0\t0\t0\t0\n";
        }
        std::fputs(line.c_str(), f);
    }
    std::fclose(f);
    Event(fmt::format(R"({{"ev":"table_list","seq":{},"shader":"{:#x}","file":"{}","extent":{}}})",
                      seq, stage.pgm_hash, name, extent));
}

void Xray::DumpTexturePack() {
    if (table_images.empty()) {
        return;
    }
    std::vector<ImageRef> refs = std::move(table_images);
    table_images.clear();

    struct Entry {
        const VideoCore::Image* image;
        u32 level;
        u32 w;
        u32 h;
        u64 offset;
    };
    std::vector<Entry> entries;
    std::string index = "uid\taddr\tfmt\tlevel\tw\th\toffset\tbytes\tfull_w\tfull_h\tlevels\n";
    u64 total = 0;
    u32 skipped = 0;
    for (const auto& ref : refs) {
        const VideoCore::Image* image = Peek(ref.id);
        if (!image || image->image_uid != ref.uid || !image->backing ||
            !image->backing->image.image || image->backing->num_samples > 1 ||
            !image->backing->subresource_states.empty() ||
            IsBadLayout(image->backing->state.layout) ||
            !(image->aspect_mask & vk::ImageAspectFlagBits::eColor)) {
            ++skipped;
            continue;
        }
        const auto& ci = image->backing->image.image_ci;
        const auto block = vk::blockExtent(ci.format);
        const u64 block_bytes = vk::blockSize(ci.format);
        u32 level = 0;
        while (level + 1 < ci.mipLevels &&
               std::max(ci.extent.width >> level, ci.extent.height >> level) > texture_dim_max) {
            ++level;
        }
        const u32 w = std::max(ci.extent.width >> level, 1u);
        const u32 h = std::max(ci.extent.height >> level, 1u);
        const u64 bytes = u64{(w + block[0] - 1) / block[0]} * ((h + block[1] - 1) / block[1]) *
                          block_bytes;
        if (bytes == 0 || bytes > MaxImageBytes || total + bytes > MaxTexturePackBytes) {
            ++skipped;
            continue;
        }
        entries.push_back({image, level, w, h, total});
        index += fmt::format("{}\t{:#x}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\n", ref.uid,
                             image->info.guest_address, vk::to_string(ci.format), level, w, h,
                             total, bytes, ci.extent.width, ci.extent.height, ci.mipLevels);
        total = (total + bytes + 255) & ~u64{255};
    }
    if (entries.empty() || pending_bytes + total > MaxPendingBytes) {
        Event(fmt::format(
            R"({{"ev":"skip","seq":{},"what":"buffer","reason":"texture_pack","bytes":{}}})", seq,
            total));
        return;
    }
    auto staging = std::make_unique<VideoCore::Buffer>(rast->instance, 0, total,
                                                       VideoCore::MemoryType::HostCached,
                                                       "XrayTex");
    if (staging->mapped_data.size() < total) {
        return;
    }
    const std::string file = fmt::format("{:04}-textures-{}.raw", dump_index, seq);
    const auto index_path = cap_dir / fmt::format("frame-{}", frame) / (file + ".tsv");
    if (std::FILE* f = std::fopen(index_path.string().c_str(), "w")) {
        std::fputs(index.c_str(), f);
        std::fclose(f);
    }
    rast->runtime.FlushBarriers();
    rast->scheduler.EndRendering();
    const auto cmdbuf = rast->scheduler.CommandBuffer();
    std::vector<vk::ImageMemoryBarrier2> pre;
    std::vector<vk::ImageMemoryBarrier2> post;
    for (const auto& e : entries) {
        const auto& st = e.image->backing->state;
        const vk::ImageSubresourceRange range{
            .aspectMask = e.image->aspect_mask,
            .baseMipLevel = 0,
            .levelCount = VK_REMAINING_MIP_LEVELS,
            .baseArrayLayer = 0,
            .layerCount = VK_REMAINING_ARRAY_LAYERS,
        };
        pre.push_back(vk::ImageMemoryBarrier2{
            .srcStageMask = st.pl_stage,
            .srcAccessMask = st.access_mask,
            .dstStageMask = vk::PipelineStageFlagBits2::eCopy,
            .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
            .oldLayout = st.layout,
            .newLayout = vk::ImageLayout::eTransferSrcOptimal,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = e.image->backing->image.image,
            .subresourceRange = range,
        });
        post.push_back(vk::ImageMemoryBarrier2{
            .srcStageMask = vk::PipelineStageFlagBits2::eCopy,
            .srcAccessMask = vk::AccessFlagBits2::eNone,
            .dstStageMask = st.pl_stage,
            .dstAccessMask = st.access_mask,
            .oldLayout = vk::ImageLayout::eTransferSrcOptimal,
            .newLayout = st.layout,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = e.image->backing->image.image,
            .subresourceRange = range,
        });
    }
    cmdbuf.pipelineBarrier2(vk::DependencyInfo{
        .imageMemoryBarrierCount = static_cast<u32>(pre.size()),
        .pImageMemoryBarriers = pre.data(),
    });
    for (const auto& e : entries) {
        const vk::BufferImageCopy region{
            .bufferOffset = e.offset,
            .bufferRowLength = 0,
            .bufferImageHeight = 0,
            .imageSubresource{
                .aspectMask = vk::ImageAspectFlagBits::eColor,
                .mipLevel = e.level,
                .baseArrayLayer = 0,
                .layerCount = 1,
            },
            .imageOffset = {0, 0, 0},
            .imageExtent = {e.w, e.h, 1},
        };
        cmdbuf.copyImageToBuffer(e.image->backing->image.image,
                                 vk::ImageLayout::eTransferSrcOptimal, staging->Handle(), region);
    }
    const vk::MemoryBarrier2 host_barrier{
        .srcStageMask = vk::PipelineStageFlagBits2::eCopy,
        .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eHost,
        .dstAccessMask = vk::AccessFlagBits2::eHostRead,
    };
    cmdbuf.pipelineBarrier2(vk::DependencyInfo{
        .memoryBarrierCount = 1,
        .pMemoryBarriers = &host_barrier,
        .imageMemoryBarrierCount = static_cast<u32>(post.size()),
        .pImageMemoryBarriers = post.data(),
    });
    const std::string meta = fmt::format(
        R"("seq":{},"file":"{}","what":"buffer","kind":"textures","images":{},"skipped":{},"bytes":{})",
        seq, file, entries.size(), skipped, total);
    ++dump_index;
    ++frame_dumps;
    frame_bytes += total;
    pending_bytes += total;
    pending.push_back(Pending{
        .buffer = std::move(staging),
        .bytes = total,
        .frame = frame,
        .file = file,
        .meta = meta,
    });
}

void Xray::EndFrame() {
    Event(fmt::format(R"({{"ev":"frame_end","frame":{},"events":{},"dumps":{},"bytes":{}}})",
                      frame, seq, frame_dumps, frame_bytes));
    LOG_WARNING(Render_Vulkan, "Xray: capture {} frame {} recorded (events={}, dumps={}, bytes={})",
                cap_index, frame, seq, frame_dumps, frame_bytes);
    last_colors.clear();
    last_depth = {};
    last_ps = 0;
    last_draw_seq = 0;
    ++frame;
    seq = 0;
    dump_index = 0;
    frame_dumps = 0;
    frame_bytes = 0;
    frame_cap_logged = false;
    listed_tables.clear();
    table_images.clear();
    packed_uids.clear();
    if (frame >= frames_wanted) {
        capturing = false;
        return;
    }
    Event(fmt::format(R"({{"ev":"frame_begin","cap":{},"frame":{}}})", cap_index, frame));
}

void Xray::OnScanout(VideoCore::ImageId image_id) {
    if (!capturing) {
        if (active) {
            return;
        }
        bool go = requested.exchange(false, std::memory_order_relaxed);
        const char* source = "hotkey";
        if (!go) {
            std::error_code ec;
            const auto trigger = dir / "go";
            if (fs::exists(trigger, ec)) {
                fs::remove(trigger, ec);
                go = true;
                source = "file";
            }
        }
        if (go && OnGpuThread()) {
            StartCapture(source);
        }
        return;
    }
    if (!OnGpuThread()) {
        return;
    }
    if (run_active) {
        EndComputeRun();
    }
    DumpTargets(true, depth_dumps);
    if (VideoCore::Image* img = Peek(image_id)) {
        const ImageRef ref{image_id, img->image_uid};
        const bool drawn = std::find(last_colors.begin(), last_colors.end(), ref) != last_colors.end();
        Event(fmt::format(R"({{"ev":"flip","seq":{},"addr":"{:#x}","fmt":"{}","w":{},"h":{}}})",
                          seq, img->info.guest_address, vk::to_string(img->info.pixel_format),
                          img->info.size.width, img->info.size.height));
        RecordDump(ref, "scanout", drawn ? last_ps : 0, drawn ? last_draw_seq : 0);
    }
    EndFrame();
}

}
