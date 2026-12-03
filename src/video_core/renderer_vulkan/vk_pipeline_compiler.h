// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "video_core/renderer_vulkan/vk_graphics_pipeline.h"

namespace Vulkan {

struct PipeStats {
    std::atomic<u64> translate_ns{};
    std::atomic<u64> layout_ns{};
    std::atomic<u64> create_ns{};
    std::atomic<u64> created{};
    std::atomic<u64> failed{};
    std::atomic<u64> hits{};
    std::atomic<u64> misses{};
    std::atomic<u64> skipped_draws{};
    std::atomic<u64> waited_ns{};
    std::atomic<u64> compute_ns{};
    std::atomic<u64> compute_created{};
    static PipeStats& Get();
    static bool Enabled();
};

struct AsyncPipelineSlot {
    std::mutex mutex;
    std::condition_variable cv;
    bool done{};
    vk::Result result{vk::Result::eNotReady};
    vk::UniquePipeline pipeline{};
};

struct GraphicsCreateJob {
    vk::Device device{};
    vk::PipelineCache cache{};
    GraphicsPipeline* owner{};
    u64 hash{};
    GraphicsPipelineKey key{};
    GraphicsPipeline::SerializationSupport sdata{};
    std::string debug_name;
    bool register_data{true};

    VertexInputs<vk::VertexInputAttributeDescription> vertex_attributes{};
    VertexInputs<vk::VertexInputBindingDescription> vertex_bindings{};
    VertexInputs<vk::VertexInputBindingDivisorDescriptionEXT> divisors{};
    vk::PipelineVertexInputDivisorStateCreateInfo divisor_state{};
    vk::PipelineVertexInputStateCreateInfo vertex_input_info{};
    vk::PipelineInputAssemblyStateCreateInfo input_assembly{};
    vk::PipelineTessellationStateCreateInfo tessellation_state{};
    vk::StructureChain<vk::PipelineRasterizationStateCreateInfo,
                       vk::PipelineRasterizationProvokingVertexStateCreateInfoEXT,
                       vk::PipelineRasterizationDepthClipStateCreateInfoEXT>
        raster_chain{};
    vk::PipelineMultisampleStateCreateInfo multisampling{};
    vk::SampleMask sample_mask{};
    vk::PipelineViewportDepthClipControlCreateInfoEXT clip_control{};
    vk::PipelineViewportStateCreateInfo viewport_info{};
    boost::container::static_vector<vk::DynamicState, 32> dynamic_states{};
    vk::PipelineDynamicStateCreateInfo dynamic_info{};
    boost::container::static_vector<vk::PipelineShaderStageCreateInfo, MaxShaderStages>
        shader_stages{};
    vk::PipelineShaderStageRequiredSubgroupSizeCreateInfo subgroup_size_ci{};
    std::array<vk::Format, Shader::IR::NumRenderTargets> color_formats{};
    std::array<vk::SampleCountFlagBits, AmdGpu::NUM_COLOR_BUFFERS> color_samples{};
    vk::AttachmentSampleCountInfoAMD mixed_samples{};
    vk::PipelineRenderingCreateInfo pipeline_rendering_ci{};
    std::array<vk::PipelineColorBlendAttachmentState, AmdGpu::NUM_COLOR_BUFFERS> attachments{};
    vk::PipelineColorBlendStateCreateInfo color_blending{};
    vk::PipelineDepthStencilStateCreateInfo depth_stencil_info{};
    vk::GraphicsPipelineCreateInfo pipeline_info{};

    vk::UniquePipeline pipeline{};
    vk::Result result{vk::Result::eNotReady};
    u64 create_ns{};
    u64 queue_ns{};
    s64 enqueue_ns{};

    void Run() noexcept;
};

class PipelineCompiler {
public:
    explicit PipelineCompiler(u32 num_workers);
    ~PipelineCompiler();

    void Enqueue(std::unique_ptr<GraphicsCreateJob> job);
    void EnqueueTask(std::function<void()> task);
    void DrainFinished(std::vector<std::unique_ptr<GraphicsCreateJob>>& out);
    bool WaitFor(const GraphicsPipeline* owner, s64 timeout_ns);
    void WaitIdle();
    void Shutdown();

    [[nodiscard]] u32 Pending() const noexcept {
        return pending.load(std::memory_order_relaxed);
    }
    [[nodiscard]] bool HasFinished() const noexcept {
        return finished_count.load(std::memory_order_acquire) != 0;
    }
    [[nodiscard]] u32 NumWorkers() const noexcept {
        return static_cast<u32>(workers.size());
    }

private:
    void WorkerMain();

    std::mutex mutex;
    std::condition_variable work_cv;
    std::condition_variable done_cv;
    struct Task {
        std::unique_ptr<GraphicsCreateJob> job;
        std::function<void()> fn;
    };
    std::deque<Task> queue;
    std::vector<std::unique_ptr<GraphicsCreateJob>> finished;
    std::vector<std::thread> workers;
    std::atomic<u32> pending{};
    std::atomic<u32> finished_count{};
    bool stopping{};
};

} // namespace Vulkan
