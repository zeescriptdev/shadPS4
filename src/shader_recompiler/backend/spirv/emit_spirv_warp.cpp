// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "shader_recompiler/backend/spirv/emit_spirv_instructions.h"
#include "shader_recompiler/backend/spirv/spirv_emit_context.h"

namespace Shader::Backend::SPIRV {

Id SubgroupScope(EmitContext& ctx) {
    return ctx.ConstU32(static_cast<u32>(spv::Scope::Subgroup));
}

Id EmitWaveId(EmitContext& ctx) {
    ASSERT_MSG(ctx.profile.subgroup_size == 64, "Unpatched WaveId for subgroup size {}",
               ctx.profile.subgroup_size);
    return ctx.OpLoad(ctx.U32[1], ctx.subgroup_id);
}

Id EmitSubgroupId(EmitContext& ctx) {
    return ctx.OpLoad(ctx.U32[1], ctx.subgroup_id);
}

Id EmitLaneId(EmitContext& ctx) {
    return ctx.OpLoad(ctx.U32[1], ctx.subgroup_local_invocation_id);
}

Id EmitQuadBroadcast(EmitContext& ctx, Id value, Id index) {
    return ctx.OpGroupNonUniformQuadBroadcast(ctx.U32[1], SubgroupScope(ctx), value, index);
}

Id EmitReadFirstLane(EmitContext& ctx, Id value) {
    return ctx.OpGroupNonUniformBroadcastFirst(ctx.U32[1], SubgroupScope(ctx), value);
}

Id EmitSubgroupOr(EmitContext& ctx, Id value) {
    ctx.AddCapability(spv::Capability::GroupNonUniform);
    ctx.AddCapability(spv::Capability::GroupNonUniformArithmetic);
    return ctx.OpGroupNonUniformBitwiseOr(ctx.U32[1], SubgroupScope(ctx), spv::GroupOperation::Reduce,
                                          value);
}

struct DppLane {
    Id lane;
    Id valid;
};

static DppLane ResolveDppLane(EmitContext& ctx, u32 dpp_ctrl, Id exec) {
    const Id lane{ctx.OpLoad(ctx.U32[1], ctx.subgroup_local_invocation_id)};
    const Id in_row{ctx.OpBitwiseAnd(ctx.U32[1], lane, ctx.ConstU32(15u))};
    const u32 amount = dpp_ctrl & 0xFu;
    Id source{lane};
    Id valid{ctx.true_value};
    if (dpp_ctrl < 0x100u) {
        const Id in_quad{ctx.OpBitwiseAnd(ctx.U32[1], lane, ctx.ConstU32(3u))};
        const Id shift{ctx.OpShiftLeftLogical(ctx.U32[1], in_quad, ctx.ConstU32(1u))};
        const Id select{ctx.OpBitFieldUExtract(ctx.U32[1], ctx.ConstU32(dpp_ctrl & 0xFFu), shift,
                                               ctx.ConstU32(2u))};
        const Id quad_base{ctx.OpBitwiseAnd(ctx.U32[1], lane, ctx.ConstU32(~3u))};
        source = ctx.OpBitwiseOr(ctx.U32[1], quad_base, select);
    } else if (dpp_ctrl > 0x100u && dpp_ctrl < 0x110u) {
        valid = ctx.OpULessThan(ctx.U1[1], in_row, ctx.ConstU32(16u - amount));
        source = ctx.OpSelect(ctx.U32[1], valid,
                              ctx.OpIAdd(ctx.U32[1], lane, ctx.ConstU32(amount)), lane);
    } else if (dpp_ctrl > 0x110u && dpp_ctrl < 0x120u) {
        valid = ctx.OpUGreaterThanEqual(ctx.U1[1], in_row, ctx.ConstU32(amount));
        source = ctx.OpSelect(ctx.U32[1], valid,
                              ctx.OpISub(ctx.U32[1], lane, ctx.ConstU32(amount)), lane);
    } else if (dpp_ctrl > 0x120u && dpp_ctrl < 0x130u) {
        const Id rotated{ctx.OpBitwiseAnd(
            ctx.U32[1], ctx.OpIAdd(ctx.U32[1], in_row, ctx.ConstU32(16u - amount)),
            ctx.ConstU32(15u))};
        const Id row_base{ctx.OpBitwiseAnd(ctx.U32[1], lane, ctx.ConstU32(~15u))};
        source = ctx.OpBitwiseOr(ctx.U32[1], row_base, rotated);
    } else if (dpp_ctrl == 0x140u) {
        source = ctx.OpBitwiseXor(ctx.U32[1], lane, ctx.ConstU32(15u));
    } else if (dpp_ctrl == 0x141u) {
        source = ctx.OpBitwiseXor(ctx.U32[1], lane, ctx.ConstU32(7u));
    } else {
        UNREACHABLE_MSG("Unsupported dpp_ctrl {:#x}", dpp_ctrl);
    }
    if (ctx.hw_stage != HwStage::Fragment) {
        const Id ballot{ctx.OpGroupNonUniformBallot(ctx.U32[4], SubgroupScope(ctx), exec)};
        const Id word{ctx.OpVectorExtractDynamic(
            ctx.U32[1], ballot, ctx.OpShiftRightLogical(ctx.U32[1], source, ctx.ConstU32(5u)))};
        const Id bit{ctx.OpBitFieldUExtract(
            ctx.U32[1], word, ctx.OpBitwiseAnd(ctx.U32[1], source, ctx.ConstU32(31u)),
            ctx.ConstU32(1u))};
        valid = ctx.OpLogicalAnd(ctx.U1[1], valid,
                                 ctx.OpINotEqual(ctx.U1[1], bit, ctx.u32_zero_value));
    }
    return {source, valid};
}

Id EmitDppShuffle(EmitContext& ctx, Id value, u32 dpp_ctrl, Id exec) {
    const auto [lane, valid] = ResolveDppLane(ctx, dpp_ctrl, exec);
    const Id shuffled{
        ctx.OpGroupNonUniformShuffle(ctx.U32[1], SubgroupScope(ctx), value, lane)};
    return ctx.OpSelect(ctx.U32[1], valid, shuffled, ctx.u32_zero_value);
}

Id EmitDppLaneValid(EmitContext& ctx, u32 dpp_ctrl, Id exec) {
    return ResolveDppLane(ctx, dpp_ctrl, exec).valid;
}

Id EmitShuffle(EmitContext& ctx, Id value, Id index) {
    return ctx.OpGroupNonUniformShuffle(ctx.U32[1], SubgroupScope(ctx), value, index);
}

Id EmitShuffleXor(EmitContext& ctx, Id value, Id mask) {
    return ctx.OpGroupNonUniformShuffleXor(ctx.U32[1], SubgroupScope(ctx), value, mask);
}

Id EmitReadLane(EmitContext& ctx, Id value, Id lane) {
    return ctx.OpGroupNonUniformBroadcast(ctx.U32[1], SubgroupScope(ctx), value, lane);
}

Id EmitWriteLane(EmitContext& ctx, Id value, Id write_value, u32 lane) {
    return ctx.u32_zero_value;
}

Id EmitBallot(EmitContext& ctx, Id bit) {
    const Id ballot{ctx.OpGroupNonUniformBallot(ctx.U32[4], SubgroupScope(ctx), bit)};
    return ctx.OpBitcast(ctx.U64, ctx.OpVectorShuffle(ctx.U32[2], ballot, ballot, 0, 1));
}

Id EmitBallotFindLsb(EmitContext& ctx, Id mask) {
    const Id value{ctx.OpCompositeConstruct(ctx.U32[4], ctx.OpBitcast(ctx.U32[2], mask),
                                            ctx.u32_zero_value, ctx.u32_zero_value)};
    return ctx.OpGroupNonUniformBallotFindLSB(ctx.U32[1], SubgroupScope(ctx), value);
}

Id EmitInverseBallot(EmitContext& ctx, Id mask) {
    const Id value{ctx.OpCompositeConstruct(ctx.U32[4], ctx.OpBitcast(ctx.U32[2], mask),
                                            ctx.u32_zero_value, ctx.u32_zero_value)};
    return ctx.OpGroupNonUniformInverseBallot(ctx.U1[1], SubgroupScope(ctx), value);
}

Id EmitGroupAny(EmitContext& ctx, Id bit) {
    return ctx.OpGroupNonUniformAny(ctx.U1[1], SubgroupScope(ctx), bit);
}

} // namespace Shader::Backend::SPIRV
