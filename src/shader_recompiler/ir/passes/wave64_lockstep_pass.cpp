// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "common/alignment.h"
#include "common/logging/log.h"
#include "shader_recompiler/info.h"
#include "shader_recompiler/ir/basic_block.h"
#include "shader_recompiler/ir/ir_emitter.h"
#include "shader_recompiler/ir/passes/ir_passes.h"
#include "shader_recompiler/ir/post_order.h"
#include "shader_recompiler/ir/program.h"
#include "shader_recompiler/profile.h"
#include "shader_recompiler/recompiler.h"

namespace Shader::Optimization {

namespace {

using Node = IR::AbstractSyntaxNode;
using NodeType = IR::AbstractSyntaxNode::Type;

constexpr u32 LockstepFlag = 0x4C4B5354u;
constexpr u32 PendingFlag = 0x50454E44u;

struct Item {
    NodeType type{};
    size_t first{};
    size_t last{};
    std::vector<Item> children;
    bool flatten{};
};

struct WaveUse {
    bool data{};
    bool subgroup{};
};

bool IsMaskOperation(const IR::Inst& inst) {
    switch (inst.GetOpcode()) {
    case IR::Opcode::BitwiseAnd64:
    case IR::Opcode::BitwiseOr64:
    case IR::Opcode::BitwiseXor64:
    case IR::Opcode::BitwiseNot64:
    case IR::Opcode::SelectU64:
        return true;
    case IR::Opcode::Phi:
        return inst.Flags<IR::Type>() == IR::Type::U64;
    default:
        return false;
    }
}

bool IsMaskComparison(const IR::Inst& inst) {
    return inst.GetOpcode() == IR::Opcode::IEqual64 || inst.GetOpcode() == IR::Opcode::INotEqual64;
}

WaveUse ClassifyBallot(IR::Inst& ballot) {
    WaveUse result{};
    std::unordered_set<const IR::Inst*> visited{&ballot};
    std::vector<IR::Inst*> stack{&ballot};
    const auto visit = [&](IR::Inst* inst) {
        if (visited.insert(inst).second) {
            stack.push_back(inst);
        }
    };
    while (!stack.empty()) {
        IR::Inst* const inst = stack.back();
        stack.pop_back();
        if (inst->GetOpcode() != IR::Opcode::Ballot) {
            for (size_t i = 0; i < inst->NumArgs(); ++i) {
                IR::Inst* const arg = inst->Arg(i).TryInst();
                if (arg != nullptr &&
                    (arg->GetOpcode() == IR::Opcode::Ballot || IsMaskOperation(*arg))) {
                    visit(arg);
                }
            }
        }
        if (IsMaskComparison(*inst)) {
            result.subgroup |= !inst->Arg(0).IsImmediate() && !inst->Arg(1).IsImmediate();
            continue;
        }
        for (const IR::Use& use : inst->Uses()) {
            const IR::Opcode op = use.user->GetOpcode();
            if (op == IR::Opcode::UnpackUint2x32 || op == IR::Opcode::BitCount64) {
                result.data = true;
            } else if (op == IR::Opcode::BallotFindLsb || op == IR::Opcode::InverseBallot) {
                result.subgroup = true;
            } else if (IsMaskOperation(*use.user) || IsMaskComparison(*use.user)) {
                visit(use.user);
            }
        }
    }
    return result;
}

bool NeedsWaveExchange(IR::Inst& inst) {
    if (inst.GetOpcode() == IR::Opcode::ReadLane) {
        return inst.Arg(1).IsImmediate();
    }
    return inst.GetOpcode() == IR::Opcode::Ballot && NeedsWave64Mask(inst);
}

struct SharedAccess {
    bool read{};
    bool write{};
    bool buffer_read{};
    bool buffer_write{};
};

SharedAccess GetSharedAccess(const IR::Inst& inst) {
    const IR::Opcode op = inst.GetOpcode();
    if (op == IR::Opcode::LoadSharedU16 || op == IR::Opcode::LoadSharedU32 ||
        op == IR::Opcode::LoadSharedU64) {
        return {.read = true};
    }
    if (op == IR::Opcode::WriteSharedU16 || op == IR::Opcode::WriteSharedU32 ||
        op == IR::Opcode::WriteSharedU64 ||
        (op >= IR::Opcode::SharedAtomicIAdd32 && op <= IR::Opcode::SharedAtomicCmpSwap64 &&
         !inst.Flags<bool>())) {
        return {.write = true};
    }
    if (op >= IR::Opcode::LoadBufferU8 && op <= IR::Opcode::LoadBufferFormatF32) {
        return {.buffer_read = true};
    }
    if (op >= IR::Opcode::StoreBufferU8 && op <= IR::Opcode::StoreBufferFormatF32) {
        return {.buffer_write = true};
    }
    if (op >= IR::Opcode::BufferAtomicIAdd32 && op <= IR::Opcode::BufferAtomicFCmpSwap32) {
        return {.buffer_write = true};
    }
    return {};
}

class LockstepPass {
    struct ScalarValue {
        IR::VirtualReg reg;
        IR::Inst* value;
    };

    struct LoopScalars {
        const IR::Block* continue_block{};
        std::unordered_set<const IR::Block*> blocks;
        std::vector<ScalarValue> values;
        bool has_break{};
    };

public:
    explicit LockstepPass(IR::Program& program_, Pools& pools_, u32 num_threads_)
        : program{program_}, pools{pools_}, nodes{program_.syntax_list}, num_threads{num_threads_} {
    }

    bool Run(const std::vector<IR::Block*>& uniform_blocks) {
        size_t pos = 0;
        std::vector<Item> root;
        if (!Parse(pos, NodeType::Unreachable, root) || pos != nodes.size()) {
            return false;
        }
        CollectExchanges();
        bool any = false;
        for (Item& item : root) {
            if (Contains(item, [&](IR::Block* block) {
                    return !std::ranges::contains(uniform_blocks, block) && HasExchange(block);
                })) {
                any = true;
                MarkFlattened(item);
                if (!Supported(item) || (item.type == NodeType::Loop && &item == root.data())) {
                    return false;
                }
            }
        }
        if (!any) {
            return false;
        }

        LowerPhis();
        entry = nodes.front().data.block;
        cur = nullptr;
        EmitSequence(root);

        program.syntax_list = std::move(out);
        RebuildFlowGraph();
        FlagRemaining();
        SsaRepairPass(program);
        SsaRewritePass(program);
        return true;
    }

    u32 NumExchanges() const {
        return num_exchanges;
    }

    u32 NumBarriers() const {
        return num_barriers;
    }

    u32 NumLoops() const {
        return num_loops;
    }

private:
    bool Parse(size_t& pos, NodeType terminator, std::vector<Item>& items) {
        while (pos < nodes.size()) {
            const NodeType type = nodes[pos].type;
            if (type == NodeType::EndIf || type == NodeType::Repeat) {
                return type == terminator;
            }
            Item item{.type = type, .first = pos, .last = pos};
            ++pos;
            if (type == NodeType::If || type == NodeType::Loop) {
                const NodeType end = type == NodeType::If ? NodeType::EndIf : NodeType::Repeat;
                if (!Parse(pos, end, item.children) || pos >= nodes.size()) {
                    return false;
                }
                item.last = pos++;
            }
            items.push_back(std::move(item));
        }
        return terminator == NodeType::Unreachable;
    }

    template <typename Func>
    bool Contains(const Item& item, Func&& func) const {
        if (item.type == NodeType::Block) {
            return false;
        }
        for (size_t i = item.first; i <= item.last; ++i) {
            if (nodes[i].type == NodeType::Block && func(nodes[i].data.block)) {
                return true;
            }
        }
        return false;
    }

    void CollectExchanges() {
        for (IR::Block* const block : program.blocks) {
            for (IR::Inst& inst : block->Instructions()) {
                if (NeedsWaveExchange(inst)) {
                    exchanges.insert(&inst);
                }
            }
        }
    }

    bool IsWaveExchange(const IR::Inst& inst) const {
        return exchanges.contains(&inst);
    }

    bool HasExchange(IR::Block* block) const {
        return std::ranges::any_of(block->Instructions(),
                                   [this](const IR::Inst& inst) { return IsWaveExchange(inst); });
    }

    void FlagRemaining() {
        for (IR::Block* const block : program.blocks) {
            for (IR::Inst& inst : block->Instructions()) {
                if (inst.GetOpcode() == IR::Opcode::Ballot && IsWaveExchange(inst)) {
                    inst.SetFlags<u32>(PendingFlag);
                }
            }
        }
    }

    SharedAccess CollectAccess(const Item& item) const {
        SharedAccess access{};
        for (size_t i = item.first; i <= item.last; ++i) {
            if (nodes[i].type != NodeType::Block) {
                continue;
            }
            for (const IR::Inst& inst : nodes[i].data.block->Instructions()) {
                const SharedAccess found = GetSharedAccess(inst);
                access.read |= found.read;
                access.write |= found.write;
                access.buffer_read |= found.buffer_read;
                access.buffer_write |= found.buffer_write;
            }
        }
        return access;
    }

    void MarkFlattened(Item& item, bool in_loop = false) {
        if (item.type != NodeType::If && item.type != NodeType::Loop) {
            return;
        }
        if (Contains(item, [this](IR::Block* block) { return HasExchange(block); })) {
            item.flatten = true;
        } else if (in_loop && item.type == NodeType::If) {
            const SharedAccess access = CollectAccess(item);
            item.flatten = (access.read && access.write) ||
                           (access.buffer_read && access.buffer_write);
        }
        if (!item.flatten) {
            return;
        }
        if (item.type == NodeType::Loop) {
            flattened_merges.insert(nodes[item.last].data.repeat.merge);
        }
        for (Item& child : item.children) {
            MarkFlattened(child, in_loop || item.type == NodeType::Loop);
        }
        for (Item& child : item.children) {
            MarkBreakers(child);
        }
    }

    bool MarkBreakers(Item& item) {
        if (item.type == NodeType::Break) {
            return flattened_merges.contains(nodes[item.first].data.break_node.merge);
        }
        bool breaks = false;
        for (Item& child : item.children) {
            breaks |= MarkBreakers(child);
        }
        if (breaks && item.type == NodeType::If) {
            item.flatten = true;
        }
        return breaks;
    }

    bool Supported(const Item& item) const {
        if (item.type == NodeType::Return || item.type == NodeType::Unreachable) {
            return false;
        }
        return std::ranges::all_of(item.children,
                                   [this](const Item& child) { return Supported(child); });
    }

    IR::VirtualReg NewReg(IR::Type type) {
        return IR::VirtualReg{program.next_reg_index++, type};
    }

    static bool IsScalarTag(IR::RegTag tag) {
        return tag.type == IR::RegType::ScalarReg || tag.type == IR::RegType::VccLo ||
               tag.type == IR::RegType::VccHi || tag.type == IR::RegType::M0;
    }

    void CollectScalars() {
        for (size_t i = 0; i + 1 < nodes.size(); ++i) {
            if (nodes[i].type != NodeType::Block || nodes[i + 1].type != NodeType::Loop ||
                !flattened_merges.contains(nodes[i + 1].data.loop.merge)) {
                continue;
            }
            LoopScalars& loop = loop_scalars[nodes[i].data.block];
            loop.continue_block = nodes[i + 1].data.loop.continue_block;
            loop.blocks.insert(nodes[i].data.block);
            for (size_t j = i + 1; j < nodes.size(); ++j) {
                const Node& node = nodes[j];
                if (node.type == NodeType::Block) {
                    loop.blocks.insert(node.data.block);
                } else if (node.type == NodeType::Break &&
                           node.data.break_node.merge == nodes[i + 1].data.loop.merge) {
                    loop.has_break = true;
                } else if (node.type == NodeType::Repeat &&
                           node.data.repeat.merge == nodes[i + 1].data.loop.merge) {
                    break;
                }
            }
        }
    }

    void RegisterScalar(const IR::Block* block, const IR::Inst& phi, IR::VirtualReg reg) {
        const auto it = loop_scalars.find(block);
        if (it == loop_scalars.end() || !IsScalarTag(phi.GetRegTag()) ||
            reg.type != IR::Type::U32) {
            return;
        }
        for (size_t arg = 0; arg < phi.NumArgs(); ++arg) {
            if (phi.PhiBlock(arg) == it->second.continue_block && !phi.Arg(arg).IsImmediate()) {
                it->second.values.push_back({reg, phi.Arg(arg).Inst()});
            }
        }
    }

    void RedirectScalarUses() {
        for (auto& [header, loop] : loop_scalars) {
            if (loop.has_break) {
                continue;
            }
            for (const ScalarValue& scalar : loop.values) {
                if (!loop.blocks.contains(scalar.value->GetParent())) {
                    continue;
                }
                const std::vector<IR::Use> uses(scalar.value->Uses().begin(),
                                                scalar.value->Uses().end());
                for (const IR::Use& use : uses) {
                    IR::Block* const user_block = use.user->GetParent();
                    if (loop.blocks.contains(user_block)) {
                        continue;
                    }
                    IR::IREmitter ir{*user_block,
                                     IR::Block::InstructionList::s_iterator_to(*use.user)};
                    use.user->SetArg(use.operand, ir.GetVirtualReg(scalar.reg));
                }
            }
        }
    }

    void RefreshScalars(const LoopScalars& loop, IR::VirtualReg reached) {
        if (loop.values.empty()) {
            return;
        }
        IR::IREmitter ir{*cur};
        const auto select_reached = [&](const IR::U32& value) {
            return IR::U32{ir.Select(Get(ir, reached), value, ir.Imm32(0u))};
        };
        const IR::U1 any_reached =
            ir.INotEqual(EmitWaveOr(ir, select_reached(ir.Imm32(1u))), ir.Imm32(0u));
        for (const ScalarValue& scalar : loop.values) {
            const IR::U32 current{ir.GetVirtualReg(scalar.reg)};
            const IR::U32 merged = EmitWaveOr(ir, select_reached(current));
            ir.SetVirtualReg(scalar.reg, ir.Select(any_reached, merged, current));
        }
    }

    IR::U32 EmitWaveOr(IR::IREmitter& ir, const IR::U32& value) {
        const IR::U32 offset = ir.ShiftLeftLogical(ir.SubgroupId(), ir.Imm32(2u));
        const IR::U32 base = ir.BitwiseAnd(offset, ir.Imm32(~7u));
        ir.WriteSharedU32Scratch(ir.SubgroupOr(value), offset);
        ir.Barrier();
        const IR::U32 result =
            ir.BitwiseOr(ir.LoadSharedU32Scratch(base),
                         ir.LoadSharedU32Scratch(ir.BitwiseOr(base, ir.Imm32(4u))));
        ir.Barrier();
        return result;
    }

    void LowerPhis() {
        CollectScalars();
        for (const Node& node : nodes) {
            if (node.type != NodeType::Block) {
                continue;
            }
            IR::Block* const block = node.data.block;
            for (auto it = block->begin(); it != block->end(); ++it) {
                IR::Inst& phi = *it;
                if (phi.GetOpcode() == IR::Opcode::Void) {
                    continue;
                }
                if (phi.GetOpcode() != IR::Opcode::Phi) {
                    break;
                }
                if (!phi.HasUses()) {
                    phi.Invalidate();
                    continue;
                }
                const IR::VirtualReg reg = NewReg(phi.Flags<IR::Type>());
                RegisterScalar(block, phi, reg);
                for (size_t arg = 0; arg < phi.NumArgs(); ++arg) {
                    IR::IREmitter{*phi.PhiBlock(arg)}.SetVirtualReg(reg, phi.Arg(arg));
                }
                IR::IREmitter ir{*block, it};
                phi.ReplaceUsesWithAndRemove(ir.GetVirtualReg(reg));
            }
        }
        RedirectScalarUses();
    }

    IR::Block* NewBlock() {
        return pools.block_pool.Create(pools.inst_pool);
    }

    void PushBlock(IR::Block* block) {
        Node& node = out.emplace_back();
        node.type = NodeType::Block;
        node.data.block = block;
        cur = block;
    }

    static IR::U1 Get(IR::IREmitter& ir, IR::VirtualReg reg) {
        return IR::U1{ir.GetVirtualReg(reg)};
    }

    void OpenGuard() {
        if (guarded || masks.empty()) {
            return;
        }
        IR::IREmitter ir{*cur};
        guard_pre = cur;
        guard_merge = NewBlock();
        IR::Block* const body = NewBlock();
        Node& node = out.emplace_back();
        node.type = NodeType::If;
        node.data.if_node.cond = ir.ConditionRef(Get(ir, masks.back()));
        node.data.if_node.body = body;
        node.data.if_node.merge = guard_merge;
        PushBlock(body);
        guarded = true;
    }

    void CloseGuard() {
        if (!guarded) {
            return;
        }
        Node& node = out.emplace_back();
        node.type = NodeType::EndIf;
        node.data.end_if.merge = guard_merge;
        PushBlock(guard_merge);
        guarded = false;
    }

    IR::VirtualReg Capture(const IR::U1& cond) {
        const IR::VirtualReg reg = NewReg(IR::Type::U1);
        if (guarded) {
            IR::IREmitter pre{*guard_pre};
            pre.SetVirtualReg(reg, pre.Imm1(false));
        }
        IR::IREmitter{*cur}.SetVirtualReg(reg, cond);
        CloseGuard();
        return reg;
    }

    void EmitExchange(IR::Inst& inst) {
        ++num_exchanges;
        const bool is_ballot = inst.GetOpcode() == IR::Opcode::Ballot;
        IR::VirtualReg reg{};
        if (is_ballot) {
            reg = Capture(IR::U1{inst.Arg(0)});
        } else {
            reg = NewReg(IR::Type::U32);
            IR::IREmitter init{*entry, entry->begin()};
            init.SetVirtualReg(reg, init.Imm32(0u));
            IR::IREmitter{*cur}.SetVirtualReg(reg, inst.Arg(0));
            CloseGuard();
        }
        IR::IREmitter ir{*cur};
        const IR::U32 offset = ir.ShiftLeftLogical(ir.SubgroupId(), ir.Imm32(2u));
        if (is_ballot) {
            const IR::U64 ballot = ir.Ballot(Get(ir, reg));
            ballot.Inst()->SetFlags<u32>(LockstepFlag);
            const IR::U32 mask_low{ir.CompositeExtract(ir.UnpackUint2x32(ballot), 0)};
            ir.WriteSharedU32Scratch(mask_low, offset);
            ir.Barrier();
            const IR::U32 base = ir.BitwiseAnd(offset, ir.Imm32(~7u));
            const IR::Value halves =
                ir.CompositeConstruct(ir.LoadSharedU32Scratch(base),
                                      ir.LoadSharedU32Scratch(ir.BitwiseOr(base, ir.Imm32(4u))));
            const IR::U64 mask{ir.PackUint2x32(halves)};
            ir.Barrier();
            inst.ReplaceUsesWithAndRemove(mask);
        } else {
            const u32 lane = inst.Arg(1).U32();
            const IR::U32 low = ir.ReadLane(IR::U32{ir.GetVirtualReg(reg)}, ir.Imm32(lane & 31u));
            low.Inst()->SetFlags<u32>(LockstepFlag);
            ir.WriteSharedU32Scratch(low, offset);
            ir.Barrier();
            const IR::U32 value =
                ir.LoadSharedU32Scratch(ir.BitwiseOr(ir.BitwiseAnd(offset, ir.Imm32(~7u)),
                                                     ir.Imm32((lane >> 5 & 1u) << 2)));
            ir.Barrier();
            inst.ReplaceUsesWithAndRemove(value);
        }
    }

    IR::U1 EmitAnyActive(IR::VirtualReg mask) {
        IR::IREmitter ir{*cur};
        const IR::U32 active{ir.Select(Get(ir, mask), ir.Imm32(1u), ir.Imm32(0u))};
        ir.WriteSharedU32Scratch(ir.SubgroupOr(active),
                                 ir.ShiftLeftLogical(ir.SubgroupId(), ir.Imm32(2u)));
        ir.Barrier();
        IR::U32 any = ir.LoadSharedU32Scratch(ir.Imm32(0u));
        for (u32 i = 1; i < Common::AlignUp(num_threads, 32u) / 32u; ++i) {
            any = ir.BitwiseOr(any, ir.LoadSharedU32Scratch(ir.Imm32(i * 4u)));
        }
        ir.Barrier();
        return ir.INotEqual(any, ir.Imm32(0u));
    }

    bool ConflictsWithPending(SharedAccess access) const {
        return !loops.empty() &&
               ((access.read && pending.write) || (access.write && pending.read) ||
                (access.buffer_read && pending.buffer_write) ||
                (access.buffer_write && pending.buffer_read));
    }

    void AddPending(SharedAccess access) {
        pending.read |= access.read;
        pending.write |= access.write;
        pending.buffer_read |= access.buffer_read;
        pending.buffer_write |= access.buffer_write;
    }

    void SplitAt(IR::Block* block, IR::Block::iterator first, IR::Block* rest) {
        for (auto moved = first; moved != block->end(); ++moved) {
            moved->SetParent(rest);
        }
        rest->Instructions().splice(rest->end(), block->Instructions(), first, block->end());
    }

    void EmitSharedBarrier() {
        CloseGuard();
        IR::IREmitter ir{*cur};
        if (pending.buffer_read || pending.buffer_write) {
            ir.DeviceMemoryBarrier();
        }
        ir.Barrier();
        pending = {};
        ++num_barriers;
    }

    void SyncBeforeNested(const Item& item) {
        const SharedAccess access = CollectAccess(item);
        if (ConflictsWithPending(access)) {
            IR::Block* const tail = cur;
            const auto cond = std::ranges::find_if(tail->Instructions(), [](const IR::Inst& inst) {
                return inst.GetOpcode() == IR::Opcode::ConditionRef;
            });
            IR::Block* const rest = NewBlock();
            SplitAt(tail, cond, rest);
            EmitSharedBarrier();
            OpenGuard();
            PushBlock(rest);
        }
        AddPending(access);
    }

    void EmitBlock(IR::Block* block) {
        while (true) {
            OpenGuard();
            PushBlock(block);
            auto it = block->begin();
            for (; it != block->end() && !IsWaveExchange(*it); ++it) {
                const SharedAccess access = GetSharedAccess(*it);
                if (ConflictsWithPending(access)) {
                    break;
                }
                AddPending(access);
            }
            if (it == block->end()) {
                return;
            }
            if (!IsWaveExchange(*it)) {
                IR::Block* const rest = NewBlock();
                SplitAt(block, it, rest);
                EmitSharedBarrier();
                block = rest;
                continue;
            }
            IR::Inst& inst = *it;
            IR::Block* const rest = NewBlock();
            SplitAt(block, std::next(it), rest);
            EmitExchange(inst);
            exchanges.erase(&inst);
            pending.read = false;
            pending.write = false;
            block = rest;
        }
    }

    void EmitIf(const Item& item) {
        const IR::VirtualReg mask = Capture(nodes[item.first].data.if_node.cond);
        masks.push_back(mask);
        EmitSequence(item.children);
        CloseGuard();
        masks.pop_back();
    }

    void EmitBreak(const Item& item) {
        const auto& data = nodes[item.first].data.break_node;
        const IR::VirtualReg taken = Capture(data.cond);
        const auto loop = std::ranges::find(loops, data.merge, &LoopScope::merge);
        ASSERT(loop != loops.end());
        IR::IREmitter ir{*cur};
        for (size_t i = loop->depth; i < masks.size(); ++i) {
            ir.SetVirtualReg(masks[i], ir.LogicalAnd(Get(ir, masks[i]),
                                                     ir.LogicalNot(Get(ir, taken))));
        }
    }

    void EmitLoop(const Item& item, IR::Block* guest_header) {
        ++num_loops;
        CloseGuard();
        const IR::VirtualReg mask = NewReg(IR::Type::U1);
        {
            IR::IREmitter ir{*cur};
            ir.SetVirtualReg(mask, masks.empty() ? ir.Imm1(true) : Get(ir, masks.back()));
        }
        IR::Block* const header = NewBlock();
        IR::Block* const body = NewBlock();
        IR::Block* const continue_block = NewBlock();
        IR::Block* const merge = NewBlock();
        PushBlock(header);
        Node& loop = out.emplace_back();
        loop.type = NodeType::Loop;
        loop.data.loop.body = body;
        loop.data.loop.continue_block = continue_block;
        loop.data.loop.merge = merge;
        PushBlock(body);

        loops.push_back({nodes[item.last].data.repeat.merge, masks.size()});
        masks.push_back(mask);
        pending = {.read = true, .write = true, .buffer_read = true, .buffer_write = true};
        EmitBlock(guest_header);
        EmitSequence(item.children);
        const IR::VirtualReg reached = NewReg(IR::Type::U1);
        IR::IREmitter{*guard_pre}.SetVirtualReg(reached, IR::IREmitter{*guard_pre}.Imm1(false));
        IR::IREmitter{*cur}.SetVirtualReg(reached, IR::IREmitter{*cur}.Imm1(true));
        const IR::VirtualReg again = Capture(nodes[item.last].data.repeat.cond);
        {
            IR::IREmitter ir{*cur};
            ir.SetVirtualReg(mask, Get(ir, again));
        }
        RefreshScalars(loop_scalars[guest_header], reached);
        const IR::U1 any = EmitAnyActive(mask);
        pending = {};
        masks.pop_back();
        loops.pop_back();

        PushBlock(continue_block);
        const IR::U1 cond = IR::IREmitter{*continue_block}.ConditionRef(any);
        Node& repeat = out.emplace_back();
        repeat.type = NodeType::Repeat;
        repeat.data.repeat.cond = cond;
        repeat.data.repeat.loop_header = header;
        repeat.data.repeat.merge = merge;
        PushBlock(merge);
    }

    void EmitSequence(const std::vector<Item>& items) {
        for (size_t index = 0; index < items.size(); ++index) {
            const Item& item = items[index];
            if (item.type == NodeType::Block) {
                IR::Block* const block = nodes[item.first].data.block;
                if (index + 1 < items.size() && items[index + 1].type == NodeType::Loop &&
                    items[index + 1].flatten) {
                    EmitLoop(items[++index], block);
                    continue;
                }
                if (masks.empty()) {
                    PushBlock(block);
                } else {
                    EmitBlock(block);
                }
            } else if (item.type == NodeType::If && item.flatten) {
                EmitIf(item);
            } else if (item.type == NodeType::Break &&
                       flattened_merges.contains(nodes[item.first].data.break_node.merge)) {
                EmitBreak(item);
            } else {
                if (item.type == NodeType::If && !loops.empty()) {
                    SyncBeforeNested(item);
                }
                for (size_t i = item.first; i <= item.last; ++i) {
                    out.push_back(nodes[i]);
                    if (nodes[i].type == NodeType::Block) {
                        cur = nodes[i].data.block;
                    }
                }
            }
        }
    }

    void RebuildFlowGraph() {
        program.blocks.clear();
        for (const Node& node : program.syntax_list) {
            if (node.type == NodeType::Block) {
                IR::Block* const block = node.data.block;
                block->imm_predecessors.clear();
                block->imm_successors.clear();
                block->dominance_frontiers.clear();
                block->immediate_dominator = nullptr;
                block->ssa_state.Reset();
                program.blocks.push_back(block);
            }
        }
        IR::Block* current{};
        for (const Node& node : program.syntax_list) {
            switch (node.type) {
            case NodeType::Block:
                if (current) {
                    current->AddBranch(node.data.block);
                }
                current = node.data.block;
                continue;
            case NodeType::If:
                current->AddBranch(node.data.if_node.body);
                current->AddBranch(node.data.if_node.merge);
                break;
            case NodeType::EndIf:
                if (current) {
                    current->AddBranch(node.data.end_if.merge);
                }
                break;
            case NodeType::Loop:
                current->AddBranch(node.data.loop.body);
                break;
            case NodeType::Repeat:
                current->AddBranch(node.data.repeat.loop_header);
                current->AddBranch(node.data.repeat.merge);
                break;
            case NodeType::Break:
                current->AddBranch(node.data.break_node.merge);
                current->AddBranch(node.data.break_node.skip);
                break;
            default:
                break;
            }
            current = nullptr;
        }
        program.post_order_blocks = IR::PostOrder(program.blocks.front());
    }

    struct LoopScope {
        const IR::Block* merge;
        size_t depth;
    };

    IR::Program& program;
    Pools& pools;
    const IR::AbstractSyntaxList nodes;
    const u32 num_threads;
    IR::AbstractSyntaxList out;
    std::unordered_set<const IR::Inst*> exchanges;
    std::unordered_set<const IR::Block*> flattened_merges;
    std::unordered_map<const IR::Block*, LoopScalars> loop_scalars;
    std::vector<IR::VirtualReg> masks;
    std::vector<LoopScope> loops;
    IR::Block* entry{};
    IR::Block* cur{};
    IR::Block* guard_pre{};
    IR::Block* guard_merge{};
    SharedAccess pending{};
    bool guarded{};
    u32 num_barriers{};
    u32 num_exchanges{};
    u32 num_loops{};
};

} // Anonymous namespace

bool IsLockstepExchange(const IR::Inst& inst) {
    return (inst.GetOpcode() == IR::Opcode::Ballot || inst.GetOpcode() == IR::Opcode::ReadLane) &&
           inst.Flags<u32>() == LockstepFlag;
}

bool NeedsWave64Mask(IR::Inst& ballot) {
    if (ballot.Flags<u32>() == PendingFlag) {
        return true;
    }
    const WaveUse use = ClassifyBallot(ballot);
    return use.data && !use.subgroup;
}

bool Wave64LockstepEnabled() {
    static const bool enabled = [] {
        const char* env = std::getenv("SHADPS4_WAVE64_LOCKSTEP");
        const bool on = !(env && std::strcmp(env, "0") == 0);
        LOG_WARNING(Render_Recompiler, "Wave64Lockstep: {}", on ? "on" : "off");
        return on;
    }();
    return enabled;
}

void Wave64LockstepPass(IR::Program& program, Pools& pools, const RuntimeInfo& runtime_info,
                        const Profile& profile) {
    if (program.info.hw_stage != HwStage::Compute || profile.subgroup_size != 32 ||
        !Wave64LockstepEnabled()) {
        return;
    }
    const auto [size_x, size_y, size_z] = runtime_info.hw.cs.workgroup_size;
    const u32 num_threads = size_x * size_y * size_z;
    if (num_threads <= 32 || (Common::AlignUp(num_threads, 32u) / 32u) % 2 != 0) {
        return;
    }
    LockstepPass pass{program, pools, num_threads};
    if (!pass.Run(FindUniformBlocks(program))) {
        return;
    }
    program.info.shared_scratch_segment.SetMinSize((Common::AlignUp(num_threads, 64u) / 32u) *
                                                   sizeof(u32));
    DeadCodeEliminationPass(program);
    LOG_WARNING(Render_Recompiler,
                "Wave64Lockstep: shader {:#x} exchanges={} lockstep loops={} shared "
                "barriers={} blocks={}",
                program.info.pgm_hash, pass.NumExchanges(), pass.NumLoops(),
                pass.NumBarriers(), program.blocks.size());
}

} // namespace Shader::Optimization
