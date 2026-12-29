// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <optional>
#include <utility>

#include <fmt/format.h>

#include "shader_recompiler/ir/basic_block.h"
#include "shader_recompiler/ir/loop_bounds.h"
#include "shader_recompiler/ir/program.h"

namespace Shader::IR {

namespace {

using NodeType = AbstractSyntaxNode::Type;

constexpr u32 MaxIterations = 65536u;
constexpr u32 MaxDepth = 24u;

enum class Relation {
    Less,
    LessEqual,
    Greater,
    GreaterEqual,
    Equal,
    NotEqual,
};

struct Comparison {
    Relation relation;
    bool is_signed;
};

struct Induction {
    Value init;
    s32 step;
    s32 offset;
};

std::optional<u32> ImmU32(const Value& value) {
    if (value.IsImmediate() && value.Type() == Type::U32) {
        return value.U32();
    }
    return std::nullopt;
}

std::optional<u32> UpperBound(const Value& value, u32 depth = 0) {
    if (const auto imm = ImmU32(value)) {
        return imm;
    }
    const Inst* const inst = value.TryInst();
    if (inst == nullptr || depth > MaxDepth) {
        return std::nullopt;
    }
    const auto min_of = [&](size_t a, size_t b) -> std::optional<u32> {
        const auto lhs = UpperBound(inst->Arg(a), depth + 1);
        const auto rhs = UpperBound(inst->Arg(b), depth + 1);
        if (lhs && rhs) {
            return std::min(*lhs, *rhs);
        }
        return lhs ? lhs : rhs;
    };
    switch (inst->GetOpcode()) {
    case Opcode::UMin32:
    case Opcode::BitwiseAnd32:
        return min_of(0, 1);
    case Opcode::UMax32:
    case Opcode::SelectU32: {
        const size_t first = inst->GetOpcode() == Opcode::SelectU32 ? 1 : 0;
        const auto lhs = UpperBound(inst->Arg(first), depth + 1);
        const auto rhs = UpperBound(inst->Arg(first + 1), depth + 1);
        if (lhs && rhs) {
            return std::max(*lhs, *rhs);
        }
        return std::nullopt;
    }
    case Opcode::BitFieldUExtract: {
        const auto width = ImmU32(inst->Arg(2));
        if (width && *width < 32) {
            return (1u << *width) - 1u;
        }
        return std::nullopt;
    }
    case Opcode::ShiftRightLogical32: {
        const auto shift = ImmU32(inst->Arg(1));
        if (shift && *shift < 32) {
            return UpperBound(inst->Arg(0), depth + 1).value_or(~0u) >> *shift;
        }
        return std::nullopt;
    }
    case Opcode::BitCount32:
        return 32u;
    case Opcode::BitCount64:
        return 64u;
    case Opcode::GetAttributeU32:
        if (inst->Arg(0).Attribute() == Attribute::LocalInvocationId) {
            return 65535u;
        }
        return std::nullopt;
    default:
        return std::nullopt;
    }
}

std::optional<Comparison> GetComparison(Opcode op) {
    switch (op) {
    case Opcode::ULessThan32:
        return Comparison{Relation::Less, false};
    case Opcode::ULessThanEqual32:
        return Comparison{Relation::LessEqual, false};
    case Opcode::UGreaterThan32:
        return Comparison{Relation::Greater, false};
    case Opcode::UGreaterThanEqual32:
        return Comparison{Relation::GreaterEqual, false};
    case Opcode::SLessThan32:
        return Comparison{Relation::Less, true};
    case Opcode::SLessThanEqual32:
        return Comparison{Relation::LessEqual, true};
    case Opcode::SGreaterThan32:
        return Comparison{Relation::Greater, true};
    case Opcode::SGreaterThanEqual32:
        return Comparison{Relation::GreaterEqual, true};
    case Opcode::IEqual32:
        return Comparison{Relation::Equal, false};
    case Opcode::INotEqual32:
        return Comparison{Relation::NotEqual, false};
    default:
        return std::nullopt;
    }
}

Relation Negate(Relation relation) {
    switch (relation) {
    case Relation::Less:
        return Relation::GreaterEqual;
    case Relation::LessEqual:
        return Relation::Greater;
    case Relation::Greater:
        return Relation::LessEqual;
    case Relation::GreaterEqual:
        return Relation::Less;
    case Relation::Equal:
        return Relation::NotEqual;
    default:
        return Relation::Equal;
    }
}

Relation Mirror(Relation relation) {
    switch (relation) {
    case Relation::Less:
        return Relation::Greater;
    case Relation::LessEqual:
        return Relation::GreaterEqual;
    case Relation::Greater:
        return Relation::Less;
    case Relation::GreaterEqual:
        return Relation::LessEqual;
    default:
        return relation;
    }
}

class LoopAnalyzer {
public:
    explicit LoopAnalyzer(const Block* header_, const Block* continue_block_)
        : header{header_}, continue_block{continue_block_} {}

    bool ExitsWhen(const Value& value, bool polarity, u32 depth = 0) const {
        const Inst* const inst = value.TryInst();
        if (inst == nullptr || depth > MaxDepth) {
            return value.IsImmediate() && value.Type() == Type::U1 && value.U1() == polarity;
        }
        switch (inst->GetOpcode()) {
        case Opcode::ConditionRef:
            return ExitsWhen(inst->Arg(0), polarity, depth + 1);
        case Opcode::LogicalNot:
            return ExitsWhen(inst->Arg(0), !polarity, depth + 1);
        case Opcode::LogicalAnd:
            return Combine(*inst, polarity, !polarity, depth);
        case Opcode::LogicalOr:
            return Combine(*inst, polarity, polarity, depth);
        default:
            break;
        }
        const auto comparison = GetComparison(inst->GetOpcode());
        if (!comparison) {
            return false;
        }
        const Relation stay = polarity ? Negate(comparison->relation) : comparison->relation;
        return Terminates(inst->Arg(0), stay, inst->Arg(1), comparison->is_signed) ||
               Terminates(inst->Arg(1), Mirror(stay), inst->Arg(0), comparison->is_signed);
    }

private:
    bool Combine(const Inst& inst, bool polarity, bool any, u32 depth) const {
        return any && (ExitsWhen(inst.Arg(0), polarity, depth + 1) ||
                       ExitsWhen(inst.Arg(1), polarity, depth + 1));
    }

    static std::optional<std::pair<Value, s32>> SplitAdd(const Value& value) {
        const Inst* const inst = value.TryInst();
        if (inst == nullptr) {
            return std::nullopt;
        }
        if (inst->GetOpcode() == Opcode::ISub32) {
            if (const auto imm = ImmU32(inst->Arg(1))) {
                return std::pair{inst->Arg(0), static_cast<s32>(0u - *imm)};
            }
            return std::nullopt;
        }
        if (inst->GetOpcode() != Opcode::IAdd32) {
            return std::nullopt;
        }
        if (const auto imm = ImmU32(inst->Arg(1))) {
            return std::pair{inst->Arg(0), static_cast<s32>(*imm)};
        }
        if (const auto imm = ImmU32(inst->Arg(0))) {
            return std::pair{inst->Arg(1), static_cast<s32>(*imm)};
        }
        return std::nullopt;
    }

    static bool IsSmall(s32 value) {
        return value >= -static_cast<s32>(MaxIterations) && value <= static_cast<s32>(MaxIterations);
    }

    std::optional<Induction> GetInduction(const Value& value) const {
        s32 offset = 0;
        Value current = value;
        const Inst* phi = current.TryInst();
        for (u32 i = 0; phi != nullptr && phi->GetOpcode() != Opcode::Phi; ++i) {
            const auto split = SplitAdd(current);
            if (!split || i > 4 || !IsSmall(split->second)) {
                return std::nullopt;
            }
            offset += split->second;
            current = split->first;
            phi = current.TryInst();
        }
        if (phi == nullptr || phi->GetParent() != header || phi->NumArgs() != 2) {
            return std::nullopt;
        }
        const size_t back = phi->PhiBlock(0) == continue_block ? 0 : 1;
        if (phi->PhiBlock(back) != continue_block) {
            return std::nullopt;
        }
        s32 step = 0;
        Value next = phi->Arg(back);
        for (u32 i = 0; next.TryInst() != phi; ++i) {
            const auto split = SplitAdd(next);
            if (!split || i > 4 || !IsSmall(split->second)) {
                return std::nullopt;
            }
            step += split->second;
            next = split->first;
        }
        if (step == 0 || !IsSmall(step) || !IsSmall(offset)) {
            return std::nullopt;
        }
        return Induction{phi->Arg(back ^ 1), step, offset};
    }

    static bool TerminatesUp(const Induction& var, const Value& bound, bool is_signed) {
        std::optional<u32> limit = UpperBound(bound);
        if (!limit && is_signed) {
            const Inst* const inst = bound.TryInst();
            if (inst != nullptr && inst->GetOpcode() == Opcode::SMin32) {
                for (size_t i = 0; i < 2; ++i) {
                    const auto side = UpperBound(inst->Arg(i));
                    if (side && *side <= 0x3FFFFFFFu) {
                        limit = side;
                    }
                }
            }
        }
        if (!limit) {
            return false;
        }
        if (is_signed && *limit > 0x7FFFFFFFu) {
            if (!bound.IsImmediate()) {
                return false;
            }
            limit = 0u;
        }
        if (*limit > 0x3FFFFFFFu) {
            return false;
        }
        u64 distance = *limit;
        if (is_signed) {
            const auto init = ImmU32(var.init);
            const auto init_bound = UpperBound(var.init);
            if (!init_bound || *init_bound > 0x3FFFFFFFu) {
                if (!init || !IsSmall(static_cast<s32>(*init))) {
                    return false;
                }
            }
            distance += 2u * MaxIterations * static_cast<u64>(init && static_cast<s32>(*init) < 0);
            distance += static_cast<u64>(std::max(-var.offset, 0));
        }
        return distance / static_cast<u64>(var.step) + 2u <= MaxIterations;
    }

    bool Terminates(const Value& var_value, Relation stay, const Value& bound,
                    bool is_signed) const {
        const auto var = GetInduction(var_value);
        if (!var) {
            return false;
        }
        if (var->step > 0 && (stay == Relation::Less || stay == Relation::LessEqual)) {
            return TerminatesUp(*var, bound, is_signed);
        }
        const auto init = ImmU32(var->init);
        const auto limit = ImmU32(bound);
        if (stay == Relation::NotEqual && init && limit) {
            const s64 distance = static_cast<s64>(static_cast<s32>(*limit)) -
                                 static_cast<s32>(*init) - var->offset;
            return distance % var->step == 0 && distance / var->step >= 0 &&
                   distance / var->step < MaxIterations;
        }
        if (var->step == -1 && var->offset == 0 && limit == 0u &&
            (stay == Relation::Greater || stay == Relation::NotEqual)) {
            const auto start = UpperBound(var->init);
            return start && *start < MaxIterations;
        }
        return false;
    }

    const Block* header;
    const Block* continue_block;
};

std::string Describe(const Value& value, u32 depth = 0) {
    if (value.IsEmpty()) {
        return "?";
    }
    const Inst* const inst = value.TryInst();
    if (inst == nullptr) {
        if (value.Type() == Type::U32) {
            return fmt::format("{}", value.U32());
        }
        if (value.Type() == Type::U1) {
            return value.U1() ? "true" : "false";
        }
        return "imm";
    }
    if (inst->GetOpcode() == Opcode::Phi || depth >= 5) {
        return std::string{NameOf(inst->GetOpcode())};
    }
    std::string args;
    for (size_t i = 0; i < inst->NumArgs(); ++i) {
        args += fmt::format("{}{}", i == 0 ? "" : ",", Describe(inst->Arg(i), depth + 1));
    }
    return fmt::format("{}({})", NameOf(inst->GetOpcode()), args);
}

} // Anonymous namespace

std::vector<LoopInfo> AnalyzeLoops(const Program& program, bool describe) {
    const auto& nodes = program.syntax_list;
    std::vector<LoopInfo> loops;
    for (size_t i = 0; i < nodes.size(); ++i) {
        if (nodes[i].type != NodeType::Loop) {
            continue;
        }
        LoopInfo info{};
        const auto& loop = nodes[i].data.loop;
        const Block* const header =
            i != 0 && nodes[i - 1].type == NodeType::Block ? nodes[i - 1].data.block : nullptr;
        const LoopAnalyzer analyzer{header, loop.continue_block};
        const auto scan_block = [&info](const Block* block) {
            info.has_barrier |= std::ranges::any_of(block->Instructions(), [](const Inst& inst) {
                return inst.GetOpcode() == Opcode::Barrier;
            });
        };
        if (header != nullptr) {
            scan_block(header);
        }
        u32 depth = 0;
        for (size_t j = i + 1; j < nodes.size(); ++j) {
            const AbstractSyntaxNode& node = nodes[j];
            if (node.type == NodeType::Block) {
                scan_block(node.data.block);
            } else if (node.type == NodeType::If || node.type == NodeType::Loop) {
                ++depth;
            } else if (node.type == NodeType::EndIf) {
                --depth;
            } else if (node.type == NodeType::Break && node.data.break_node.merge == loop.merge) {
                if (describe) {
                    info.exits += fmt::format(" break{}[{}]", depth == 0 ? "" : "-nested",
                                              Describe(node.data.break_node.cond));
                }
                if (depth == 0) {
                    info.bounded |= analyzer.ExitsWhen(node.data.break_node.cond, true);
                }
            } else if (node.type == NodeType::Repeat) {
                if (node.data.repeat.merge == loop.merge) {
                    if (describe) {
                        info.exits += fmt::format(" repeat[{}]", Describe(node.data.repeat.cond));
                    }
                    info.bounded |= analyzer.ExitsWhen(node.data.repeat.cond, false);
                    break;
                }
                --depth;
            }
        }
        loops.push_back(std::move(info));
    }
    return loops;
}

} // namespace Shader::IR
