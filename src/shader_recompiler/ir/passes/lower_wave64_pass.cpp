// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/logging/classes.h"
#include "shader_recompiler/info.h"
#include "shader_recompiler/ir/basic_block.h"
#include "shader_recompiler/ir/breadth_first_search.h"
#include "shader_recompiler/ir/ir_emitter.h"
#include "shader_recompiler/ir/passes/ir_passes.h"
#include "shader_recompiler/ir/program.h"
#include "shader_recompiler/profile.h"

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <utility>
#include <vector>

namespace Shader::Optimization {

static bool IsDivergentCondition(const IR::U1& condition) {
    if (condition.IsImmediate()) {
        return false;
    }
    const IR::Inst* const condition_inst = condition.Inst();
    return IR::BreadthFirstSearch(condition_inst,
                                  [](const IR::Inst* inst) -> std::optional<bool> {
                                      switch (inst->GetOpcode()) {
                                      case IR::Opcode::LaneId:
                                          return true;
                                      case IR::Opcode::GetAttributeU32:
                                          if (inst->Arg(0).Attribute() ==
                                              IR::Attribute::LocalInvocationId) {
                                              return true;
                                          }
                                          break;
                                      default:
                                          break;
                                      }
                                      return std::nullopt;
                                  })
        .value_or(false);
}

std::vector<IR::Block*> FindUniformBlocks(const IR::Program& program) {
    using Type = IR::AbstractSyntaxNode::Type;

    struct ConditionalScope {
        const IR::Block* merge;
        bool divergent;
    };

    std::vector<IR::Block*> blocks;
    std::vector<ConditionalScope> conditionals;
    std::vector<const IR::Block*> loops;
    u32 divergence_depth{};
    for (const IR::AbstractSyntaxNode& node : program.syntax_list) {
        switch (node.type) {
        case Type::If: {
            const bool divergent = IsDivergentCondition(node.data.if_node.cond);
            conditionals.push_back({node.data.if_node.merge, divergent});
            divergence_depth += static_cast<u32>(divergent);
            break;
        }
        case Type::EndIf:
            ASSERT(!conditionals.empty() && conditionals.back().merge == node.data.end_if.merge);
            divergence_depth -= static_cast<u32>(conditionals.back().divergent);
            conditionals.pop_back();
            break;
        case Type::Loop:
            loops.push_back(node.data.loop.merge);
            break;
        case Type::Repeat:
            if (loops.empty() || loops.back() != node.data.repeat.merge) {
                return {};
            }
            loops.pop_back();
            break;
        case Type::Block:
            if (divergence_depth == 0 && loops.empty()) {
                blocks.push_back(node.data.block);
            }
            break;
        default:
            break;
        }
    }
    if (!conditionals.empty() || !loops.empty()) {
        return {};
    }
    return blocks;
}

static IR::Inst* FindBallotForMaskedBitCount(const IR::Inst& mbcnt) {
    IR::Value value = mbcnt.Arg(0);
    if (value.IsImmediate()) {
        return nullptr;
    }
    IR::Inst* inst = value.Inst();
    if (inst->GetOpcode() != IR::Opcode::CompositeExtractU32x2 || inst->Arg(0).IsImmediate()) {
        return nullptr;
    }
    inst = inst->Arg(0).Inst();
    if (inst->GetOpcode() != IR::Opcode::UnpackUint2x32 || inst->Arg(0).IsImmediate()) {
        return nullptr;
    }
    inst = inst->Arg(0).Inst();
    return inst->GetOpcode() == IR::Opcode::Ballot ? inst : nullptr;
}

void LowerWave64BallotPass(IR::Program& program, const RuntimeInfo& runtime_info,
                           const Profile& profile) {
    if (program.info.hw_stage != HwStage::Compute || profile.subgroup_size == 64) {
        return;
    }

    const auto [size_x, size_y, size_z] = runtime_info.hw.cs.workgroup_size;
    const u32 num_threads = size_x * size_y * size_z;
    if (num_threads <= 32) {
        return;
    }

    std::vector<IR::Inst*> worklist;
    const auto uniform_blocks = FindUniformBlocks(program);
    for (IR::Block* block : program.blocks) {
        const bool is_uniform = std::ranges::contains(uniform_blocks, block);
        const auto push_worklist = [&](IR::Inst& inst) {
            if (is_uniform) {
                worklist.push_back(&inst);
            } else {
                LOG_WARNING(Render_Recompiler,
                            "{} instruction in non uniform control flow: shader {:#x} stage {}",
                            inst.GetOpcode(), program.info.pgm_hash, program.info.hw_stage);
                program.info.MarkSuspect(
                    fmt::format("{} in non uniform control flow", inst.GetOpcode()));
            }
        };
        for (IR::Inst& inst : block->Instructions()) {
            if (IsLockstepExchange(inst)) {
                continue;
            }
            if (inst.GetOpcode() == IR::Opcode::ReadLane && inst.Arg(1).IsImmediate()) {
                push_worklist(inst);
            } else if (inst.GetOpcode() == IR::Opcode::Ballot) {
                const auto is_unpack = [](const IR::Use& use) {
                    return use.user->GetOpcode() == IR::Opcode::UnpackUint2x32;
                };
                if (NeedsWave64Mask(inst)) {
                    push_worklist(inst);
                } else if (std::ranges::any_of(inst.Uses(), is_unpack)) {
                    LOG_WARNING(Render_Recompiler,
                                "Ballot kept per subgroup, mask is also used per lane: shader {:#x}",
                                program.info.pgm_hash);
                    program.info.MarkSuspect("Ballot mask mixes wave and lane use");
                }
            } else if (inst.GetOpcode() == IR::Opcode::MaskedBitCount32) {
                IR::Inst* const ballot = FindBallotForMaskedBitCount(inst);
                if (ballot == nullptr ||
                    std::ranges::contains(uniform_blocks, ballot->GetParent())) {
                    worklist.push_back(&inst);
                }
            }
        }
    }
    if (worklist.empty()) {
        return;
    }

    const u32 scratch_size =
        (Common::AlignUp(num_threads, 64) / profile.subgroup_size) * sizeof(u32);
    Info::SharedMemorySegment& shared_scratch_segment = program.info.shared_scratch_segment;

    for (IR::Inst* inst : worklist) {
        LOG_INFO(Render_Recompiler, "Lowering {} instruction for wave64", inst->GetOpcode());
        IR::IREmitter ir{*inst->GetParent(), IR::Block::InstructionList::s_iterator_to(*inst)};
        const IR::U32 invocation_index = ir.GetAttributeU32(IR::Attribute::LocalInvocationIndex);
        const IR::U32 subgroup_id = ir.SubgroupId();
        if (inst->GetOpcode() == IR::Opcode::Ballot) {
            const IR::U32 mask_low =
                IR::U32{ir.CompositeExtract(ir.UnpackUint2x32(ir.Ballot(IR::U1{inst->Arg(0)})), 0)};
            const IR::U32 offset = ir.ShiftLeftLogical(subgroup_id, ir.Imm32(2u));
            ir.WriteSharedU32Scratch(mask_low, offset);
            ir.Barrier();
            const IR::U32 wave_base = ir.BitwiseAnd(offset, ir.Imm32(~7u));
            const IR::U64 mask{ir.PackUint2x32(ir.CompositeConstruct(
                ir.LoadSharedU32Scratch(wave_base),
                ir.LoadSharedU32Scratch(ir.BitwiseOr(wave_base, ir.Imm32(4u)))))};
            ir.Barrier();
            inst->ReplaceUsesWithAndRemove(mask);
            shared_scratch_segment.SetMinSize(scratch_size);
        } else if (inst->GetOpcode() == IR::Opcode::ReadLane) {
            const IR::U32 lane32 = ir.BitwiseAnd(IR::U32{inst->Arg(1)}, ir.Imm32(31));
            const IR::U32 half = ir.ShiftRightLogical(IR::U32{inst->Arg(1)}, ir.Imm32(5u));
            const IR::U32 offset = ir.ShiftLeftLogical(subgroup_id, ir.Imm32(2u));
            ir.WriteSharedU32Scratch(ir.ReadLane(IR::U32{inst->Arg(0)}, lane32), offset);
            ir.Barrier();
            const IR::U32 value = ir.LoadSharedU32Scratch(ir.IAdd(
                ir.BitwiseAnd(offset, ir.Imm32(~7u)), ir.ShiftLeftLogical(half, ir.Imm32(2u))));
            ir.Barrier();
            inst->ReplaceUsesWithAndRemove(value);
            shared_scratch_segment.SetMinSize(scratch_size);
        } else if (inst->GetOpcode() == IR::Opcode::MaskedBitCount32) {
            const IR::U32 subgroup_invocation_id = ir.BitwiseAnd(invocation_index, ir.Imm32(63));
            const IR::U64 mask = ir.ISub(
                ir.ShiftLeftLogical(ir.Imm64(u64{1}), subgroup_invocation_id), ir.Imm64(u64{1}));
            const IR::U32 thread_mask{
                ir.CompositeExtract(ir.UnpackUint2x32(mask), inst->Arg(2).U1() ? 1u : 0u)};
            const IR::U32 masked_value{
                ir.BitCount(ir.BitwiseAnd(IR::U32{inst->Arg(0)}, thread_mask))};
            inst->ReplaceUsesWithAndRemove(ir.IAdd(masked_value, IR::U32{inst->Arg(1)}));
        } else if (inst->GetOpcode() == IR::Opcode::WaveId) {
            u32 subgroup_size = profile.subgroup_size;
            ASSERT(subgroup_size < 64);
            ASSERT(std::popcount(subgroup_size) == 1);
            const u32 scale = 64 / subgroup_size;
            const u32 shift = std::countr_zero(scale);
            const IR::U32 scaled_wave_id = ir.ShiftRightLogical(subgroup_id, ir.Imm32(shift));
            inst->ReplaceUsesWithAndRemove(scaled_wave_id);
        }
    }
}

bool WaveReduceEnabled() {
    static const bool enabled = [] {
        const char* env = std::getenv("SHADPS4_WAVE_REDUCE");
        const bool on = !(env && std::strcmp(env, "0") == 0);
        LOG_WARNING(Render_Recompiler,
                    "WaveReduce: {} (wave64 OR-reduction ds_swizzle+readlane31/63 -> subgroup "
                    "OR over active lanes; SHADPS4_WAVE_REDUCE=0 restores the old translation)",
                    on ? "on" : "off");
        return on;
    }();
    return enabled;
}

static std::atomic<u64> wave_reduce_total{0};
static std::atomic<u64> wave_reduce_shaders{0};

static IR::Inst* MatchOp(const IR::Value& value, IR::Opcode opcode) {
    IR::Inst* const inst = value.TryInst();
    return inst != nullptr && inst->GetOpcode() == opcode ? inst : nullptr;
}

static bool IsImm(const IR::Value& value, u32 imm) {
    return value.IsImmediate() && value.Type() == IR::Type::U32 && value.U32() == imm;
}

static std::optional<IR::Value> MatchSwizzleOrStep(const IR::Value& value, u32 xor_mask) {
    IR::Inst* const or_inst = MatchOp(value, IR::Opcode::BitwiseOr32);
    if (or_inst == nullptr) {
        return std::nullopt;
    }
    for (u32 side = 0; side < 2; ++side) {
        const IR::Value base = or_inst->Arg(side);
        IR::Inst* const shuffle = MatchOp(or_inst->Arg(side ^ 1), IR::Opcode::ShuffleXor);
        if (shuffle == nullptr || !IsImm(shuffle->Arg(1), xor_mask)) {
            continue;
        }
        const IR::Value src = shuffle->Arg(0);
        if (src.IsImmediate() || base.IsImmediate() || src.Inst() != base.Inst()) {
            continue;
        }
        return base;
    }
    return std::nullopt;
}

static std::optional<IR::Value> MatchDppOrStep(const IR::Value& value, u32 dpp_ctrl) {
    IR::Inst* const or_inst = MatchOp(value, IR::Opcode::BitwiseOr32);
    if (or_inst == nullptr) {
        return std::nullopt;
    }
    for (u32 side = 0; side < 2; ++side) {
        const IR::Value base = or_inst->Arg(side);
        IR::Inst* const shuffle = MatchOp(or_inst->Arg(side ^ 1), IR::Opcode::DppShuffle);
        if (shuffle == nullptr || !IsImm(shuffle->Arg(1), dpp_ctrl)) {
            continue;
        }
        const IR::Value src = shuffle->Arg(0);
        const IR::Value exec = shuffle->Arg(2);
        if (src.IsImmediate() || base.IsImmediate() || src.Inst() != base.Inst() ||
            !exec.IsImmediate() || !exec.U1()) {
            continue;
        }
        return base;
    }
    return std::nullopt;
}

static std::optional<IR::Value> MatchRowOrReduction(IR::Value current) {
    const auto across_rows = MatchSwizzleOrStep(current, 16u);
    if (!across_rows) {
        return std::nullopt;
    }
    current = *across_rows;
    for (const u32 ctrl : {0x118u, 0x114u, 0x112u, 0x111u}) {
        const auto step = MatchDppOrStep(current, ctrl);
        if (!step) {
            return std::nullopt;
        }
        current = *step;
    }
    return current;
}

static std::optional<IR::Value> MatchWaveOrReduction(IR::Inst& inst) {
    if (inst.GetOpcode() != IR::Opcode::BitwiseOr32) {
        return std::nullopt;
    }
    IR::Inst* const lhs = MatchOp(inst.Arg(0), IR::Opcode::ReadLane);
    IR::Inst* const rhs = MatchOp(inst.Arg(1), IR::Opcode::ReadLane);
    if (lhs == nullptr || rhs == nullptr) {
        return std::nullopt;
    }
    const bool lanes_ok = (IsImm(lhs->Arg(1), 31) && IsImm(rhs->Arg(1), 63)) ||
                          (IsImm(lhs->Arg(1), 63) && IsImm(rhs->Arg(1), 31));
    if (!lanes_ok || lhs->Arg(0).IsImmediate() || rhs->Arg(0).IsImmediate() ||
        lhs->Arg(0).Inst() != rhs->Arg(0).Inst()) {
        return std::nullopt;
    }
    IR::Value current = lhs->Arg(0);
    if (const auto row_reduction = MatchRowOrReduction(current)) {
        return row_reduction;
    }
    for (const u32 mask : {1u, 2u, 4u, 8u, 16u}) {
        const auto step = MatchSwizzleOrStep(current, mask);
        if (!step) {
            return std::nullopt;
        }
        current = *step;
    }
    return current;
}

void WaveReducePass(IR::Program& program) {
    if (!WaveReduceEnabled()) {
        return;
    }
    std::vector<std::pair<IR::Inst*, IR::Value>> matches;
    for (IR::Block* const block : program.blocks) {
        for (IR::Inst& inst : block->Instructions()) {
            if (const auto base = MatchWaveOrReduction(inst)) {
                matches.emplace_back(&inst, *base);
            }
        }
    }
    const u32 replaced = static_cast<u32>(matches.size());
    for (auto& [inst, base] : matches) {
        IR::IREmitter ir{*inst->GetParent(), IR::Block::InstructionList::s_iterator_to(*inst)};
        inst->ReplaceUsesWithAndRemove(ir.SubgroupOr(IR::U32{base}));
    }
    if (replaced != 0) {
        DeadCodeEliminationPass(program);
        const u64 total = wave_reduce_total.fetch_add(replaced) + replaced;
        const u64 shaders = wave_reduce_shaders.fetch_add(1) + 1;
        LOG_WARNING(Render_Recompiler,
                    "WaveReduce: shader {:#x} stage {} replaced {} wave OR-reduction(s) "
                    "(total {} in {} shaders)",
                    program.info.pgm_hash, program.info.hw_stage, replaced, total, shaders);
    }
}

} // namespace Shader::Optimization
