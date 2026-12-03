// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <chrono>
#include <cstdlib>

#include "common/logging/log.h"
#include "video_core/renderer_vulkan/vk_pipeline_compiler.h"

namespace Vulkan {

static s64 NowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

PipeStats& PipeStats::Get() {
    static PipeStats stats;
    return stats;
}

bool PipeStats::Enabled() {
    static const bool enabled = std::getenv("SHADPS4_DBG_PIPE") != nullptr;
    return enabled;
}

void GraphicsCreateJob::Run() noexcept {
    const s64 start = NowNs();
    if (enqueue_ns != 0) {
        queue_ns = static_cast<u64>(start - enqueue_ns);
    }
    try {
        auto [r, p] = device.createGraphicsPipelineUnique(cache, pipeline_info);
        result = r;
        if (r == vk::Result::eSuccess) {
            pipeline = std::move(p);
        }
    } catch (...) {
        result = vk::Result::eErrorUnknown;
    }
    create_ns = static_cast<u64>(NowNs() - start);
}

PipelineCompiler::PipelineCompiler(u32 num_workers) {
    for (u32 i = 0; i < num_workers; ++i) {
        workers.emplace_back([this] { WorkerMain(); });
    }
}

PipelineCompiler::~PipelineCompiler() {
    Shutdown();
}

void PipelineCompiler::Shutdown() {
    {
        std::scoped_lock lock{mutex};
        if (stopping && workers.empty()) {
            return;
        }
        stopping = true;
    }
    work_cv.notify_all();
    for (auto& worker : workers) {
        if (worker.joinable()) {
            worker.join();
        }
    }
    workers.clear();
    std::scoped_lock lock{mutex};
    queue.clear();
    pending.store(0);
}

void PipelineCompiler::Enqueue(std::unique_ptr<GraphicsCreateJob> job) {
    job->enqueue_ns = NowNs();
    {
        std::scoped_lock lock{mutex};
        if (stopping) {
            return;
        }
        queue.push_back(Task{std::move(job), {}});
        pending.fetch_add(1);
    }
    work_cv.notify_one();
}

void PipelineCompiler::EnqueueTask(std::function<void()> task) {
    {
        std::scoped_lock lock{mutex};
        if (stopping) {
            return;
        }
        queue.push_back(Task{nullptr, std::move(task)});
        pending.fetch_add(1);
    }
    work_cv.notify_one();
}

void PipelineCompiler::DrainFinished(std::vector<std::unique_ptr<GraphicsCreateJob>>& out) {
    std::scoped_lock lock{mutex};
    for (auto& job : finished) {
        out.push_back(std::move(job));
    }
    finished.clear();
    finished_count.store(0, std::memory_order_release);
}

bool PipelineCompiler::WaitFor(const GraphicsPipeline* owner, s64 timeout_ns) {
    std::unique_lock lock{mutex};
    return done_cv.wait_for(lock, std::chrono::nanoseconds(timeout_ns), [&] {
        return std::ranges::any_of(finished, [&](const auto& j) { return j->owner == owner; });
    });
}

void PipelineCompiler::WaitIdle() {
    std::unique_lock lock{mutex};
    done_cv.wait(lock, [&] { return pending.load() == 0 || stopping; });
}

void PipelineCompiler::WorkerMain() {
    while (true) {
        Task task;
        {
            std::unique_lock lock{mutex};
            work_cv.wait(lock, [&] { return stopping || !queue.empty(); });
            if (stopping) {
                return;
            }
            task = std::move(queue.front());
            queue.pop_front();
        }
        if (task.job) {
            task.job->Run();
        } else if (task.fn) {
            try {
                task.fn();
            } catch (...) {
            }
        }
        {
            std::scoped_lock lock{mutex};
            if (task.job) {
                finished.push_back(std::move(task.job));
                finished_count.store(static_cast<u32>(finished.size()),
                                     std::memory_order_release);
            }
            pending.fetch_sub(1);
        }
        done_cv.notify_all();
    }
}

} // namespace Vulkan
