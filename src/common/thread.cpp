// Copyright 2013 Dolphin Emulator Project / 2014 Citra Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#include <string>
#if defined(__linux__) && !defined(__ANDROID__)
#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sys/syscall.h>
#include <utility>
#include <vector>
#endif

#include "common/error.h"
#include "common/logging/log.h"
#include "common/thread.h"
#ifdef __APPLE__
#include <mach/mach.h>
#elif defined(_WIN32)
#include <windows.h>
#include "common/string_util.h"
#else
#if defined(__Bitrig__) || defined(__DragonFly__) || defined(__FreeBSD__) || defined(__OpenBSD__)
#include <pthread_np.h>
#else
#include <pthread.h>
#endif
#include <sched.h>
#endif
#ifndef _WIN32
#include <unistd.h>
#endif

#ifdef __FreeBSD__
#define cpu_set_t cpuset_t
#endif

namespace Common {

#ifdef _WIN32

void SetCurrentThreadPriority(ThreadPriority new_priority) {
    auto handle = GetCurrentThread();
    int windows_priority = 0;
    switch (new_priority) {
    case ThreadPriority::Low:
        windows_priority = THREAD_PRIORITY_BELOW_NORMAL;
        break;
    case ThreadPriority::Normal:
        windows_priority = THREAD_PRIORITY_NORMAL;
        break;
    case ThreadPriority::High:
        windows_priority = THREAD_PRIORITY_ABOVE_NORMAL;
        break;
    case ThreadPriority::VeryHigh:
        windows_priority = THREAD_PRIORITY_HIGHEST;
        break;
    case ThreadPriority::Critical:
        windows_priority = THREAD_PRIORITY_TIME_CRITICAL;
        break;
    default:
        windows_priority = THREAD_PRIORITY_NORMAL;
        break;
    }
    SetThreadPriority(handle, windows_priority);
}

#else

void SetCurrentThreadPriority(ThreadPriority new_priority) {
    pthread_t this_thread = pthread_self();

    const auto scheduling_type = SCHED_OTHER;
    s32 max_prio = sched_get_priority_max(scheduling_type);
    s32 min_prio = sched_get_priority_min(scheduling_type);
    u32 level = std::max(static_cast<u32>(new_priority) + 1, 4U);

    struct sched_param params;
    if (max_prio > min_prio) {
        params.sched_priority = min_prio + ((max_prio - min_prio) * level) / 4;
    } else {
        params.sched_priority = min_prio - ((min_prio - max_prio) * level) / 4;
    }

    pthread_setschedparam(this_thread, scheduling_type, &params);
}

#endif

#ifdef _MSC_VER

// Sets the debugger-visible name of the current thread.
void SetCurrentThreadName(const char* name) {
    SetThreadDescription(GetCurrentThread(), UTF8ToUTF16W(name).data());
}

#else // !MSVC_VER, so must be POSIX threads

// MinGW with the POSIX threading model does not support pthread_setname_np
#if !defined(_WIN32) || defined(_MSC_VER)
void SetCurrentThreadName(const char* name) {
#ifdef __APPLE__
    pthread_setname_np(name);
#elif defined(__Bitrig__) || defined(__DragonFly__) || defined(__FreeBSD__) || defined(__OpenBSD__)
    pthread_set_name_np(pthread_self(), name);
#elif defined(__NetBSD__)
    pthread_setname_np(pthread_self(), "%s", (void*)name);
#elif defined(__linux__)
    // Linux limits thread names to 15 characters and will outright reject any
    // attempt to set a longer name with ERANGE.
    std::string truncated(name, std::min(strlen(name), static_cast<std::size_t>(15)));
    if (int e = pthread_setname_np(pthread_self(), truncated.c_str())) {
        errno = e;
        LOG_ERROR(Common, "Failed to set thread name to '{}': {}", truncated, GetLastErrorMsg());
    }
#else
    pthread_setname_np(pthread_self(), name);
#endif
}
#endif

#if defined(_WIN32)
void SetCurrentThreadName(const char*) {
    // Do Nothing on MingW
}
#endif

#endif

#if defined(__linux__) && !defined(__ANDROID__)
namespace {

struct CpuTopology {
    bool heterogeneous{false};
    bool has_default_mask{false};
    cpu_set_t default_mask{};
    cpu_set_t prime_mask{};
    cpu_set_t mid_big_mask{};
    int prime_count{0};
    int mid_big_count{0};
    int max_cap{0};
};

const CpuTopology& GetCpuTopology() {
    static const CpuTopology topo = [] {
        CpuTopology result{};
        CPU_ZERO(&result.default_mask);
        CPU_ZERO(&result.prime_mask);
        CPU_ZERO(&result.mid_big_mask);

        if (sched_getaffinity(0, sizeof(result.default_mask), &result.default_mask) == 0) {
            result.has_default_mask = true;
        }

        std::vector<std::pair<int, int>> cpu_caps;
        int min_cap = std::numeric_limits<int>::max();
        int max_cap = 0;
        std::error_code ec;
        for (const auto& entry :
             std::filesystem::directory_iterator("/sys/devices/system/cpu", ec)) {
            const auto name = entry.path().filename().string();
            if (name.rfind("cpu", 0) != 0 || name.size() <= 3 ||
                !std::isdigit(static_cast<unsigned char>(name[3]))) {
                continue;
            }
            std::ifstream f(entry.path() / "cpu_capacity");
            int cap = 0;
            if (f >> cap && cap > 0) {
                const int cpu_id = std::stoi(name.substr(3));
                if (cpu_id >= 0 && cpu_id < CPU_SETSIZE) {
                    cpu_caps.emplace_back(cpu_id, cap);
                    min_cap = std::min(min_cap, cap);
                    max_cap = std::max(max_cap, cap);
                }
            }
        }

        if (max_cap <= 0 || min_cap * 4 >= max_cap * 3) {
            return result;
        }

        result.heterogeneous = true;
        result.max_cap = max_cap;

        int distinct_prime = 0;
        int distinct_mid = 0;
        for (const auto& [cpu_id, cap] : cpu_caps) {
            if (cap * 10 >= max_cap * 9) {
                distinct_prime++;
            } else if (cap * 2 > max_cap) {
                distinct_mid++;
            }
        }
        const bool has_split_tiers = distinct_prime > 0 && distinct_mid > 0;

        for (const auto& [cpu_id, cap] : cpu_caps) {
            const bool is_prime =
                has_split_tiers ? (cap * 10 >= max_cap * 9) : (cap * 2 > max_cap);
            const bool is_mid_big =
                has_split_tiers ? (cap * 2 > max_cap && cap * 10 < max_cap * 9)
                                : (cap * 2 > max_cap);
            if (is_prime) {
                CPU_SET(cpu_id, &result.prime_mask);
                result.prime_count++;
            }
            if (is_mid_big) {
                CPU_SET(cpu_id, &result.mid_big_mask);
                result.mid_big_count++;
            }
        }

        LOG_INFO(Common,
                 "Detected heterogeneous CPUs (max_cap={}): {} prime, {} mid-big cores",
                 max_cap, result.prime_count, result.mid_big_count);
        return result;
    }();
    return topo;
}

#ifdef SYS_sched_setattr
struct LinuxSchedAttr {
    u32 size;
    u32 sched_policy;
    u64 sched_flags;
    s32 sched_nice;
    u32 sched_priority;
    u64 sched_runtime;
    u64 sched_deadline;
    u64 sched_period;
    u32 sched_util_min;
    u32 sched_util_max;
};

bool GetThreadUtilMin(u32& out_util_min) {
    LinuxSchedAttr attr{};
    attr.size = sizeof(attr);
    if (syscall(SYS_sched_getattr, 0, &attr, sizeof(attr), 0) != 0) {
        return false;
    }
    out_util_min = attr.sched_util_min;
    return true;
}

void ApplyThreadUtilMin(u32 util_min) {
    LinuxSchedAttr attr{};
    attr.size = sizeof(attr);
    if (syscall(SYS_sched_getattr, 0, &attr, sizeof(attr), 0) == 0) {
        constexpr u64 FLAG_KEEP_POLICY = 0x08;
        constexpr u64 FLAG_KEEP_PARAMS = 0x10;
        constexpr u64 FLAG_UTIL_CLAMP_MIN = 0x20;
        attr.sched_flags = FLAG_KEEP_POLICY | FLAG_KEEP_PARAMS | FLAG_UTIL_CLAMP_MIN;
        attr.sched_util_min = util_min;
        syscall(SYS_sched_setattr, 0, &attr, 0);
    }
}
#endif

} // namespace
#endif

void PinCurrentThreadToCpuTier(CpuTier tier) {
#if defined(__linux__) && !defined(__ANDROID__)
    const CpuTopology& topo = GetCpuTopology();
    if (!topo.heterogeneous) {
        return;
    }

    const cpu_set_t& mask = tier == CpuTier::Prime ? topo.prime_mask : topo.mid_big_mask;
    const int count = tier == CpuTier::Prime ? topo.prime_count : topo.mid_big_count;
    if (count > 0 && sched_setaffinity(0, sizeof(mask), &mask) != 0) {
        LOG_WARNING(Common, "Failed to pin thread to CPU tier {}: {}", static_cast<u32>(tier),
                    GetLastErrorMsg());
    }
#else
    (void)tier;
#endif
}

void ResetCurrentThreadAffinityToDefault() {
#if defined(__linux__) && !defined(__ANDROID__)
    const CpuTopology& topo = GetCpuTopology();
    if (topo.heterogeneous && topo.has_default_mask) {
        sched_setaffinity(0, sizeof(topo.default_mask), &topo.default_mask);
    }
#ifdef SYS_sched_setattr
    ApplyThreadUtilMin(0);
#endif
#endif
}

void SetCurrentThreadUtilMin(u32 util_min) {
#if defined(__linux__) && !defined(__ANDROID__) && defined(SYS_sched_setattr)
    ApplyThreadUtilMin(util_min);
#else
    (void)util_min;
#endif
}

ScopedDefaultCpuAffinity::ScopedDefaultCpuAffinity() {
#if defined(__linux__) && !defined(__ANDROID__)
    const CpuTopology& topo = GetCpuTopology();
    if (topo.heterogeneous && topo.has_default_mask) {
        if (sched_getaffinity(0, sizeof(saved_mask), &saved_mask) == 0 &&
            !CPU_EQUAL(&saved_mask, &topo.default_mask)) {
            if (sched_setaffinity(0, sizeof(topo.default_mask), &topo.default_mask) == 0) {
                restore_mask = true;
            }
        }
    }
#ifdef SYS_sched_setattr
    if (GetThreadUtilMin(saved_util_min) && saved_util_min > 0) {
        ApplyThreadUtilMin(0);
        restore_util_min = true;
    }
#endif
#endif
}

ScopedDefaultCpuAffinity::~ScopedDefaultCpuAffinity() {
#if defined(__linux__) && !defined(__ANDROID__)
    if (restore_mask) {
        sched_setaffinity(0, sizeof(saved_mask), &saved_mask);
    }
#ifdef SYS_sched_setattr
    if (restore_util_min) {
        ApplyThreadUtilMin(saved_util_min);
    }
#endif
#endif
}

} // namespace Common
