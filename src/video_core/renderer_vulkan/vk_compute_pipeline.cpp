// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <boost/container/small_vector.hpp>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include "shader_recompiler/info.h"
#include "video_core/renderer_vulkan/vk_compute_pipeline.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_pipeline_compiler.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"

namespace Vulkan {

ComputePipeline::ComputePipeline(const Instance& instance, Scheduler& scheduler,
                                 DescriptorHeap& desc_heap, const Shader::Profile& profile,
                                 vk::PipelineCache pipeline_cache, ComputePipelineKey compute_key_,
                                 const Shader::Info& info_, vk::ShaderModule module,
                                 SerializationSupport& sdata, bool preloading /*=false*/,
                                 PipelineCompiler* compiler /*=nullptr*/)
    : Pipeline{instance, scheduler, desc_heap, profile, pipeline_cache, true},
      compute_key{compute_key_} {
    auto& info = stages[int(Shader::SwStage::Compute)];
    info = &info_;
    const auto debug_str = GetDebugString();

    const vk::PipelineShaderStageRequiredSubgroupSizeCreateInfo subgroup_size_ci = {
        .requiredSubgroupSize = 64,
    };
    const vk::PipelineShaderStageCreateInfo shader_ci = {
        .pNext = instance.IsSubgroupSize64Supported() ? &subgroup_size_ci : nullptr,
        .stage = vk::ShaderStageFlagBits::eCompute,
        .module = module,
        .pName = "main",
    };

    u32 binding{};
    boost::container::small_vector<vk::DescriptorSetLayoutBinding, 32> bindings;
    for (const auto& buffer : info->buffers) {
        // During deserialization, we don't have access to the UD to fetch sharp data. To address
        // this properly we need to track shaprs or portion of them in `sdata`, but since we're
        // interested only in "is storage" flag (which is not even effective atm), we can take a
        // shortcut there.
        const auto sharp = preloading ? AmdGpu::Buffer{} : buffer.GetSharp(*info);
        bindings.push_back({
            .binding = binding++,
            .descriptorType = vk::DescriptorType::eStorageBuffer,
            .descriptorCount = 1,
            .stageFlags = vk::ShaderStageFlagBits::eCompute,
        });
    }
    for (const auto& image : info->images) {
        if (image.descriptor_count != 0) {
            table_counts.push_back(image.descriptor_count);
            continue;
        }
        const u32 num_bindings = image.NumBindings(*info);
        bindings.push_back({
            .binding = binding,
            .descriptorType = image.is_written ? vk::DescriptorType::eStorageImage
                                               : vk::DescriptorType::eSampledImage,
            .descriptorCount = num_bindings,
            .stageFlags = vk::ShaderStageFlagBits::eCompute,
        });
        binding += num_bindings;
    }
    for (const auto& sampler : info->samplers) {
        bindings.push_back({
            .binding = binding++,
            .descriptorType = vk::DescriptorType::eSampler,
            .descriptorCount = 1,
            .stageFlags = vk::ShaderStageFlagBits::eCompute,
        });
    }

    const vk::PushConstantRange push_constants = {
        .stageFlags = vk::ShaderStageFlagBits::eCompute,
        .offset = 0,
        .size = sizeof(Shader::PushData),
    };

    uses_push_descriptors = binding < instance.MaxPushDescriptors();
    const auto flags = uses_push_descriptors
                           ? vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR
                           : vk::DescriptorSetLayoutCreateFlagBits{};
    if (const char* dump_dir = std::getenv("SHADPS4_RT_DUMP_DIR"); dump_dir && *dump_dir) {
        std::ofstream layout_file{std::filesystem::path{dump_dir} / "last_pipeline" / "layout.txt"};
        layout_file << fmt::format("push_descriptors={} binding_count_max={}\n",
                                   uses_push_descriptors, binding);
        for (const auto& entry : bindings) {
            layout_file << fmt::format("binding={} type={} count={} stages={}\n", entry.binding,
                                       vk::to_string(entry.descriptorType), entry.descriptorCount,
                                       vk::to_string(entry.stageFlags));
        }
    }
    const vk::DescriptorSetLayoutCreateInfo desc_layout_ci = {
        .flags = flags,
        .bindingCount = static_cast<u32>(bindings.size()),
        .pBindings = bindings.data(),
    };
    const auto device = instance.GetDevice();
    auto [descriptor_set_result, descriptor_set] =
        device.createDescriptorSetLayoutUnique(desc_layout_ci);
    ASSERT_MSG(descriptor_set_result == vk::Result::eSuccess,
               "Failed to create compute descriptor set layout: {}",
               vk::to_string(descriptor_set_result));
    desc_layout = std::move(descriptor_set);

    boost::container::small_vector<vk::DescriptorSetLayout, 4> set_layouts;
    set_layouts.push_back(*desc_layout);
    for (const u32 table_count : table_counts) {
        set_layouts.push_back(desc_heap.GetTableLayout(table_count));
    }
    const vk::PipelineLayoutCreateInfo layout_info = {
        .setLayoutCount = static_cast<u32>(set_layouts.size()),
        .pSetLayouts = set_layouts.data(),
        .pushConstantRangeCount = 1U,
        .pPushConstantRanges = &push_constants,
    };
    auto [layout_result, layout] = instance.GetDevice().createPipelineLayoutUnique(layout_info);
    ASSERT_MSG(layout_result == vk::Result::eSuccess,
               "Failed to create compute pipeline layout: {}", vk::to_string(layout_result));
    pipeline_layout = std::move(layout);
    SetObjectName(device, *pipeline_layout, "Compute PipelineLayout {}", debug_str);

    const vk::ComputePipelineCreateInfo compute_pipeline_ci = {
        .stage = shader_ci,
        .layout = *pipeline_layout,
    };
    if (preloading && compiler && compiler->NumWorkers() != 0) {
        struct Data {
            vk::PipelineShaderStageRequiredSubgroupSizeCreateInfo subgroup;
            vk::ComputePipelineCreateInfo info;
        };
        auto data = std::make_shared<Data>();
        data->subgroup = subgroup_size_ci;
        data->info = compute_pipeline_ci;
        data->info.stage.pNext = instance.IsSubgroupSize64Supported() ? &data->subgroup : nullptr;
        slot = std::make_shared<AsyncPipelineSlot>();
        resolved = false;
        compiler->EnqueueTask([slot = slot, data, device, cache = pipeline_cache] {
            auto [r, p] = device.createComputePipelineUnique(cache, data->info);
            std::scoped_lock lock{slot->mutex};
            slot->result = r;
            if (r == vk::Result::eSuccess) {
                slot->pipeline = std::move(p);
            }
            slot->done = true;
            slot->cv.notify_all();
        });
        return;
    }
    auto [pipeline_result, pipe] =
        instance.GetDevice().createComputePipelineUnique(pipeline_cache, compute_pipeline_ci);
    ASSERT_MSG(pipeline_result == vk::Result::eSuccess, "Failed to create compute pipeline: {}",
               vk::to_string(pipeline_result));
    pipeline = std::move(pipe);
    SetObjectName(device, *pipeline, "Compute Pipeline {}", debug_str);
}

bool ComputePipeline::Resolve() {
    if (resolved) {
        return !failed;
    }
    {
        std::unique_lock lock{slot->mutex};
        slot->cv.wait(lock, [&] { return slot->done; });
        if (slot->result == vk::Result::eSuccess) {
            pipeline = std::move(slot->pipeline);
        } else {
            failed = true;
            LOG_ERROR(Render_Vulkan, "Failed to create preloaded compute pipeline: {}",
                      vk::to_string(slot->result));
        }
    }
    slot.reset();
    resolved = true;
    if (!failed) {
        SetObjectName(instance.GetDevice(), *pipeline, "Compute Pipeline (preloaded) {}",
                      GetDebugString());
    }
    return !failed;
}

ComputePipeline::~ComputePipeline() = default;

} // namespace Vulkan
