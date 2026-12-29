// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <utility>
#include <fmt/format.h>

#include "common/arch.h"
#include "common/assert.h"
#include "core/signals.h"
#include "emulator.h"

#if defined(ARCH_X86_64)
#define Crash() __asm__ __volatile__("int $3")
#elif defined(ARCH_ARM64)
#define Crash() __asm__ __volatile__("brk 0")
#else
#error "Missing Crash() implementation for target CPU architecture."
#endif

namespace {
thread_local bool throw_on_assert = false;
thread_local std::string assert_message;
}

namespace Common {

AssertThrowScope::AssertThrowScope(bool enable) : previous{throw_on_assert} {
    throw_on_assert = enable;
}

AssertThrowScope::~AssertThrowScope() {
    throw_on_assert = previous;
}

bool AssertThrowScope::IsActive() {
    return throw_on_assert;
}

namespace Detail {

void CaptureAssertMessage(const char* file, int line, fmt::string_view format,
                          fmt::format_args args) {
    if (!throw_on_assert) {
        return;
    }
    assert_message = fmt::format("{}:{}: {}", file, line, fmt::vformat(format, args));
    std::replace(assert_message.begin(), assert_message.end(), '\n', ' ');
}

}
}

void assert_fail_impl() {
    if (throw_on_assert) {
        Common::Log::Flush();
        throw Common::AssertError{assert_message.empty() ? std::string{"Assertion Failed!"}
                                                         : std::exchange(assert_message, {})};
    }
    Core::Signals::Instance()->RemoveHandlers();
    Common::Singleton<Core::Emulator>::Instance()->Shutdown();
    Crash();
}

[[noreturn]] void unreachable_impl() {
    assert_fail_impl();
    throw std::runtime_error("Unreachable code");
}

void assert_fail_debug_msg(const char* msg) {
    LOG_CRITICAL(Debug, "Assertion Failed!\n{}", msg);
    Common::Detail::CaptureAssertMessage("assert", 0, "Assertion Failed! {}",
                                         fmt::make_format_args(msg));
    assert_fail_impl();
}
