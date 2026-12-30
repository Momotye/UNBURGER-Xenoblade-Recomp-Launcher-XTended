// SPDX-License-Identifier: GPL-3.0-or-later
// The starvation guard (src/kernel/starvation_guard.cpp): a guest thread in the lowest priority band that the host leaves
// ready on its pinned processor, because ordinary programs keep that processor busy, gets a time slice at top priority now and then.
// Guest threads never run CHECK: results go through atomics and the test thread checks after the join.
#ifdef _WIN32
#include <windows.h>
#else
#include "nxrt/win_compat.h"
#endif

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>
#ifndef _WIN32
#include <sched.h>
#include <sys/resource.h>
#include <sys/types.h>
#endif

#include "nxrt/abi.h"
#include "nxrt/config.h"
#include "nxrt/dispatch.h"
#include "nxrt/kernel.h"
#include "nxrt/memory.h"
#include "nxrt/svc.h"
#include "test_framework.h"

NXTEST_GROUP(kernel_starvation)

namespace k = nxrt::kernel;

namespace {

std::atomic<bool> g_stop{false};
std::atomic<uint64_t> g_work{0};

#ifndef _WIN32
std::atomic<int> g_ordinary_nice{0};
std::atomic<int> g_guest_target_nice{0};
std::atomic<int> g_guest_nice_before{999};
std::atomic<int> g_guest_nice_after{999};
std::atomic<bool> g_guest_affinity_ok{false};
std::atomic<bool> g_guest_ready{false};
std::atomic<int> g_guest_prep_error{0};
std::atomic<int> g_hogs_ready{0};
std::atomic<int> g_hog_prep_error{0};
std::atomic<int> g_hog_nice_min{999};
std::atomic<int> g_hog_nice_max{-999};
std::atomic<uint64_t> g_host_mask{0};

void set_first_error(std::atomic<int>& slot, int code) {
    int expected = 0;
    slot.compare_exchange_strong(expected, code);
}

bool read_nice(int& nice) {
    errno = 0;
    const int value = getpriority(PRIO_PROCESS, 0);
    if (value == -1 && errno != 0) return false;
    nice = value;
    return true;
}

bool affinity_matches(DWORD_PTR mask) {
    cpu_set_t set;
    CPU_ZERO(&set);
    if (sched_getaffinity(0, sizeof set, &set) != 0) return false;
    int count = 0;
    int only = -1;
    for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
        if (CPU_ISSET(cpu, &set)) {
            ++count;
            only = cpu;
        }
    }
    constexpr int kMaskBits = static_cast<int>(sizeof(DWORD_PTR) * 8);
    return count == 1 && only >= 0 && only < kMaskBits && mask == (static_cast<DWORD_PTR>(1) << only);
}

void note_hog_nice(int nice) {
    int cur = g_hog_nice_min.load(std::memory_order_relaxed);
    while (nice < cur && !g_hog_nice_min.compare_exchange_weak(cur, nice, std::memory_order_relaxed)) {}
    cur = g_hog_nice_max.load(std::memory_order_relaxed);
    while (nice > cur && !g_hog_nice_max.compare_exchange_weak(cur, nice, std::memory_order_relaxed)) {}
}

bool prepare_guest_thread() {
    const DWORD_PTR mask = static_cast<DWORD_PTR>(g_host_mask.load(std::memory_order_acquire));
    const bool affinity_ok = affinity_matches(mask);
    g_guest_affinity_ok.store(affinity_ok, std::memory_order_release);
    if (!affinity_ok) {
        set_first_error(g_guest_prep_error, 1);
        return false;
    }
    int before = 0;
    if (!read_nice(before)) {
        set_first_error(g_guest_prep_error, 2);
        return false;
    }
    g_guest_nice_before.store(before, std::memory_order_release);
    const int baseline = g_ordinary_nice.load(std::memory_order_acquire);
    // Add 10 nice levels to the ordinary baseline (lower priority), cap at the Linux maximum of 19,
    // and never choose a value below the guest's current nice, which would raise its priority.
    const int target = std::max(before, std::min(19, baseline + 10));
    g_guest_target_nice.store(target, std::memory_order_release);
    if (target <= baseline) {
        set_first_error(g_guest_prep_error, 3);
        return false;
    }
    if (setpriority(PRIO_PROCESS, 0, target) != 0) {
        set_first_error(g_guest_prep_error, 4);
        return false;
    }
    int after = 0;
    if (!read_nice(after)) {
        set_first_error(g_guest_prep_error, 5);
        return false;
    }
    g_guest_nice_after.store(after, std::memory_order_release);
    if (after != target || after <= baseline || after < before) {
        set_first_error(g_guest_prep_error, 6);
        return false;
    }
    return true;
}

const char* hog_error_text(int code) {
    switch (code) {
        case 1: return "SetThreadAffinityMask failed";
        case 2: return "the actual CPU affinity did not match the single host mask";
        case 3: return "getpriority failed";
        case 4: return "the hog nice value did not match the inherited ordinary baseline";
        default: return "none";
    }
}

const char* guest_error_text(int code) {
    switch (code) {
        case 1: return "the guest CPU affinity did not match the single host mask";
        case 2: return "getpriority failed before lowering priority";
        case 3: return "no nice value below the ordinary baseline is available";
        case 4: return "setpriority failed";
        case 5: return "getpriority failed after lowering priority";
        case 6: return "the guest nice value was not the requested lower priority";
        default: return "none";
    }
}

std::string hog_precondition_detail(int baseline, DWORD_PTR mask) {
    char buf[512];
    std::snprintf(buf, sizeof buf,
                  "starvation precondition failed: hogs ready %d/6, error %d (%s), host mask 0x%llx, inherited nice %d, hog nice range %d..%d",
                  g_hogs_ready.load(std::memory_order_acquire), g_hog_prep_error.load(std::memory_order_acquire),
                  hog_error_text(g_hog_prep_error.load(std::memory_order_acquire)),
                  static_cast<unsigned long long>(mask), baseline,
                  g_hog_nice_min.load(std::memory_order_acquire), g_hog_nice_max.load(std::memory_order_acquire));
    return buf;
}

std::string guest_precondition_detail(int baseline, DWORD_PTR mask) {
    char buf[640];
    std::snprintf(buf, sizeof buf,
                  "starvation precondition failed: guest ready=%s, error %d (%s), host mask 0x%llx, ordinary nice %d, guest nice %d -> %d (target %d), affinity ok=%s, hog nice range %d..%d, hog error %d",
                  g_guest_ready.load(std::memory_order_acquire) ? "yes" : "no",
                  g_guest_prep_error.load(std::memory_order_acquire),
                  guest_error_text(g_guest_prep_error.load(std::memory_order_acquire)),
                  static_cast<unsigned long long>(mask), baseline,
                  g_guest_nice_before.load(std::memory_order_acquire),
                  g_guest_nice_after.load(std::memory_order_acquire),
                  g_guest_target_nice.load(std::memory_order_acquire),
                  g_guest_affinity_ok.load(std::memory_order_acquire) ? "yes" : "no",
                  g_hog_nice_min.load(std::memory_order_acquire), g_hog_nice_max.load(std::memory_order_acquire),
                  g_hog_prep_error.load(std::memory_order_acquire));
    return buf;
}
#endif

void spinning_guest(::Ctx*) {
#ifndef _WIN32
    const bool prepared = prepare_guest_thread();
    g_guest_ready.store(true, std::memory_order_release);
    if (!prepared) return;
#endif
    while (!g_stop.load(std::memory_order_relaxed)) g_work.fetch_add(1, std::memory_order_relaxed);
}

uint64_t cpu_ms(HANDLE h) {
    FILETIME c, e, kt, ut;
    if (!GetThreadTimes(h, &c, &e, &kt, &ut)) return 0;
    auto to_ms = [](const FILETIME& f) { return ((static_cast<uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime) / 10000; };
    return to_ms(kt) + to_ms(ut);
}

void begin() {
    k::kernel_reset();
    nxrt::fn_clear();
    nxrt::svc_init();
    nxrt::mem::shutdown();
    nxrt::mem::init();
    nxrt::config_clear();
    g_stop = false;
    g_work = 0;
#ifndef _WIN32
    g_ordinary_nice = 0;
    g_guest_target_nice = 0;
    g_guest_nice_before = 999;
    g_guest_nice_after = 999;
    g_guest_affinity_ok = false;
    g_guest_ready = false;
    g_guest_prep_error = 0;
    g_hogs_ready = 0;
    g_hog_prep_error = 0;
    g_hog_nice_min = 999;
    g_hog_nice_max = -999;
    g_host_mask = 0;
#endif
}

}  // namespace

NXTEST(boosts_a_lowest_band_thread_that_other_programs_starve) {
    begin();
    nxrt::config_set("sched", "affinity", "strict");   // the pinned placement of [sched] affinity = strict
    k::sched_reset_for_tests();
    const k::SchedInfo si = k::sched_info();
    if (!si.active) {
        nxtest::skip("the console core model is off on this machine");
        return;
    }
#ifndef _WIN32
    // THREAD_PRIORITY_LOWEST is an absolute nice value of 5 on Linux, while ordinary threads inherit
    // the process nice value. The guest lowers its own priority after thread_start has applied its
    // placement; the test verifies the effective affinity and priority before measuring.
    int baseline_nice = 0;
    if (!read_nice(baseline_nice)) {
        k::kernel_reset();
        CHECK_MSG(false, "starvation precondition failed: cannot read the test thread's nice value");
        return;
    }
    g_ordinary_nice.store(baseline_nice, std::memory_order_release);
    g_host_mask.store(static_cast<uint64_t>(si.host_masks[0]), std::memory_order_release);
#endif
    const DWORD_PTR mask = static_cast<DWORD_PTR>(si.host_masks[0]);
    k::ThreadParams p;
    p.entry = 0x7100010000ull;
    nxrt::fn_register(p.entry, spinning_guest);
    p.stack_top = 0x7C00100000ull;
    p.prio = 59;                                   // nn::os 31: the lowest band
    p.core = 0;
    p.name = "starved";
    const uint32_t h = k::thread_create(p);
    REQUIRE(h != 0);
    // Six ordinary-priority spinners on the thread's processor, as a build or another program would be.
    std::vector<std::thread> hogs;
    std::atomic<bool> hogs_stop{false};
    for (int i = 0; i < 6; i++)
        hogs.emplace_back([&] {
#ifndef _WIN32
            if (!SetThreadAffinityMask(GetCurrentThread(), mask)) {
                set_first_error(g_hog_prep_error, 1);
            } else if (!affinity_matches(mask)) {
                set_first_error(g_hog_prep_error, 2);
            }
            int hog_nice = 0;
            if (!read_nice(hog_nice)) {
                set_first_error(g_hog_prep_error, 3);
            } else {
                note_hog_nice(hog_nice);
                if (hog_nice != baseline_nice) set_first_error(g_hog_prep_error, 4);
            }
            g_hogs_ready.fetch_add(1, std::memory_order_release);
#else
            SetThreadAffinityMask(GetCurrentThread(), mask);
#endif
            volatile uint64_t x = 0;
            while (!hogs_stop.load(std::memory_order_relaxed)) x += 1;
        });
    auto stop_workers = [&] {
        g_stop = true;
        hogs_stop = true;
        for (auto& th : hogs)
            if (th.joinable()) th.join();
    };
#ifndef _WIN32
    for (int i = 0; i < 200 && g_hogs_ready.load(std::memory_order_acquire) < 6 &&
                    g_hog_prep_error.load(std::memory_order_acquire) == 0;
         ++i)
        Sleep(10);
    if (g_hogs_ready.load(std::memory_order_acquire) != 6 || g_hog_prep_error.load(std::memory_order_acquire) != 0) {
        const std::string detail = hog_precondition_detail(baseline_nice, mask);
        stop_workers();
        k::kernel_reset();
        CHECK_MSG(false, detail);
        return;
    }
#endif
    Sleep(200);
    const uint32_t start_result = k::thread_start(h);
    if (start_result != k::kOk) {
        const std::string detail = "thread_start failed for the guest thread: status " + std::to_string(start_result);
        stop_workers();
        k::kernel_reset();
        CHECK_MSG(false, detail);
        return;
    }
    auto t = k::handle_as<k::KThread>(h);
    HANDLE host = static_cast<HANDLE>(t->host_handle);
#ifndef _WIN32
    for (int i = 0; i < 200 && !g_guest_ready.load(std::memory_order_acquire); ++i) Sleep(10);
    if (!g_guest_ready.load(std::memory_order_acquire) || g_guest_prep_error.load(std::memory_order_acquire) != 0) {
        const std::string detail = guest_precondition_detail(baseline_nice, mask);
        stop_workers();
        k::kernel_reset();
        CHECK_MSG(false, detail);
        return;
    }
#endif
    Sleep(3000);
    const uint64_t without = cpu_ms(host);               // no guard yet: the hogs outrank the lowest band
    const uint64_t boosts0 = k::starvation_boosts();
    k::starvation_guard_start();
    Sleep(4000);
    const uint64_t with = cpu_ms(host) - without;
    const uint64_t boosts = k::starvation_boosts() - boosts0;
    stop_workers();
    k::starvation_guard_stop();
    k::kernel_reset();
    std::printf("    the starved thread used %llu ms of CPU in 3 s without the guard and %llu ms in 4 s with it (%llu boosts)\n", static_cast<unsigned long long>(without),
                static_cast<unsigned long long>(with), static_cast<unsigned long long>(boosts));
#ifndef _WIN32
    std::printf("    Linux scheduling: host mask 0x%llx, ordinary nice %d, guest nice %d -> %d (target %d), hog nice range %d..%d\n",
                static_cast<unsigned long long>(mask), baseline_nice,
                g_guest_nice_before.load(std::memory_order_acquire), g_guest_nice_after.load(std::memory_order_acquire),
                g_guest_target_nice.load(std::memory_order_acquire),
                g_hog_nice_min.load(std::memory_order_acquire), g_hog_nice_max.load(std::memory_order_acquire));
#endif
    // Linux CFS is proportional rather than strict-priority: even below the hogs the guest still receives some CPU.
    // The limit leaves most of the window without the processor and keeps the check independent of the host's load.
    CHECK_MSG(without < 1500, "the hogs did not starve the thread: the test setup does not show the problem");
    CHECK_MSG(boosts > 0, "the guard never boosted the starved thread");
    CHECK_MSG(with >= 800, "the starved thread got under 800 ms of CPU in 4 s with the guard: it does not keep the thread moving");
}
