#include "input/switch_raw_sticks.h"
#include "common/logging/log.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <chrono>
#include <thread>

#ifdef __APPLE__
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/hid/IOHIDManager.h>
#include <mach/mach_time.h>
#endif

namespace Input::SwitchRawSticks {

static void LogInfo(const char* msg) {
    LOG_INFO(Input, "SwitchRawSticks: {}", msg);
}
static void LogWarn(const char* msg) {
    LOG_WARNING(Input, "SwitchRawSticks: {}", msg);
}

std::uint8_t MapAxis(std::uint16_t raw, bool invert) {
    constexpr int centre = 2048;
    constexpr int dead = 96;
    constexpr int top = 4080;
    int v = raw > 4095 ? 4095 : raw;
    int out;
    if (v >= centre - dead && v <= centre + dead) {
        out = 128;
    } else if (v < centre) {
        const int lo = centre - dead;
        out = v * 128 / lo;
        if (out > 127) {
            out = 127;
        }
    } else {
        const int hi = centre + dead;
        out = 128 + (v - hi) * 127 / (top - hi);
        if (out > 255) {
            out = 255;
        }
        if (out < 129) {
            out = 129;
        }
    }
    if (invert) {
        out = 255 - out;
        if (out == 127) {
            out = 128;
        }
        if (v >= centre - dead && v <= centre + dead) {
            out = 128;
        }
    }
    return static_cast<std::uint8_t>(out);
}

#ifdef __APPLE__

namespace {

constexpr std::uint64_t ActiveWindowNs = 250'000'000ull;

std::mutex g_mutex;
std::atomic<bool> g_running{false};
std::atomic<bool> g_env_checked{false};
std::atomic<bool> g_env_enabled{true};
std::thread* g_thread = nullptr;
std::atomic<CFRunLoopRef> g_loop{nullptr};

std::atomic<std::uint32_t> g_packed{0x80808080u};
std::atomic<std::uint64_t> g_last_ns{0};
std::atomic<bool> g_have{false};
std::atomic<int> g_devices{0};

std::uint64_t NowNs() {
    static mach_timebase_info_data_t tb{};
    if (tb.denom == 0) {
        mach_timebase_info(&tb);
    }
    return mach_absolute_time() * tb.numer / tb.denom;
}

struct DevCtx {
    std::uint8_t buf[256];
};

void OnReport(void*, IOReturn, void*, IOHIDReportType, std::uint32_t, std::uint8_t* report,
              CFIndex len) {
    if (report == nullptr || len < 12) {
        return;
    }
    const std::uint8_t id = report[0];
    if (id != 0x30 && id != 0x21 && id != 0x31) {
        return;
    }
    const std::uint16_t lx = report[6] | ((report[7] & 0x0F) << 8);
    const std::uint16_t ly = (report[7] >> 4) | (report[8] << 4);
    const std::uint16_t rx = report[9] | ((report[10] & 0x0F) << 8);
    const std::uint16_t ry = (report[10] >> 4) | (report[11] << 4);
    const std::uint32_t packed = static_cast<std::uint32_t>(MapAxis(lx, false)) |
                                 (static_cast<std::uint32_t>(MapAxis(ly, true)) << 8) |
                                 (static_cast<std::uint32_t>(MapAxis(rx, false)) << 16) |
                                 (static_cast<std::uint32_t>(MapAxis(ry, true)) << 24);
    g_packed.store(packed, std::memory_order_relaxed);
    g_last_ns.store(NowNs(), std::memory_order_release);
    g_have.store(true, std::memory_order_release);
}

void OnMatch(void* ctx, IOReturn, void*, IOHIDDeviceRef dev) {
    if (IOHIDDeviceOpen(dev, kIOHIDOptionsTypeNone) != kIOReturnSuccess) {
        LogWarn("IOHIDDeviceOpen failed");
        return;
    }
    const int n = g_devices.fetch_add(1) + 1;
    if (n > 1) {
        LogWarn("more than one matching device, last report wins");
    }
    auto* ctxbuf = new DevCtx();
    IOHIDDeviceRegisterInputReportCallback(dev, ctxbuf->buf, sizeof(ctxbuf->buf), OnReport,
                                           ctxbuf);
    IOHIDDeviceScheduleWithRunLoop(dev, CFRunLoopGetCurrent(), kCFRunLoopDefaultMode);
    LogInfo("device attached");
}

void OnRemove(void*, IOReturn, void*, IOHIDDeviceRef dev) {
    IOHIDDeviceUnscheduleFromRunLoop(dev, CFRunLoopGetCurrent(), kCFRunLoopDefaultMode);
    IOHIDDeviceClose(dev, kIOHIDOptionsTypeNone);
    const int n = g_devices.fetch_sub(1) - 1;
    if (n <= 0) {
        g_have.store(false, std::memory_order_release);
    }
    LogInfo("device removed");
}

CFNumberRef MakeNum(int v) {
    return CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &v);
}

void ThreadMain() {
    IOHIDManagerRef mgr = IOHIDManagerCreate(kCFAllocatorDefault, kIOHIDOptionsTypeNone);
    if (mgr == nullptr) {
        LogWarn("IOHIDManagerCreate failed");
        g_running.store(false);
        return;
    }
    CFNumberRef vid = MakeNum(0x057e);
    CFNumberRef pid = MakeNum(0x2009);
    const void* keys[2] = {CFSTR(kIOHIDVendorIDKey), CFSTR(kIOHIDProductIDKey)};
    const void* vals[2] = {vid, pid};
    CFDictionaryRef match =
        CFDictionaryCreate(kCFAllocatorDefault, keys, vals, 2, &kCFTypeDictionaryKeyCallBacks,
                           &kCFTypeDictionaryValueCallBacks);
    IOHIDManagerSetDeviceMatching(mgr, match);
    CFRelease(match);
    CFRelease(vid);
    CFRelease(pid);
    IOHIDManagerRegisterDeviceMatchingCallback(mgr, OnMatch, nullptr);
    IOHIDManagerRegisterDeviceRemovalCallback(mgr, OnRemove, nullptr);
    IOHIDManagerScheduleWithRunLoop(mgr, CFRunLoopGetCurrent(), kCFRunLoopDefaultMode);
    g_loop.store(CFRunLoopGetCurrent(), std::memory_order_release);
    if (!g_running.load()) {
        g_loop.store(nullptr);
    } else {
        CFRunLoopRun();
    }
    g_loop.store(nullptr, std::memory_order_release);
    IOHIDManagerUnscheduleFromRunLoop(mgr, CFRunLoopGetCurrent(), kCFRunLoopDefaultMode);
    IOHIDManagerRegisterDeviceMatchingCallback(mgr, nullptr, nullptr);
    IOHIDManagerRegisterDeviceRemovalCallback(mgr, nullptr, nullptr);
    IOHIDManagerClose(mgr, kIOHIDOptionsTypeNone);
    CFRelease(mgr);
    g_have.store(false);
    g_devices.store(0);
}

} // namespace

void Start() {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_env_checked.exchange(true)) {
        const char* e = std::getenv("SHADPS4_RAW_SWITCH_STICKS");
        if (e != nullptr && std::strcmp(e, "0") == 0) {
            g_env_enabled.store(false);
            LogInfo("disabled by SHADPS4_RAW_SWITCH_STICKS=0");
        }
    }
    if (!g_env_enabled.load() || g_running.load()) {
        return;
    }
    g_running.store(true);
    g_have.store(false);
    g_thread = new std::thread(ThreadMain);
}

void Stop() {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_thread == nullptr) {
        g_running.store(false);
        return;
    }
    g_running.store(false);
    bool stopped = false;
    for (int i = 0; i < 200; ++i) {
        CFRunLoopRef loop = g_loop.load(std::memory_order_acquire);
        if (loop != nullptr) {
            CFRunLoopStop(loop);
            stopped = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    if (stopped) {
        g_thread->join();
    } else {
        g_thread->detach();
    }
    delete g_thread;
    g_thread = nullptr;
    g_have.store(false);
}

Sample Get() {
    Sample s{false, 128, 128, 128, 128};
    if (!g_running.load(std::memory_order_acquire) || !g_have.load(std::memory_order_acquire)) {
        return s;
    }
    const std::uint64_t last = g_last_ns.load(std::memory_order_acquire);
    const std::uint64_t now = NowNs();
    if (now < last || now - last > ActiveWindowNs) {
        return s;
    }
    const std::uint32_t p = g_packed.load(std::memory_order_relaxed);
    s.active = true;
    s.lx = p & 0xFF;
    s.ly = (p >> 8) & 0xFF;
    s.rx = (p >> 16) & 0xFF;
    s.ry = (p >> 24) & 0xFF;
    return s;
}

#else

void Start() {}
void Stop() {}
Sample Get() {
    return Sample{false, 128, 128, 128, 128};
}

#endif

} // namespace Input::SwitchRawSticks
