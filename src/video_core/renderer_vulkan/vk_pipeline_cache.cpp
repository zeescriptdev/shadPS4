// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/dbg_watchdog.h"
#include "video_core/dbg_prof.h"
#include <fmt/ranges.h>
#include <algorithm>
#include <chrono>
#include <fstream>
#include <filesystem>
#include <cstdlib>
#include <ranges>

#include "common/assert.h"
#include "common/hash.h"
#include "common/io_file.h"
#include "common/path_util.h"
#include "core/debug_state.h"
#include "core/emulator_settings.h"
#include "core/memory/kernel.h"
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/frontend/decode.h"
#include "shader_recompiler/info.h"
#include "shader_recompiler/recompiler.h"
#include "shader_recompiler/runtime_info.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/amdgpu/pixel_format.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/cache_storage.h"
#include "video_core/renderer_vulkan/liverpool_to_vk.h"
#include "video_core/renderer_vulkan/vk_graphics_pipeline.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_pipeline_serialization.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"

namespace Vulkan {

using Shader::HwStage;
using Shader::Output;
using Shader::SwStage;

constexpr static auto SpirvVersion1_6 = 0x00010600U;

constexpr static std::array DescriptorHeapSizes = {
    vk::DescriptorPoolSize{vk::DescriptorType::eUniformBuffer, 512},
    vk::DescriptorPoolSize{vk::DescriptorType::eStorageBuffer, 8192},
    vk::DescriptorPoolSize{vk::DescriptorType::eSampledImage, 1048576},
    vk::DescriptorPoolSize{vk::DescriptorType::eStorageImage, 1024},
    vk::DescriptorPoolSize{vk::DescriptorType::eSampler, 1024},
};

static u32 MapOutputs(std::span<Shader::OutputMap, 3> outputs, const AmdGpu::VsOutputControl& ctl) {
    u32 num_outputs = 0;

    if (ctl.vs_out_misc_enable) {
        auto& misc_vec = outputs[num_outputs++];
        misc_vec[0] = ctl.use_vtx_point_size ? Output::PointSize : Output::None;
        misc_vec[1] = ctl.use_vtx_edge_flag
                          ? Output::EdgeFlag
                          : (ctl.use_vtx_gs_cut_flag ? Output::GsCutFlag : Output::None);
        misc_vec[2] =
            ctl.use_vtx_kill_flag
                ? Output::KillFlag
                : (ctl.use_vtx_render_target_idx ? Output::RenderTargetIndex : Output::None);
        misc_vec[3] = ctl.use_vtx_viewport_idx ? Output::ViewportIndex : Output::None;
    }

    if (ctl.vs_out_ccdist0_enable) {
        auto& ccdist0 = outputs[num_outputs++];
        ccdist0[0] = ctl.IsClipDistEnabled(0)
                         ? Output::ClipDist0
                         : (ctl.IsCullDistEnabled(0) ? Output::CullDist0 : Output::None);
        ccdist0[1] = ctl.IsClipDistEnabled(1)
                         ? Output::ClipDist1
                         : (ctl.IsCullDistEnabled(1) ? Output::CullDist1 : Output::None);
        ccdist0[2] = ctl.IsClipDistEnabled(2)
                         ? Output::ClipDist2
                         : (ctl.IsCullDistEnabled(2) ? Output::CullDist2 : Output::None);
        ccdist0[3] = ctl.IsClipDistEnabled(3)
                         ? Output::ClipDist3
                         : (ctl.IsCullDistEnabled(3) ? Output::CullDist3 : Output::None);
    }

    if (ctl.vs_out_ccdist1_enable) {
        auto& ccdist1 = outputs[num_outputs++];
        ccdist1[0] = ctl.IsClipDistEnabled(4)
                         ? Output::ClipDist4
                         : (ctl.IsCullDistEnabled(4) ? Output::CullDist4 : Output::None);
        ccdist1[1] = ctl.IsClipDistEnabled(5)
                         ? Output::ClipDist5
                         : (ctl.IsCullDistEnabled(5) ? Output::CullDist5 : Output::None);
        ccdist1[2] = ctl.IsClipDistEnabled(6)
                         ? Output::ClipDist6
                         : (ctl.IsCullDistEnabled(6) ? Output::CullDist6 : Output::None);
        ccdist1[3] = ctl.IsClipDistEnabled(7)
                         ? Output::ClipDist7
                         : (ctl.IsCullDistEnabled(7) ? Output::CullDist7 : Output::None);
    }

    return num_outputs;
}

const Shader::RuntimeInfo& PipelineCache::BuildRuntimeInfo(HwStage stage, SwStage l_stage) {
    auto& info = runtime_infos[u32(l_stage)];
    const auto& regs = liverpool->regs;
    const auto BuildCommon = [&](const auto& program) {
        info.props.fp_denorm_mode32 = program.settings.fp_denorm_mode32;
        info.props.fp_denorm_mode16_64 = program.settings.fp_denorm_mode64;
        info.props.fp_round_mode32 = program.settings.fp_round_mode32;
        info.props.fp_round_mode16_64 = program.settings.fp_round_mode64;
        info.props.num_allocated_vgprs = program.NumVgprs();
        info.props.num_user_data = program.settings.num_user_regs;
        info.props.num_input_vgprs = program.settings.vgpr_comp_cnt;
        info.props.dx10_clamp = program.settings.dx10_clamp;
    };
    info.Initialize(stage, l_stage);
    switch (stage) {
    case HwStage::Local: {
        BuildCommon(regs.ls_program);
        Shader::TessellationDataConstantBuffer tess_constants{};
        const auto* hull_info = infos[u32(SwStage::TessellationControl)];
        hull_info->ReadTessConstantBuffer(tess_constants);
        info.hw.ls.ls_stride = tess_constants.ls_stride;
        break;
    }
    case HwStage::Hull:
        BuildCommon(regs.hs_program);
        break;
    case HwStage::Export:
        BuildCommon(regs.es_program);
        info.hw.es.vertex_data_size = regs.vgt_esgs_ring_itemsize;
        break;
    case HwStage::Geometry: {
        BuildCommon(regs.gs_program);
        info.hw.gs.num_outputs = MapOutputs(info.hw.gs.outputs, regs.vs_output_control);
        info.hw.gs.output_vertices = regs.vgt_gs_max_vert_out;
        info.hw.gs.num_invocations =
            regs.vgt_gs_instance_cnt.IsEnabled() ? regs.vgt_gs_instance_cnt.count : 1;
        if (regs.stage_enable.raw == AmdGpu::ShaderStageEnable::LsHsEsGs) {
            info.hw.gs.in_primitive = [&]() {
                switch (regs.tess_config.topology) {
                case AmdGpu::TessellationTopology::Point:
                    return AmdGpu::PrimitiveType::PointList;
                case AmdGpu::TessellationTopology::Line:
                    return AmdGpu::PrimitiveType::LineList;
                case AmdGpu::TessellationTopology::TriangleCw:
                case AmdGpu::TessellationTopology::TriangleCcw:
                    return AmdGpu::PrimitiveType::TriangleList;
                default:
                    UNREACHABLE();
                }
            }();
        } else {
            info.hw.gs.in_primitive = regs.primitive_type;
        }
        for (u32 stream_id = 0; stream_id < Shader::GsMaxOutputStreams; ++stream_id) {
            info.hw.gs.out_primitive[stream_id] =
                regs.vgt_gs_out_prim_type.GetPrimitiveType(stream_id);
        }
        info.hw.gs.in_vertex_data_size = regs.vgt_esgs_ring_itemsize;
        info.hw.gs.out_vertex_data_size = regs.vgt_gs_vert_itemsize[0];
        info.hw.gs.mode = regs.vgt_gs_mode.mode;
        const auto params_vc = AmdGpu::GetParams(regs.vs_program);
        info.hw.gs.vs_copy = params_vc.code;
        info.hw.gs.vs_copy_hash = params_vc.hash;
        DumpShader(info.hw.gs.vs_copy, info.hw.gs.vs_copy_hash, Shader::HwStage::Vertex, 0,
                   "copy.bin");
        break;
    }
    case HwStage::Vertex: {
        BuildCommon(regs.vs_program);
        info.hw.vs.user_clip_plane_mask = regs.clipper_control.user_clip_plane_enable;
        info.hw.vs.num_outputs = MapOutputs(info.hw.vs.outputs, regs.vs_output_control);
        info.hw.vs.emulate_depth_negative_one_to_one =
            !instance.IsDepthClipControlSupported() &&
            regs.clipper_control.clip_space == AmdGpu::ClipSpace::MinusWToW;
        info.hw.vs.clip_disable = regs.IsClipDisabled();
        break;
    }
    case HwStage::Fragment: {
        BuildCommon(regs.ps_program);
        info.hw.fs.en_flags = regs.ps_input_ena;
        info.hw.fs.addr_flags = regs.ps_input_addr;
        info.hw.fs.num_inputs = regs.num_interp;
        info.hw.fs.front_face_all_bits = regs.barycentric_control.front_face_all_bits;
        info.hw.fs.depth_before_shader = regs.depth_shader_control.depth_before_shader;
        info.hw.fs.num_samples =
            regs.ps_input_addr.sample_coverage_ena && regs.ps_input_ena.sample_coverage_ena
                ? regs.aa_config.NumSamples()
                : 1;
        info.hw.fs.z_export_format = regs.z_export_format;
        u8 stencil_ref_export_enable = regs.depth_shader_control.stencil_op_val_export_enable |
                                       regs.depth_shader_control.stencil_test_val_export_enable;
        info.hw.fs.mrtz_mask = regs.depth_shader_control.z_export_enable |
                               (stencil_ref_export_enable << 1) |
                               (regs.depth_shader_control.mask_export_enable << 2) |
                               (regs.depth_shader_control.coverage_to_mask_enable << 3);
        const u32 sample_bits = (1u << (1u << regs.aa_config.msaa_num_samples)) - 1u;
        std::array<u16, 4> aa_mask;
        for (u32 pixel = 0; pixel < 4; ++pixel) {
            aa_mask[pixel] = regs.aa_mask.pixel[pixel] & sample_bits;
        }
        info.hw.fs.aa_mask_per_pixel =
            !std::ranges::all_of(aa_mask, [&](u16 mask) { return mask == aa_mask[0]; });
        if (info.hw.fs.aa_mask_per_pixel) {
            info.hw.fs.aa_mask = aa_mask;
        }
        const auto mrt0_export_format = regs.color_export_format.GetFormat(0);
        const bool mrt0_alpha = mrt0_export_format >= AmdGpu::ShaderExportFormat::AR_32 &&
                                mrt0_export_format <= AmdGpu::ShaderExportFormat::ABGR_32;
        info.hw.fs.alpha_to_mask_enable =
            regs.alpha_to_mask.enable && !regs.depth_shader_control.alpha_to_mask_disable &&
            mrt0_alpha &&
            (regs.color_shader_mask.GetMask(0) & AmdGpu::ColorBufferMask::ComponentA) != 0;
        info.hw.fs.coverage_to_mask_enable = regs.depth_shader_control.coverage_to_mask_enable;
        if (info.hw.fs.alpha_to_mask_enable || info.hw.fs.coverage_to_mask_enable ||
            regs.depth_shader_control.mask_export_enable) {
            info.hw.fs.msaa_num_samples = regs.aa_config.msaa_num_samples;
        }
        if (regs.depth_shader_control.mask_export_enable) {
            info.hw.fs.mask_export_num_samples = regs.depth_eqaa.mask_export_num_samples;
        }
        if (info.hw.fs.alpha_to_mask_enable || info.hw.fs.coverage_to_mask_enable) {
            info.hw.fs.alpha_to_mask_num_samples =
                std::min<u32>(regs.depth_eqaa.alpha_to_mask_num_samples, 4);
            info.hw.fs.alpha_to_mask_eqaa_disable = regs.depth_eqaa.alpha_to_mask_eqaa_disable;
            u32 offsets = 0;
            for (u32 pixel = 0; pixel < 4; ++pixel) {
                offsets |= regs.alpha_to_mask.Offset(pixel) << (3 * pixel);
            }
            info.hw.fs.alpha_to_mask_offsets = offsets;
            info.hw.fs.mrt0_export_format = mrt0_export_format;
        }
        const auto& cb0_blend = regs.blend_control[0];
        if (cb0_blend.enable) {
            info.hw.fs.dual_source_blending =
                LiverpoolToVK::IsDualSourceBlendFactor(cb0_blend.color_dst_factor) ||
                LiverpoolToVK::IsDualSourceBlendFactor(cb0_blend.color_src_factor);
            if (cb0_blend.separate_alpha_blend) {
                info.hw.fs.dual_source_blending |=
                    LiverpoolToVK::IsDualSourceBlendFactor(cb0_blend.alpha_dst_factor) ||
                    LiverpoolToVK::IsDualSourceBlendFactor(cb0_blend.alpha_src_factor);
            }
        } else {
            info.hw.fs.dual_source_blending = false;
        }
        const auto& ps_inputs = regs.ps_inputs;
        for (u32 i = 0; i < regs.num_interp; i++) {
            info.hw.fs.inputs[i] = {
                .param_index = u16(ps_inputs[i].input_offset),
                .is_default = u16(ps_inputs[i].use_default),
                .is_flat = u16(ps_inputs[i].flat_shade),
                .default_value = u16(ps_inputs[i].default_value),
            };
        }
        std::array<u8, Shader::MaxColorBuffers> export_to_cb;
        std::array<u8, Shader::MaxColorBuffers> cb_to_export;
        for (u32 i = 0; i < Shader::MaxColorBuffers; i++) {
            export_to_cb[i] = static_cast<u8>(i);
            cb_to_export[i] = static_cast<u8>(i);
        }
        {
            std::array<u8, Shader::MaxColorBuffers> export_slots;
            std::array<u8, Shader::MaxColorBuffers> enabled_cbs;
            u32 num_slots = 0;
            u32 num_cbs = 0;
            for (u32 i = 0; i < Shader::MaxColorBuffers; i++) {
                if (regs.color_export_format.GetFormat(i) != AmdGpu::ShaderExportFormat::Zero) {
                    export_slots[num_slots++] = static_cast<u8>(i);
                }
                if (regs.color_shader_mask.GetMask(i) != 0) {
                    enabled_cbs[num_cbs++] = static_cast<u8>(i);
                }
            }
            if (num_slots != 0 && num_slots == num_cbs) {
                for (u32 i = 0; i < num_slots; i++) {
                    export_to_cb[export_slots[i]] = enabled_cbs[i];
                    cb_to_export[enabled_cbs[i]] = export_slots[i];
                }
            }
        }
        info.hw.fs.export_to_cb = export_to_cb;
        for (u32 i = 0; i < Shader::MaxColorBuffers; i++) {
            const auto& col_buf = regs.color_buffers[i];
            const auto data_format = col_buf.GetDataFmt();
            const auto num_format = col_buf.GetNumberFmt();
            // Metal seems to have an issue where 8-bit unorm/snorm/sRGB outputs to render target
            // need a bias applied to round correctly; detect and set the flag for that here.
            const auto needs_unorm_fixup = profile.needs_unorm_fixup &&
                                           (num_format == AmdGpu::NumberFormat::Unorm ||
                                            num_format == AmdGpu::NumberFormat::Snorm ||
                                            num_format == AmdGpu::NumberFormat::Srgb) &&
                                           (data_format == AmdGpu::DataFormat::Format8 ||
                                            data_format == AmdGpu::DataFormat::Format8_8 ||
                                            data_format == AmdGpu::DataFormat::Format8_8_8_8);
            info.hw.fs.color_buffers[i] = Shader::PsColorBuffer{
                .swizzle = col_buf.Swizzle().raw,
                .num_class = u16(AmdGpu::GetNumberClass(num_format)),
                .num_conversion = u16(col_buf.GetNumberConversion()),
                .export_format = u16(regs.color_export_format.GetFormat(cb_to_export[i])),
                .blend_self_scale =
                    !col_buf.info.blend_bypass && regs.blend_control[i].NeedsSelfScale(),
                .needs_unorm_fixup = needs_unorm_fixup,
            };
        }
        // Lowered user clip planes ride the same emulation path as guest-exported distances, so
        // the fragment side arms whenever the hardware vertex stage lowers them, keeping its input
        // locations in sync with the shifted vertex outputs.
        const bool lowers_user_clip_planes =
            regs.clipper_control.user_clip_plane_enable &&
            !regs.stage_enable.IsStageEnabled(static_cast<u32>(HwStage::Geometry));
        info.hw.fs.clip_distance_emulation =
            ((regs.vs_output_control.clip_distance_enable &&
              !regs.stage_enable.IsStageEnabled(static_cast<u32>(HwStage::Local))) ||
             lowers_user_clip_planes) &&
            profile.needs_clip_distance_emulation;
        break;
    }
    case HwStage::Compute: {
        const auto& cs_pgm = liverpool->GetCsRegs();
        info.props.num_user_data = cs_pgm.settings.num_user_regs;
        info.props.num_allocated_vgprs = cs_pgm.settings.num_vgprs * 4;
        info.props.fp_denorm_mode32 = cs_pgm.settings.fp_denorm_mode32;
        info.props.fp_denorm_mode16_64 = cs_pgm.settings.fp_denorm_mode64;
        info.props.fp_round_mode32 = cs_pgm.settings.fp_round_mode32;
        info.props.fp_round_mode16_64 = cs_pgm.settings.fp_round_mode64;
        info.props.dx10_clamp = cs_pgm.settings.dx10_clamp;
        info.hw.cs.workgroup_size = {cs_pgm.num_thread_x.full, cs_pgm.num_thread_y.full,
                                     cs_pgm.num_thread_z.full};
        info.hw.cs.tgid_enable = {cs_pgm.IsTgidEnabled(0), cs_pgm.IsTgidEnabled(1),
                                  cs_pgm.IsTgidEnabled(2)};
        info.hw.cs.shared_memory_size = cs_pgm.SharedMemSize();
        break;
    }
    default:
        break;
    }
    switch (l_stage) {
    case SwStage::Vertex:
        info.sw.vs.step_rate_0 = regs.vgt_instance_step_rate_0;
        info.sw.vs.step_rate_1 = regs.vgt_instance_step_rate_1;
        info.sw.vs.vertex_sgpr_offset = draw_indirect_params.vertex_sgpr_offset;
        info.sw.vs.instance_sgpr_offset = draw_indirect_params.instance_sgpr_offset;
        info.sw.vs.is_indirect = draw_indirect_params.is_indirect;
        info.sw.vs.tess_emulated_primitive =
            regs.primitive_type == AmdGpu::PrimitiveType::RectList ||
            regs.primitive_type == AmdGpu::PrimitiveType::QuadList;
        break;
    case SwStage::TessellationControl: {
        info.sw.tcs.num_input_control_points = regs.ls_hs_config.hs_input_control_points;
        info.sw.tcs.num_threads = regs.ls_hs_config.hs_output_control_points;
        info.sw.tcs.tess_type = regs.tess_config.type;
        info.sw.tcs.offchip_lds_enable = regs.hs_program.settings.oc_lds_en;
        break;
    }
    case SwStage::TessellationEval: {
        info.sw.tes.tess_type = regs.tess_config.type;
        info.sw.tes.tess_topology = regs.tess_config.topology;
        info.sw.tes.tess_partitioning = regs.tess_config.partitioning;
        break;
    }
    default:
        break;
    }
    return info;
}

PipelineCache::PipelineCache(const Instance& instance_, Scheduler& scheduler_,
                             AmdGpu::Liverpool* liverpool_, VideoCore::BufferCache& buffer_cache_,
                             u32 sparse_page_shift)
    : buffer_cache{buffer_cache_}, instance{instance_}, scheduler{scheduler_},
      liverpool{liverpool_},
      desc_heap{instance, scheduler.GetWorkSemaphore(), DescriptorHeapSizes} {
    const auto& vk12_props = instance.GetVk12Properties();
    profile = Shader::Profile{
        .max_viewport_width = instance.GetMaxViewportWidth(),
        .max_viewport_height = instance.GetMaxViewportHeight(),
        .max_shared_memory_size = instance.MaxComputeSharedMemorySize(),
        .supported_spirv = SpirvVersion1_6,
        .subgroup_size = instance.SubgroupSize(),
        .sparse_page_shift = sparse_page_shift,
        .max_sampled_image_descriptors = instance.MaxSampledImageDescriptors(),
        .support_int8 = instance.IsShaderInt8Supported(),
        .support_int16 = instance.IsShaderInt16Supported(),
        .support_int64 = instance.IsShaderInt64Supported(),
        .support_float16 = instance.IsShaderFloat16Supported(),
        .support_float64 = instance.IsShaderFloat64Supported(),
        .supports_denorm_behavior_independence =
            vk12_props.denormBehaviorIndependence != vk::ShaderFloatControlsIndependence::eNone,
        .supports_rounding_mode_independence =
            vk12_props.roundingModeIndependence != vk::ShaderFloatControlsIndependence::eNone,
        .support_fp16_denorm_preserve = bool(vk12_props.shaderDenormPreserveFloat16),
        .support_fp16_denorm_flush = bool(vk12_props.shaderDenormFlushToZeroFloat16),
        .support_fp16_round_to_zero = bool(vk12_props.shaderRoundingModeRTZFloat16),
        .support_fp32_denorm_preserve = bool(vk12_props.shaderDenormPreserveFloat32),
        .support_fp32_denorm_flush = bool(vk12_props.shaderDenormFlushToZeroFloat32),
        .support_fp32_round_to_zero = bool(vk12_props.shaderRoundingModeRTZFloat32),
        .support_fp64_denorm_preserve = bool(vk12_props.shaderDenormPreserveFloat64),
        .support_fp64_denorm_flush = bool(vk12_props.shaderDenormFlushToZeroFloat64),
        .support_fp64_round_to_zero = bool(vk12_props.shaderRoundingModeRTZFloat64),
        .support_fp16_signed_zero_inf_nan_preserve =
            bool(vk12_props.shaderSignedZeroInfNanPreserveFloat16),
        .support_fp32_signed_zero_inf_nan_preserve =
            bool(vk12_props.shaderSignedZeroInfNanPreserveFloat32),
        .support_fp64_signed_zero_inf_nan_preserve =
            bool(vk12_props.shaderSignedZeroInfNanPreserveFloat64),
        .supports_image_load_store_lod = instance_.IsImageLoadStoreLodSupported(),
        .supports_native_cube_calc = instance_.IsAmdGcnShaderSupported(),
        .supports_trinary_minmax = instance_.IsAmdShaderTrinaryMinMaxSupported(),
        .supports_buffer_fp32_atomic_min_max =
            instance_.IsShaderAtomicFloatBuffer32MinMaxSupported(),
        .supports_image_fp32_atomic_min_max = instance_.IsShaderAtomicFloatImage32MinMaxSupported(),
        .supports_shared_fp32_atomic_min_max =
            instance_.IsShaderAtomicFloatShared32MinMaxSupported(),
        .supports_buffer_int64_atomics = instance_.IsBufferInt64AtomicsSupported(),
        .supports_shared_int64_atomics = instance_.IsSharedInt64AtomicsSupported(),
        .supports_workgroup_explicit_memory_layout =
            instance_.IsWorkgroupMemoryExplicitLayoutSupported(),
        .supports_amd_shader_explicit_vertex_parameter =
            instance_.IsAmdShaderExplicitVertexParameterSupported(),
        .supports_fragment_shader_barycentric = instance_.IsFragmentShaderBarycentricSupported(),
        .supports_sampled_image_array_non_uniform_indexing =
            instance_.IsSampledImageArrayNonUniformIndexingSupported(),
        .supports_shader_subgroup_clock = instance_.IsShaderSubgroupClockSupported(),
        .needs_manual_interpolation = instance.IsFragmentShaderBarycentricSupported() &&
                                      instance.GetDriverID() == vk::DriverId::eNvidiaProprietary,
        .needs_lds_barriers = instance.GetDriverID() == vk::DriverId::eNvidiaProprietary ||
                              instance.GetDriverID() == vk::DriverId::eMesaKosmickrisp,
        .needs_buffer_offsets = instance.StorageMinAlignment() > 4,
        .needs_unorm_fixup = instance.GetDriverID() == vk::DriverId::eMesaKosmickrisp,
        .needs_clip_distance_emulation = instance.GetDriverID() == vk::DriverId::eNvidiaProprietary,
        .supports_shader_stencil_export = instance_.IsShaderStencilExportSupported(),
        .fast_shader_math = EmulatorSettings.IsFastShaderMath(),
        .support_bda = instance_.IsBufferDeviceAddressSupported(),
    };
    const auto initial_data = LoadVkPipelineCacheData();
    const vk::PipelineCacheCreateInfo cache_info = {
        .initialDataSize = initial_data.size(),
        .pInitialData = initial_data.empty() ? nullptr : initial_data.data(),
    };
    auto [cache_result, cache] = instance.GetDevice().createPipelineCacheUnique(cache_info);
    ASSERT_MSG(cache_result == vk::Result::eSuccess, "Failed to create pipeline cache: {}",
               vk::to_string(cache_result));
    pipeline_cache = std::move(cache);

    u32 num_workers = 4;
    if (const char* env = std::getenv("SHADPS4_PIPE_WORKERS")) {
        num_workers = static_cast<u32>(std::clamp(std::atoi(env), 0, 16));
    }
    if (const char* env = std::getenv("SHADPS4_PIPE_WAIT_US")) {
        pipe_wait_per_frame_ns = static_cast<s64>(std::max(0, std::atoi(env))) * 1000;
    }
    if (num_workers != 0) {
        compiler = std::make_unique<PipelineCompiler>(num_workers);
    }
    LOG_INFO(Render_Vulkan, "Pipeline compiler workers: {}, per-frame wait budget {} us",
             num_workers, pipe_wait_per_frame_ns / 1000);
    WarmUp();
}

PipelineCache::~PipelineCache() {
    if (compiler) {
        compiler->Shutdown();
    }
    SaveVkPipelineCacheData();
}

static std::filesystem::path VkPipelineCachePath() {
    return Common::FS::GetUserPath(Common::FS::PathType::CacheDir) / "vk_pipeline_cache.bin";
}

namespace {
constexpr u32 VkCacheMagic = 0x43504b56;
constexpr u32 VkCacheVersion = 1;
struct VkCacheHeader {
    u32 magic;
    u32 version;
    u64 payload_size;
    u64 payload_hash;
    u8 pipeline_cache_uuid[VK_UUID_SIZE];
    u32 vendor_id;
    u32 device_id;
    u32 driver_version;
    u32 reserved;
};
} // namespace

std::vector<u8> PipelineCache::LoadVkPipelineCacheData() {
    if (std::getenv("SHADPS4_PIPE_NO_VKCACHE")) {
        return {};
    }
    try {
        const auto path = VkPipelineCachePath();
        std::error_code ec;
        if (!std::filesystem::exists(path, ec)) {
            LOG_INFO(Render_Vulkan, "VkPipelineCache: no saved data");
            return {};
        }
        const auto file_size = std::filesystem::file_size(path, ec);
        if (ec || file_size < sizeof(VkCacheHeader) || file_size > (1ull << 31)) {
            LOG_WARNING(Render_Vulkan, "VkPipelineCache: saved file has bad size, ignoring");
            return {};
        }
        std::ifstream in(path, std::ios::binary);
        std::vector<u8> blob(file_size);
        if (!in.read(reinterpret_cast<char*>(blob.data()), static_cast<std::streamsize>(file_size))) {
            LOG_WARNING(Render_Vulkan, "VkPipelineCache: short read, ignoring");
            return {};
        }
        VkCacheHeader header{};
        std::memcpy(&header, blob.data(), sizeof(header));
        const auto props = instance.GetPhysicalDevice().getProperties();
        if (header.magic != VkCacheMagic || header.version != VkCacheVersion ||
            header.payload_size != file_size - sizeof(VkCacheHeader)) {
            LOG_WARNING(Render_Vulkan, "VkPipelineCache: wrong magic, version or size, ignoring");
            return {};
        }
        if (header.vendor_id != props.vendorID || header.device_id != props.deviceID ||
            header.driver_version != props.driverVersion ||
            std::memcmp(header.pipeline_cache_uuid, props.pipelineCacheUUID.data(),
                        VK_UUID_SIZE) != 0) {
            LOG_WARNING(Render_Vulkan, "VkPipelineCache: saved for another device or driver, ignoring");
            return {};
        }
        std::vector<u8> payload(blob.begin() + sizeof(VkCacheHeader), blob.end());
        if (XXH3_64bits(payload.data(), payload.size()) != header.payload_hash) {
            LOG_WARNING(Render_Vulkan, "VkPipelineCache: checksum mismatch, ignoring");
            return {};
        }
        LOG_INFO(Render_Vulkan, "VkPipelineCache: loaded {} bytes", payload.size());
        if (PipeStats::Enabled()) {
            LOG_WARNING(Render_Vulkan, "DBG pipe vkcache loaded {} bytes", payload.size());
        }
        return payload;
    } catch (...) {
        LOG_WARNING(Render_Vulkan, "VkPipelineCache: exception while loading, ignoring");
        return {};
    }
}

void PipelineCache::SaveVkPipelineCacheData() {
    if (!pipeline_cache || std::getenv("SHADPS4_PIPE_NO_VKCACHE")) {
        return;
    }
    try {
        const auto start = std::chrono::steady_clock::now();
        auto [result, data] = instance.GetDevice().getPipelineCacheData(*pipeline_cache);
        if (result != vk::Result::eSuccess || data.empty()) {
            LOG_WARNING(Render_Vulkan, "VkPipelineCache: could not get data ({})",
                        vk::to_string(result));
            return;
        }
        const auto props = instance.GetPhysicalDevice().getProperties();
        VkCacheHeader header{};
        header.magic = VkCacheMagic;
        header.version = VkCacheVersion;
        header.payload_size = data.size();
        header.payload_hash = XXH3_64bits(data.data(), data.size());
        std::memcpy(header.pipeline_cache_uuid, props.pipelineCacheUUID.data(), VK_UUID_SIZE);
        header.vendor_id = props.vendorID;
        header.device_id = props.deviceID;
        header.driver_version = props.driverVersion;
        const auto path = VkPipelineCachePath();
        auto tmp = path;
        tmp += ".tmp";
        std::error_code ec;
        std::filesystem::create_directories(path.parent_path(), ec);
        {
            std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
            out.write(reinterpret_cast<const char*>(&header), sizeof(header));
            out.write(reinterpret_cast<const char*>(data.data()),
                      static_cast<std::streamsize>(data.size()));
            if (!out) {
                LOG_WARNING(Render_Vulkan, "VkPipelineCache: write failed");
                return;
            }
        }
        std::filesystem::rename(tmp, path, ec);
        if (ec) {
            LOG_WARNING(Render_Vulkan, "VkPipelineCache: rename failed");
            return;
        }
        vk_cache_saved_pipelines = PipeStats::Get().created.load();
        const auto save_ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
                .count();
        LOG_INFO(Render_Vulkan, "VkPipelineCache: saved {} bytes in {:.0f} ms", data.size(),
                 save_ms);
        if (PipeStats::Enabled()) {
            LOG_WARNING(Render_Vulkan, "DBG pipe vkcache saved {} bytes in {:.0f} ms", data.size(),
                        save_ms);
        }
    } catch (...) {
        LOG_WARNING(Render_Vulkan, "VkPipelineCache: exception while saving");
    }
}

void PipelineCache::MaybeSaveVkPipelineCache() {
    const s64 now = std::chrono::duration_cast<std::chrono::seconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count();
    if (vk_cache_last_save_s == 0) {
        vk_cache_last_save_s = now;
        return;
    }
    if (now - vk_cache_last_save_s < 30) {
        return;
    }
    vk_cache_last_save_s = now;
    if (PipeStats::Get().created.load() != vk_cache_saved_pipelines && (!compiler || compiler->Pending() == 0)) {
        SaveVkPipelineCacheData();
    }
}

void PipelineCache::ProcessFinishedPipelines() {
    if (!compiler || !compiler->HasFinished()) {
        return;
    }
    finished_jobs.clear();
    compiler->DrainFinished(finished_jobs);
    auto& stats = PipeStats::Get();
    for (auto& job : finished_jobs) {
        stats.create_ns += job->create_ns;
        if (job->result == vk::Result::eSuccess) {
            ++stats.created;
        } else {
            ++stats.failed;
        }
        if (PipeStats::Enabled()) {
            LOG_WARNING(Render_Vulkan,
                        "DBG pipe done {:#x} create_ms={:.1f} queue_ms={:.1f} result={}", job->hash,
                        job->create_ns / 1e6, job->queue_ns / 1e6, vk::to_string(job->result));
        }
        job->owner->OnCreated(std::move(job->pipeline), job->result, job->debug_name);
        if (job->result == vk::Result::eSuccess && job->register_data) {
            RegisterPipelineData(job->key, job->hash, job->sdata);
        }
    }
    finished_jobs.clear();
}

bool PipelineCache::ShouldWaitForPipeline(const GraphicsPipelineKey& key) {
    if (pipe_wait_per_frame_ns <= 0) {
        return false;
    }
    const bool depth_only = key.num_color_attachments == 0 &&
                            key.z_format != AmdGpu::DepthBuffer::ZFormat::Invalid;
    const bool rect = key.prim_type == AmdGpu::PrimitiveType::RectList;
    return depth_only || rect;
}

void PipelineCache::PipeStatsTick() {
    if (!PipeStats::Enabled()) {
        return;
    }
    const s64 now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count();
    if (pipe_stats_last_ns == 0) {
        pipe_stats_last_ns = now;
        return;
    }
    if (now - pipe_stats_last_ns < 1000000000) {
        return;
    }
    auto& s = PipeStats::Get();
    const u64 created = s.created.load(), failed = s.failed.load(), hits = s.hits.load(),
              misses = s.misses.load(), skipped = s.skipped_draws.load(),
              translate = s.translate_ns.load(), layout = s.layout_ns.load(),
              create = s.create_ns.load(), waited = s.waited_ns.load(),
              compute = s.compute_ns.load(), compute_created = s.compute_created.load();
    LOG_WARNING(Render_Vulkan,
                "DBG pipe: gfx_created={} failed={} hits={} misses={} skipped_draws={} "
                "translate_ms={:.0f} layout_ms={:.0f} create_ms={:.0f} waited_ms={:.0f} "
                "compute_created={} compute_ms={:.0f} queue_depth={} total_gfx={} dt={:.2f}s",
                created - pipe_last_created, failed - pipe_last_failed, hits - pipe_last_hits,
                misses - pipe_last_misses, skipped - pipe_last_skipped,
                (translate - pipe_last_translate_ns) / 1e6, (layout - pipe_last_layout_ns) / 1e6,
                (create - pipe_last_create_ns) / 1e6, (waited - pipe_last_waited_ns) / 1e6,
                compute_created - pipe_last_compute_created, (compute - pipe_last_compute_ns) / 1e6,
                compiler ? compiler->Pending() : 0u, graphics_pipelines.size(),
                (now - pipe_stats_last_ns) / 1e9);
    pipe_last_created = created;
    pipe_last_failed = failed;
    pipe_last_hits = hits;
    pipe_last_misses = misses;
    pipe_last_skipped = skipped;
    pipe_last_translate_ns = translate;
    pipe_last_layout_ns = layout;
    pipe_last_create_ns = create;
    pipe_last_waited_ns = waited;
    pipe_last_compute_ns = compute;
    pipe_last_compute_created = compute_created;
    pipe_stats_last_ns = now;
}

const GraphicsPipeline* PipelineCache::GetGraphicsPipeline(const DrawIndirectParams params) {
    draw_indirect_params = params;
    ProcessFinishedPipelines();
    PipeStatsTick();
    MaybeSaveVkPipelineCache();
    if (!RefreshGraphicsKey()) {
        return nullptr;
    }
    auto& stats = PipeStats::Get();
    const auto [it, is_new] = graphics_pipelines.try_emplace(graphics_key);
    if (!is_new) {
        ++stats.hits;
    }
    if (is_new) {
        ++stats.misses;
        const auto pipeline_hash = std::hash<GraphicsPipelineKey>{}(graphics_key);
        LOG_INFO(Render_Vulkan, "Compiling graphics pipeline {:#x}", pipeline_hash);
        if (std::getenv("SHADPS4_DBG_SHADER_ID")) {
            std::string stages;
            for (auto stage = 0; stage < MaxShaderStages; ++stage) {
                if (infos[stage]) {
                    stages += fmt::format(" {}={:#x}", infos[stage]->hw_stage, infos[stage]->pgm_hash);
                }
            }
            LOG_WARNING(Render_Vulkan, "DBG pipeline {:#x}:{}", pipeline_hash, stages);
            const auto& dbg_regs = liverpool->regs;
            std::string cbs;
            for (u32 cb = 0; cb < AmdGpu::NUM_COLOR_BUFFERS; ++cb) {
                const auto& col_buf = dbg_regs.color_buffers[cb];
                if (!col_buf) {
                    continue;
                }
                cbs += fmt::format(
                    " [cb{} addr={:#x} df={} nf={} exp={} tmask={:#x} smask={:#x}]", cb,
                    col_buf.Address(), static_cast<int>(col_buf.GetDataFmt()),
                    static_cast<int>(col_buf.GetNumberFmt()),
                    static_cast<int>(dbg_regs.color_export_format.GetFormat(cb)),
                    dbg_regs.color_target_mask.GetMask(cb), dbg_regs.color_shader_mask.GetMask(cb));
            }
            LOG_WARNING(Render_Vulkan, "DBG pipeline cb {:#x} mrt_mask={:#x}{}", pipeline_hash,
                        graphics_key.mrt_mask, cbs);
        }

        DebugCapturePipeline(false);
        GraphicsPipeline::SerializationSupport sdata{};
        it.value() = std::make_unique<GraphicsPipeline>(
            instance, scheduler, desc_heap, profile, graphics_key, *pipeline_cache, infos,
            runtime_infos, fetch_shader, modules, sdata, false, compiler.get(), pipeline_hash);

        if (it->second->IsReady() && !it->second->IsFailed()) {
            ++stats.created;
            RegisterPipelineData(graphics_key, pipeline_hash, sdata);
        } else if (it->second->IsFailed()) {
            ++stats.failed;
        }
        ++num_new_pipelines;

        if (EmulatorSettings.IsShaderCollect()) {
            for (auto stage = 0; stage < MaxShaderStages; ++stage) {
                if (infos[stage]) {
                    auto& m = modules[stage];
                    module_related_pipelines[m].emplace_back(graphics_key);
                }
            }
        }
    }
    GraphicsPipeline* pipeline = it->second.get();
    if (!pipeline->IsReady() && ShouldWaitForPipeline(graphics_key)) {
        if (pipe_wait_frame != frame_counter) {
            pipe_wait_frame = frame_counter;
            pipe_wait_budget_ns = pipe_wait_per_frame_ns;
        }
        if (pipe_wait_budget_ns > 0) {
            const auto wait_start = std::chrono::steady_clock::now();
            DbgWatchdog::Mark(DbgWatchdog::Slot::Gpu, "pipe:wait");
            compiler->WaitFor(pipeline, pipe_wait_budget_ns);
            DbgWatchdog::Mark(DbgWatchdog::Slot::Gpu, "pipe:done");
            const auto waited = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                    std::chrono::steady_clock::now() - wait_start)
                                    .count();
            pipe_wait_budget_ns -= waited;
            stats.waited_ns += static_cast<u64>(waited);
            ProcessFinishedPipelines();
        }
    }
    if (!pipeline->IsReady()) {
        ++stats.skipped_draws;
        DbgProf::FrameLog::SkipNotReady();
        return nullptr;
    }
    if (pipeline->IsFailed()) {
        return nullptr;
    }
    return pipeline;
}

const ComputePipeline* PipelineCache::GetComputePipeline() {
    PipeStatsTick();
    if (!RefreshComputeKey()) {
        return nullptr;
    }
    const auto [it, is_new] = compute_pipelines.try_emplace(compute_key);
    if (is_new) {
        const auto pipeline_hash = std::hash<ComputePipelineKey>{}(compute_key);
        LOG_INFO(Render_Vulkan, "Compiling compute pipeline {:#x}", pipeline_hash);

        DebugCapturePipeline(true);
        ComputePipeline::SerializationSupport sdata{};
        const auto compute_start = std::chrono::steady_clock::now();
        it.value() = std::make_unique<ComputePipeline>(instance, scheduler, desc_heap, profile,
                                                       *pipeline_cache, compute_key, *infos[0],
                                                       modules[0], sdata, false);
        PipeStats::Get().compute_ns += static_cast<u64>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - compute_start)
                .count());
        ++PipeStats::Get().compute_created;
        RegisterPipelineData(compute_key, sdata);
        ++num_new_pipelines;

        if (EmulatorSettings.IsShaderCollect()) {
            auto& m = modules[0];
            module_related_pipelines[m].emplace_back(compute_key);
        }
    }
    if (!it->second->Resolve()) {
        return nullptr;
    }
    return it->second.get();
}

bool PipelineCache::RefreshGraphicsKey() {
    std::memset(&graphics_key, 0, sizeof(GraphicsPipelineKey));
    const auto& regs = liverpool->regs;
    auto& key = graphics_key;

    const bool db_enabled = regs.depth_buffer.DepthValid() || regs.depth_buffer.StencilValid();

    key.z_format = regs.depth_buffer.DepthValid() ? regs.depth_buffer.z_info.format
                                                  : AmdGpu::DepthBuffer::ZFormat::Invalid;
    key.stencil_format = regs.depth_buffer.StencilValid()
                             ? regs.depth_buffer.stencil_info.format
                             : AmdGpu::DepthBuffer::StencilFormat::Invalid;
    key.depth_clamp_enable = !regs.depth_render_override.disable_viewport_clamp;
    key.depth_clip_enable = regs.clipper_control.ZclipEnable();
    key.clip_space = regs.clipper_control.clip_space;
    key.provoking_vtx_last = regs.polygon_control.provoking_vtx_last;
    key.prim_type = regs.primitive_type;
    key.polygon_mode = regs.polygon_control.PolyMode();
    key.patch_control_points =
        regs.stage_enable.hs_en ? regs.ls_hs_config.hs_input_control_points : 0;
    key.logic_op = regs.color_control.rop3;
    key.depth_samples = db_enabled ? regs.depth_buffer.NumSamples() : 1;
    key.num_samples = key.depth_samples;
    key.sample_mask = 0;
    for (const u16 pixel_mask : regs.aa_mask.pixel) {
        key.sample_mask |= pixel_mask;
    }
    key.cb_shader_mask = regs.color_shader_mask;

    const bool skip_cb_binding =
        regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Disable;

    // First pass to fill render target information needed by shader recompiler
    for (s32 cb = 0; cb < AmdGpu::NUM_COLOR_BUFFERS && !skip_cb_binding; ++cb) {
        const auto& col_buf = regs.color_buffers[cb];
        if (!col_buf ||
            !(regs.color_target_mask.GetMask(cb) & regs.color_shader_mask.GetMask(cb))) {
            // No attachment bound or writing to it is disabled.
            continue;
        }

        // Fill color target information
        key.color_buffers[cb] = ColorBuffer{
            .data_format = u16(col_buf.GetDataFmt()),
            .num_format = u16(col_buf.GetNumberFmt()),
            .blend_self_scale =
                !col_buf.info.blend_bypass && regs.blend_control[cb].NeedsSelfScale(),
        };
    }

    // Compile and bind shader stages
    if (!RefreshGraphicsStages()) {
        return false;
    }

    // Second pass to mask out render targets not written by shader and fill remaining info
    u8 color_samples = 0;
    bool all_color_samples_same = true;
    for (s32 cb = 0; cb < key.num_color_attachments && !skip_cb_binding; ++cb) {
        const auto& col_buf = regs.color_buffers[cb];
        const u32 target_mask =
            regs.color_target_mask.GetMask(cb) & regs.color_shader_mask.GetMask(cb);
        if (!col_buf || !target_mask) {
            continue;
        }
        if ((key.mrt_mask & (1u << cb)) == 0) {
            std::memset(&key.color_buffers[cb], 0, sizeof(Shader::PsColorBuffer));
            continue;
        }

        // Fill color blending information
        if (regs.blend_control[cb].enable && !col_buf.info.blend_bypass) {
            key.blend_controls[cb] = regs.blend_control[cb];
        }

        // Apply swizzle to target mask
        key.write_masks[cb] = vk::ColorComponentFlags{col_buf.Swizzle().ApplyMask(target_mask)};

        // Fill color samples
        const u8 prev_color_samples = std::exchange(color_samples, col_buf.NumSamples());
        all_color_samples_same &= color_samples == prev_color_samples || prev_color_samples == 0;
        key.color_samples[cb] = color_samples;
        key.num_samples = std::max(key.num_samples, color_samples);
    }

    // Force all color samples to match depth samples to avoid unsupported MSAA configuration
    if (color_samples != 0) {
        const bool depth_mismatch = db_enabled && color_samples != key.depth_samples;
        if (!all_color_samples_same && !instance.IsMixedAnySamplesSupported() ||
            all_color_samples_same && depth_mismatch && !instance.IsMixedDepthSamplesSupported()) {
            key.color_samples.fill(key.depth_samples);
            key.num_samples = key.depth_samples;
        }
    }

    return true;
}

bool PipelineCache::RefreshGraphicsStages() {
    const auto& regs = liverpool->regs;
    auto& key = graphics_key;
    fetch_shader = nullptr;

    Shader::Backend::Bindings binding{};
    bool stage_failed{};
    const auto bind_stage = [&](HwStage stage_in, SwStage stage_out) -> bool {
        const auto stage_in_idx = static_cast<u32>(stage_in);
        const auto stage_out_idx = static_cast<u32>(stage_out);
        if (!regs.stage_enable.IsStageEnabled(stage_in_idx)) {
            key.stage_hashes[stage_out_idx] = 0;
            infos[stage_out_idx] = nullptr;
            return false;
        }

        const auto* pgm = regs.ProgramForStage(stage_in_idx);
        if (!pgm || !pgm->Address<u32*>()) {
            key.stage_hashes[stage_out_idx] = 0;
            infos[stage_out_idx] = nullptr;
            return false;
        }

        const auto params = AmdGpu::GetParams(*pgm);
        std::tie(infos[stage_out_idx], modules[stage_out_idx], key.stage_hashes[stage_out_idx]) =
            GetProgram(stage_in, stage_out, params, binding);
        if (!infos[stage_out_idx]) {
            stage_failed = true;
            return false;
        }
        return true;
    };

    infos.fill(nullptr);
    modules.fill(nullptr);

    bind_stage(HwStage::Fragment, SwStage::Fragment);
    if (stage_failed) {
        return false;
    }

    const auto* fs_info = infos[static_cast<u32>(SwStage::Fragment)];
    key.mrt_mask = fs_info ? fs_info->mrt_mask : 0u;
    key.num_color_attachments = std::bit_width(key.mrt_mask);

    switch (regs.stage_enable.raw) {
    case AmdGpu::ShaderStageEnable::VgtStages::EsGs:
        if (!instance.IsGeometryStageSupported()) {
            LOG_WARNING(Render_Vulkan, "Geometry shader stage unsupported, skipping");
            return false;
        }
        if (regs.vgt_gs_mode.onchip || regs.vgt_strmout_config.raw) {
            LOG_WARNING(Render_Vulkan, "Geometry shader features unsupported, skipping");
            return false;
        }
        if (!bind_stage(HwStage::Export, SwStage::Vertex)) {
            return false;
        }
        if (!bind_stage(HwStage::Geometry, SwStage::Geometry)) {
            return false;
        }
        break;
    case AmdGpu::ShaderStageEnable::VgtStages::LsHs:
        if (!instance.IsTessellationSupported()) {
            return false;
        }
        if (!bind_stage(HwStage::Hull, SwStage::TessellationControl)) {
            return false;
        }
        if (!bind_stage(HwStage::Vertex, SwStage::TessellationEval)) {
            return false;
        }
        if (!bind_stage(HwStage::Local, SwStage::Vertex)) {
            return false;
        }
        break;
    case AmdGpu::ShaderStageEnable::VgtStages::LsHsEsGs:
        if (!instance.IsTessellationSupported()) {
            return false;
        }
        if (!instance.IsGeometryStageSupported()) {
            LOG_WARNING(Render_Vulkan, "Geometry shader stage unsupported, skipping");
            return false;
        }
        if (regs.vgt_gs_mode.onchip || regs.vgt_strmout_config.raw) {
            LOG_WARNING(Render_Vulkan, "Geometry shader features unsupported, skipping");
            return false;
        }
        if (!bind_stage(HwStage::Hull, SwStage::TessellationControl)) {
            return false;
        }
        if (!bind_stage(HwStage::Export, SwStage::TessellationEval)) {
            return false;
        }
        if (!bind_stage(HwStage::Local, SwStage::Vertex)) {
            return false;
        }
        if (!bind_stage(HwStage::Geometry, SwStage::Geometry)) {
            return false;
        }
        break;
    case AmdGpu::ShaderStageEnable::VgtStages::Vs:
        bind_stage(HwStage::Vertex, SwStage::Vertex);
        break;
    default:
        LOG_WARNING(Render_Vulkan, "unimplemented shader stage {}", (u32)regs.stage_enable.raw);
        return false;
    }
    if (stage_failed) {
        return false;
    }

    const auto* vs_info = infos[static_cast<u32>(SwStage::Vertex)];
    if (vs_info && fetch_shader && !instance.IsVertexInputDynamicState()) {
        // Without vertex input dynamic state, the pipeline needs to specialize on format.
        // Stride will still be handled outside the pipeline using dynamic state.
        u32 vertex_binding = 0;
        for (const auto& attrib : fetch_shader->attributes) {
            const auto& buffer = attrib.GetSharp(*vs_info);
            ASSERT_MSG(vertex_binding < MaxVertexBufferCount,
                       "Vertex attribute binding count exceeded limit: {} >= {}", vertex_binding,
                       MaxVertexBufferCount);
            key.vertex_buffer_formats[vertex_binding++] =
                Vulkan::LiverpoolToVK::SurfaceFormat(buffer.GetDataFmt(), buffer.GetNumberFmt());
        }
    }

    return true;
}

bool PipelineCache::RefreshComputeKey() {
    Shader::Backend::Bindings binding{};
    const auto& cs_pgm = liverpool->GetCsRegs();
    const auto cs_params = AmdGpu::GetParams(cs_pgm);
    std::tie(infos[0], modules[0], compute_key.value) =
        GetProgram(HwStage::Compute, SwStage::Compute, cs_params, binding);
    return infos[0] != nullptr;
}

void PipelineCache::InitializeDescriptorReader(Shader::Info& info) {
    info.read_descriptor_memory = [this](VAddr address, void* destination, u64 size) {
        const Common::AssertThrowScope suspend{false};
        auto* memory = Core::Memory::Instance();
        if (!memory->IsValidGpuMapping(address, size)) {
            return false;
        }
        if (buffer_cache.IsRegionGpuModified(address, size)) {
            DbgProf::Scope prof_read{DbgProf::ReadDescriptor};
            buffer_cache.ReadMemory(address, size, false, false, true);
        }
        memory->CopySparseMemory(address, static_cast<u8*>(destination), size);
        return true;
    };
    info.acquire_packed_table = [this](VAddr address, u64 size, u32 stride_dw, u32 offset_dw,
                                       u32 count) {
        const Common::AssertThrowScope suspend{false};
        return AcquirePackedTable(address, size, stride_dw, offset_dw, count);
    };
}

void PipelineCache::DebugCapturePipeline(bool is_compute) {
    static const char* const dump_dir = std::getenv("SHADPS4_RT_DUMP_DIR");
    if (!dump_dir || !*dump_dir) {
        return;
    }
    namespace fs = std::filesystem;
    const fs::path dir = fs::path{dump_dir} / "last_pipeline";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    std::ofstream summary{dir / "summary.txt"};
    const auto write_stage = [&](const Shader::Info* info, vk::ShaderModule module) {
        if (!info) {
            return;
        }
        summary << fmt::format("stage={} hash={:#x}\n", info->hw_stage, info->pgm_hash);
        const auto it = dbg_spv.find(reinterpret_cast<u64>(static_cast<VkShaderModule>(module)));
        if (it != dbg_spv.end()) {
            std::ofstream out{dir / fmt::format("{}_{:#x}.spv", info->hw_stage, info->pgm_hash),
                              std::ios::binary};
            out.write(reinterpret_cast<const char*>(it->second.data()),
                      static_cast<std::streamsize>(it->second.size() * sizeof(u32)));
        }
    };
    if (is_compute) {
        summary << "kind=compute\n";
        write_stage(infos[0], modules[0]);
    } else {
        summary << fmt::format(
            "kind=graphics prim_type={} num_color_attachments={} mrt_mask={:#x} num_samples={} "
            "patch_control_points={}\n",
            static_cast<u32>(graphics_key.prim_type), graphics_key.num_color_attachments,
            graphics_key.mrt_mask, graphics_key.num_samples, graphics_key.patch_control_points);
        for (u32 stage = 0; stage < MaxShaderStages; ++stage) {
            write_stage(infos[stage], modules[stage]);
        }
    }
    summary.flush();
}

Shader::Info::PackedTableRef PipelineCache::AcquirePackedTable(VAddr address, u64 size,
                                                               u32 stride_dw, u32 offset_dw,
                                                               u32 count) {
    auto& table = packed_tables[std::make_tuple(address, size, stride_dw, offset_dw, count)];
    if (table.refreshed_frame == frame_counter && !table.packed.empty()) {
        return {table.packed.data(), table.generation, table.extent};
    }
    table.refreshed_frame = frame_counter;
    auto* memory = Core::Memory::Instance();
    const u64 record_size = u64{stride_dw} * 4;
    const u64 offset_bytes = u64{offset_dw} * 4;
    std::vector<u32> packed(u64{count} * 8 + 8, 0u);
    if (memory->IsValidGpuMapping(address, size)) {
        if (buffer_cache.IsRegionGpuModified(address, size)) {
            DbgProf::Scope prof_read{DbgProf::ReadPacked};
            buffer_cache.ReadMemory(address, size, false, false, true);
        }
        table.scratch.resize((size + 3) / 4);
        auto* bytes = reinterpret_cast<u8*>(table.scratch.data());
        memory->CopySparseMemory(address, bytes, size);
        for (u64 i = 0; i < count && (i + 1) * record_size <= size; ++i) {
            std::memcpy(packed.data() + i * 8, bytes + i * record_size + offset_bytes,
                        8 * sizeof(u32));
        }
    }
    if (table.packed.empty() || packed != table.packed) {
        table.packed = std::move(packed);
        ++table.generation;
        u32 extent = 0;
        for (u32 i = count; i > 0; --i) {
            const u32* slot = table.packed.data() + u64{i - 1} * 8;
            bool any = false;
            for (u32 k = 0; k < 8; ++k) {
                any |= slot[k] != 0;
            }
            if (any) {
                extent = i;
                break;
            }
        }
        table.extent = extent;
    }
    return {table.packed.data(), table.generation, table.extent};
}

static void SaveGapShader(std::span<const u32> code, const std::string& name) {
    const char* env_dir = std::getenv("SHADPS4_SHADER_GAP_DIR");
    const std::filesystem::path dir =
        env_dir && env_dir[0] != '\0'
            ? std::filesystem::path{env_dir}
            : Common::FS::GetUserPath(Common::FS::PathType::ShaderDir) / "dumps" / "gaps";
    const auto path = dir / fmt::format("{}.bin", name);
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    std::ofstream file{path, std::ios::binary | std::ios::trunc};
    file.write(reinterpret_cast<const char*>(code.data()),
               static_cast<std::streamsize>(code.size_bytes()));
    file.close();
    if (file.fail()) {
        LOG_ERROR(Render_Vulkan, "ShaderGap: could not save {}", path.string());
    } else {
        LOG_ERROR(Render_Vulkan, "ShaderGap: saved {}", path.string());
    }
}

static void SaveSuspectShader(const Shader::Info& info, std::span<const u32> code) {
    static const bool enabled = [] {
        const char* env = std::getenv("SHADPS4_SUSPECT_DUMP");
        return !env || env[0] != '0';
    }();
    static std::mutex mutex;
    static std::unordered_set<u64> saved;
    if (!enabled || info.suspect_reasons.empty()) {
        return;
    }
    const std::scoped_lock lock{mutex};
    if (!saved.insert(info.pgm_hash).second) {
        return;
    }
    const auto dir = Common::FS::GetUserPath(Common::FS::PathType::ShaderDir) / "dumps" / "suspect";
    const auto path = dir / fmt::format("{}_{:#018x}.bin", info.hw_stage, info.pgm_hash);
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    std::ofstream file{path, std::ios::binary | std::ios::trunc};
    file.write(reinterpret_cast<const char*>(code.data()),
               static_cast<std::streamsize>(code.size_bytes()));
    file.close();
    LOG_WARNING(Render_Vulkan, "suspect shader {:#x} stage {} reason: {} ({})", info.pgm_hash,
                info.hw_stage, fmt::join(info.suspect_reasons, "; "),
                file.fail() ? "save failed" : "saved");
}

vk::ShaderModule PipelineCache::CompileModule(Shader::Info& info, Shader::RuntimeInfo& runtime_info,
                                              const std::span<const u32>& code, size_t perm_idx,
                                              Shader::Backend::Bindings& binding) {
    LOG_INFO(Render_Vulkan, "Compiling {} shader {:#x} {}", info.hw_stage, info.pgm_hash,
             perm_idx != 0 ? "(permutation)" : "");
    const auto translate_start = std::chrono::steady_clock::now();
    DumpShader(code, info.pgm_hash, info.hw_stage, perm_idx, "bin");

    std::vector<u32> spv;
    std::optional<std::vector<u32>> patch;
    bool is_patched{};
    vk::ShaderModule module{};

    const auto compile = [&] {
        InitializeDescriptorReader(info);
        const auto ir_program =
            Shader::TranslateProgram(code, pools, info, runtime_info, profile);
        if (info.translation_failed) {
            SaveGapShader(code, GetShaderName(info.hw_stage, info.pgm_hash));
        }
        spv = Shader::Backend::SPIRV::EmitSPIRV(profile, runtime_info, ir_program, binding);
        patch = GetShaderPatch(info.pgm_hash, info.hw_stage, perm_idx, "spv");
        is_patched = patch && EmulatorSettings.IsPatchShaders();
        if (is_patched) {
            LOG_INFO(Loader, "Loaded patch for {} shader {:#x}", info.hw_stage, info.pgm_hash);
            module = CompileSPV(*patch, instance.GetDevice());
        } else {
            module = CompileSPV(spv, instance.GetDevice());
        }
    };

    if (Shader::Gcn::ShaderGapContinue()) {
        std::optional<std::string> error;
        try {
            const Common::AssertThrowScope scope;
            compile();
        } catch (const std::exception& e) {
            error = e.what();
        } catch (...) {
            error = "unknown exception";
        }
        SaveSuspectShader(info, code);
        if (error) {
            if (failed_shaders.insert(info.pgm_hash).second) {
                LOG_ERROR(Render_Vulkan,
                          "ShaderGap: shader {:#x} stage {} translation aborted: {}",
                          info.pgm_hash, info.hw_stage, *error);
                SaveGapShader(code, GetShaderName(info.hw_stage, info.pgm_hash));
                Common::Log::Flush();
            }
            return vk::ShaderModule{};
        }
    } else {
        compile();
        SaveSuspectShader(info, code);
    }
    DumpShader(spv, info.pgm_hash, info.hw_stage, perm_idx, "spv");
    if (PipeStats::Enabled()) {
        LOG_WARNING(Render_Vulkan, "DBG spv {} {:#x} perm={} words={} xxh3={:#x}", info.hw_stage,
                    info.pgm_hash, perm_idx, spv.size(),
                    XXH3_64bits(spv.data(), spv.size() * sizeof(u32)));
    }

    static const bool dbg_capture = std::getenv("SHADPS4_RT_DUMP_DIR") != nullptr;
    if (dbg_capture) {
        dbg_spv[reinterpret_cast<u64>(static_cast<VkShaderModule>(module))] = spv;
    }
    if (!info.translation_failed) {
        RegisterShaderBinary(std::move(spv), info.pgm_hash, perm_idx);
    }

    const auto name = GetShaderName(info.hw_stage, info.pgm_hash, perm_idx);
    Vulkan::SetObjectName(instance.GetDevice(), module, name);
    if (EmulatorSettings.IsShaderCollect()) {
        DebugState.CollectShader(name, info.sw_stage, module, spv, code,
                                 patch ? *patch : std::span<const u32>{}, is_patched);
    }
    PipeStats::Get().translate_ns += static_cast<u64>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - translate_start)
            .count());
    return module;
}

PipelineCache::Result PipelineCache::GetProgram(HwStage hw_stage, SwStage sw_stage,
                                                const Shader::ShaderParams& params,
                                                Shader::Backend::Bindings& binding) {
    auto runtime_info = BuildRuntimeInfo(hw_stage, sw_stage);
    auto [it_pgm, new_program] = program_cache.try_emplace(params.hash);
    const auto failed = std::make_tuple(static_cast<const Shader::Info*>(nullptr),
                                        vk::ShaderModule{}, u64{0});
    if (!new_program && it_pgm.value()->modules.empty() && failed_shaders.contains(params.hash)) {
        return failed;
    }
    if (new_program) {
        it_pgm.value() = std::make_unique<Program>(hw_stage, sw_stage, params);
        auto& program = it_pgm.value();
        auto start = binding;
        const auto module = CompileModule(program->info, runtime_info, params.code, 0, binding);
        if (!module) {
            return failed;
        }
        auto spec = Shader::StageSpecialization(program->info, runtime_info, profile, start);
        const auto perm_hash = HashCombine(params.hash, 0);

        RegisterShaderMeta(program->info, spec.fetch_shader_data, spec, perm_hash, 0);
        program->AddPermut(module, std::move(spec));
        if (auto& fetch = program->modules[0].spec.fetch_shader_data; !fetch.Empty()) {
            fetch_shader = &fetch;
        }
        return std::make_tuple(&program->info, module, perm_hash);
    }

    auto& program = it_pgm.value();
    auto& info = program->info;
    info.pgm_base = params.Base(); // Needs to be actualized for inline cbuffer address fixup
    info.user_data = params.user_data;
    InitializeDescriptorReader(info);
    info.RefreshFlatBuf();
    auto spec = Shader::StageSpecialization(info, runtime_info, profile, binding);

    size_t perm_idx = program->modules.size();
    u64 perm_hash = HashCombine(params.hash, perm_idx);

    vk::ShaderModule module{};

    const auto it = std::ranges::find(program->modules, spec, &Program::Module::spec);
    if (it == program->modules.end()) {
        if (failed_shaders.contains(params.hash)) {
            return failed;
        }
        auto new_info = Shader::Info(hw_stage, sw_stage, params);
        module = CompileModule(new_info, runtime_info, params.code, perm_idx, binding);
        if (!module) {
            return failed;
        }
        info.translation_failed = info.translation_failed || new_info.translation_failed;
        if (std::getenv("SHADPS4_RT_DUMP_DIR")) {
            const auto signature = [](const Shader::Info& i) {
                std::string text = fmt::format("buffers={} images=[", i.buffers.size());
                for (const auto& image : i.images) {
                    text += fmt::format(" {}/{}/{}", image.NumBindings(i), image.descriptor_count,
                                        image.descriptor_expected_type);
                }
                return text + fmt::format(" ] samplers={}", i.samplers.size());
            };
            const auto program_signature = signature(info);
            const auto permutation_signature = signature(new_info);
            if (program_signature != permutation_signature) {
                LOG_WARNING(Render_Vulkan,
                            "DBG permutation resource mismatch: shader={:#x} perm={} "
                            "program_info: {} permutation_info: {}",
                            params.hash, perm_idx, program_signature, permutation_signature);
            }
        }

        RegisterShaderMeta(info, spec.fetch_shader_data, spec, perm_hash, perm_idx);
        program->AddPermut(module, std::move(spec));
    } else {
        info.AddBindings(binding);
        module = it->module;
        perm_idx = std::distance(program->modules.begin(), it);
        perm_hash = HashCombine(params.hash, perm_idx);
    }
    if (auto& fetch = program->modules[perm_idx].spec.fetch_shader_data; !fetch.Empty()) {
        fetch_shader = &fetch;
    }
    return std::make_tuple(&program->info, module, perm_hash);
}

std::optional<vk::ShaderModule> PipelineCache::ReplaceShader(vk::ShaderModule module,
                                                             std::span<const u32> spv_code) {
    std::optional<vk::ShaderModule> new_module{};
    if (compiler) {
        compiler->WaitIdle();
        ProcessFinishedPipelines();
    }
    for (const auto& [_, program] : program_cache) {
        for (auto& m : program->modules) {
            if (m.module == module) {
                const auto& d = instance.GetDevice();
                d.destroyShaderModule(m.module);
                m.module = CompileSPV(spv_code, d);
                new_module = m.module;
            }
        }
    }
    if (module_related_pipelines.contains(module)) {
        auto& pipeline_keys = module_related_pipelines[module];
        for (auto& key : pipeline_keys) {
            if (std::holds_alternative<GraphicsPipelineKey>(key)) {
                auto& graphics_key = std::get<GraphicsPipelineKey>(key);
                graphics_pipelines.erase(graphics_key);
            } else if (std::holds_alternative<ComputePipelineKey>(key)) {
                auto& compute_key = std::get<ComputePipelineKey>(key);
                compute_pipelines.erase(compute_key);
            }
        }
    }
    return new_module;
}

std::string PipelineCache::GetShaderName(Shader::HwStage stage, u64 hash,
                                         std::optional<size_t> perm) {
    if (perm) {
        return fmt::format("{}_{:#018x}_{}", stage, hash, *perm);
    }
    return fmt::format("{}_{:#018x}", stage, hash);
}

void PipelineCache::DumpShader(std::span<const u32> code, u64 hash, Shader::HwStage stage,
                               size_t perm_idx, std::string_view ext) {
    if (!EmulatorSettings.IsDumpShaders()) {
        return;
    }

    using namespace Common::FS;
    const auto dump_dir = GetUserPath(PathType::ShaderDir) / "dumps";
    if (!std::filesystem::exists(dump_dir)) {
        std::filesystem::create_directories(dump_dir);
    }
    const auto filename = fmt::format("{}.{}", GetShaderName(stage, hash, perm_idx), ext);
    const auto file = IOFile{dump_dir / filename, FileAccessMode::Create};
    file.WriteSpan(code);
}

std::optional<std::vector<u32>> PipelineCache::GetShaderPatch(u64 hash, Shader::HwStage stage,
                                                              size_t perm_idx,
                                                              std::string_view ext) {

    using namespace Common::FS;
    const auto patch_dir = GetUserPath(PathType::ShaderDir) / "patch";
    if (!std::filesystem::exists(patch_dir)) {
        std::filesystem::create_directories(patch_dir);
    }
    const auto filename = fmt::format("{}.{}", GetShaderName(stage, hash, perm_idx), ext);
    const auto filepath = patch_dir / filename;
    if (!std::filesystem::exists(filepath)) {
        return {};
    }
    const auto file = IOFile{patch_dir / filename, FileAccessMode::Read};
    std::vector<u32> code(file.GetSize() / sizeof(u32));
    file.Read(code);
    return code;
}
} // namespace Vulkan
