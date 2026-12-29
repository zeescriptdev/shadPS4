#pragma once

#include <atomic>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#include "common/types.h"
#include "video_core/texture_cache/types.h"

namespace Shader {
struct Info;
struct ImageResource;
}

namespace VideoCore {
struct Buffer;
struct Image;
}

namespace Vulkan {

class Rasterizer;
class GraphicsPipeline;
class ComputePipeline;

class Xray {
public:
    static inline bool enabled = false;
    static inline bool active = false;

    static bool Active() {
        return active;
    }
    static bool Capturing() {
        return active && Get().capturing;
    }
    static Xray& Get();
    ~Xray();
    static void Init(Rasterizer& rasterizer);
    static void RequestCapture();

    void SafePoint();
    void OnDraw(const GraphicsPipeline* pipeline, bool is_indexed, bool is_indirect);
    void OnDispatch(const ComputePipeline* pipeline, bool is_indirect);
    void OnTable(const Shader::Info& stage, const Shader::ImageResource& image_desc,
                 bool cache_hit);
    void OnFlipBegin();
    void OnScanout(VideoCore::ImageId image_id);
    void OnImageCopy(const char* kind, const VideoCore::Image& src, VideoCore::ImageId dst_id);
    void OnBufferCopy(VAddr dst, VAddr src, u64 bytes);

private:
    struct ImageRef {
        VideoCore::ImageId id{};
        u64 uid{};
        bool operator==(const ImageRef& o) const {
            return id == o.id && uid == o.uid;
        }
    };
    struct Pending {
        std::unique_ptr<VideoCore::Buffer> buffer;
        u64 bytes{};
        u32 frame{};
        std::string file;
        std::string meta;
    };

    bool OnGpuThread();
    void StartCapture(const char* source);
    void EndFrame();
    void FinishCapture();
    void Event(const std::string& line);
    void EventTo(u32 frame, const std::string& line);
    VideoCore::Image* Peek(VideoCore::ImageId id);
    void EndComputeRun();
    void DumpTargets(bool colors, bool depth);
    void RecordDump(ImageRef ref, const char* what, u64 shader, u64 seq);
    void DumpBuffers(u64 shader);
    void ListTable(const Shader::Info& stage, const Shader::ImageResource& image_desc);
    void DumpTexturePack();
    void Drain();

    Rasterizer* rast{};
    std::filesystem::path dir;
    std::thread::id gpu_thread{};
    bool gpu_thread_known{};
    bool warned_thread{};
    bool capturing{};
    bool depth_dumps{true};
    bool buffers_all{};
    u64 buffer_bytes_max{64ull << 10};
    u64 buffer_dumps{};
    std::vector<u64> buffer_hashes;
    bool table_lists{true};
    u32 texture_dim_max{128};
    std::vector<std::string> listed_tables;
    std::vector<ImageRef> table_images;
    std::unordered_set<u64> packed_uids;
    u32 frames_wanted{2};
    u32 cap_index{};
    u32 frame{};
    u64 seq{};
    u32 dump_index{};
    u32 frame_dumps{};
    u64 frame_bytes{};
    u64 cap_dumps{};
    u64 cap_bytes{};
    u64 pending_bytes{};
    u64 cap_start_ns{};
    bool frame_cap_logged{};
    std::filesystem::path cap_dir;
    std::vector<std::FILE*> files;
    std::vector<Pending> pending;
    std::vector<std::string> tables;

    std::vector<ImageRef> last_colors;
    ImageRef last_depth{};
    u64 last_ps{};
    u64 last_draw_seq{};

    u64 run_hash{};
    u64 run_seq{};
    bool run_active{};
    std::vector<ImageRef> run_storage;

    static inline std::atomic<bool> requested{false};
};

}
