// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>
#include <vector>

#include "common/types.h"

namespace Shader::IR {

struct Program;

struct LoopInfo {
    bool bounded{};
    bool has_barrier{};
    std::string exits;
};

[[nodiscard]] std::vector<LoopInfo> AnalyzeLoops(const Program& program, bool describe);

} // namespace Shader::IR
