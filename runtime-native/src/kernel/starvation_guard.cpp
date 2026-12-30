// SPDX-License-Identifier: GPL-3.0-or-later
// Aging for guest threads that the host scheduler leaves ready but never runs.
//
// The console core model pins every guest thread to one host processor and maps the HOS priorities onto six Windows bands with the wake-up
// boost off (kernel/sched.cpp). That keeps the console's strict priority order, and it has a price on a shared PC:
// the lowest bands rank at or below ordinary programs, so while a build or another program keeps the pinned processor busy, a thread in
// those bands stays ready and gets no time. The resource loader sits in the lowest band: with a normal-priority load on its processor the
// game's load never finishes (the frames keep coming, the loader sits in its decompress loop) and a scripted run reports a "hang".
// Windows' own remedy, a boost to 15 for two time slices once a thread has waited four seconds, is too slow for that.
//
// This guard asks the system which of our threads are in the Ready state (NtQuerySystemInformation: thread state and context-switch count).
// On Linux the same records come from /proc, and a ready sample alone is not enough: a presenting thread is runnable while it records
// and asleep between frames, and a slow /proc walk can sample it on the same side of that cycle every time. There the guard accepts
// either a completed schedstat runqueue-delay increase over the window or a fully valid window of ready samples with no CPU, schedstat
// slice or context-switch progress; missing or malformed counters do not qualify, and the guard uses the CPU-time fallback only when
// schedstat is unavailable. A guest thread that was ready at several polls in a row without a single context switch in between
// (or, on Linux, with that wait evidence) gets Windows' top normal priority for 450 ms (and its yields stop handing the processor over,
// which cost it most of a boost: a yield gives a time slice to any ready thread, a lower priority one included), then goes back to its band.
// Healthy runs never starve for that long, so nothing changes for them: it is an escape from starvation, not a second scheduler. Under
// [sched] affinity = strict the boost also widens the thread's affinity to the whole processor pool for its length: a higher priority alone
// does not help a thread pinned to a processor that another thread at the top normal priority (the highest band is 15 in the high priority
// class, the same as the boost) or DPC work holds; any idle processor does. Config: [sched] starvation_guard (default on),
// [sched] starvation_ms (default 100, time a thread must have been ready and unscheduled before it is boosted),
// [sched] starvation_poll_ms (default 50).
#ifdef _WIN32
#include <windows.h>
#else
#include "nxrt/win_compat.h"
#endif

#include <atomic>
#include <chrono>
#include <algorithm>
#include <condition_variable>
#include <cstddef>
#include <cstdio>
#include <deque>
#include <string>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "nxrt/config.h"
#include "nxrt/diag.h"
#include "nxrt/gauge.h"
#include "nxrt/kernel.h"
#include "nxrt/log.h"
#include "starvation_guard_internal.h"
#include "starvation_wait.h"

namespace nxrt::kernel {
namespace {
namespace swait = nxrt::kernel::starvation_wait;

// Linux-only named overlays on fields the Windows consumers do not read; record layout and Windows ABI stay unchanged.
union ThreadStartField {
    PVOID start_address;
    uint64_t linux_runtime_ns;
};
struct ThreadPriorityFields {
    LONG priority;
    LONG base_priority;
};
union ThreadPrioritySlot {
    ThreadPriorityFields windows;
    uint64_t linux_slices;
};

// The parts of the NtQuerySystemInformation(SystemProcessInformation) records that are used (stable since Windows Vista, x64 layout).
struct ThreadRec {
    LARGE_INTEGER kernel_time, user_time, create_time;   // Linux: original tick CPU times; create_time=starttime ticks
    ULONG wait_time;      // Linux: cumulative runqueue delay in ms (schedstat); UINT32_MAX when unavailable
    ThreadStartField start;   // Linux overlay: schedstat runtime ns in start.linux_runtime_ns
    PVOID unique_process, unique_thread;
    ThreadPrioritySlot priority_fields;   // Linux overlay: schedstat slices in priority_fields.linux_slices
    ULONG context_switches, thread_state, wait_reason;   // Linux: valid totals/flags set by the compat snapshot
};
static_assert(sizeof(ThreadRec) == 0x50, "SYSTEM_THREAD_INFORMATION");
static_assert(sizeof(ThreadStartField) == 8, "Linux start overlay size");
static_assert(sizeof(ThreadPriorityFields) == 8, "priority field pair size");
static_assert(sizeof(ThreadPrioritySlot) == 8, "Linux priority overlay size");
static_assert(offsetof(ThreadRec, start) == 0x20, "SYSTEM_THREAD_INFORMATION start address offset");
static_assert(offsetof(ThreadRec, priority_fields) == 0x38, "SYSTEM_THREAD_INFORMATION priority offset");
struct ProcRec {
    ULONG next_entry_offset, number_of_threads;
    uint8_t body[0x100 - 8];       // the rest of SYSTEM_PROCESS_INFORMATION up to the thread array
};
static_assert(sizeof(ProcRec) == 0x100, "SYSTEM_PROCESS_INFORMATION");
constexpr ULONG kStateReady = 1;
constexpr ULONG kStateStandby = 3;
constexpr int kSystemProcessInformation = 5;

using NtQuery = LONG(NTAPI*)(ULONG, PVOID, ULONG, PULONG);

struct Guard {
    std::mutex m;
    std::condition_variable cv;
    std::thread th;
    bool stop = false;
    std::atomic<uint64_t> boosts{0};
};

Guard& guard() {
    static Guard* g = new Guard;     // never destroyed: a joinable thread must not die with the static
    return *g;
}

struct Seen {
    ULONG switches = 0;
    int ready_polls = 0;
    BoostState boost;
};
constexpr int kBoostMs = 450;      // a boost lasts this long (rounded up to whole polls)

// CPU time (100 ns units) of every thread of this process and of every other process at one poll: the starvation diagnosis compares the
// poll at which the starved thread was first seen ready with the poll that boosts it, which names who had the processor meanwhile.
struct CpuSnap {
    std::unordered_map<uint32_t, swait::Sample> threads;      // host tid -> validated Linux sample
    std::unordered_map<uint64_t, uint64_t> procs;             // pid -> kernel + user time (other processes)
    std::unordered_map<uint64_t, std::wstring> names;         // pid -> image name
};

const char* band_name(int host_prio) {
    switch (host_prio) {
        case THREAD_PRIORITY_TIME_CRITICAL: return "time critical";
        case THREAD_PRIORITY_HIGHEST: return "highest";
        case THREAD_PRIORITY_ABOVE_NORMAL: return "above normal";
        case THREAD_PRIORITY_NORMAL: return "normal";
        case THREAD_PRIORITY_BELOW_NORMAL: return "below normal";
        case THREAD_PRIORITY_LOWEST: return "lowest";
        default: return "?";
    }
}

// One line: the starved thread, its band and console cores, and the busiest threads of this process and the busiest other programs between
// the two snapshots (ms of CPU). A starver of ours shows as a thread with about the whole window; none: another program or the system.
// The thread's host placement when it was found starved (before the boost changed it): affinity, ideal processor, the processor of its last SVC.
std::string placement(const KThread& t) {
    PROCESSOR_NUMBER pn{};
    char ideal[24] = "?";
    if (GetThreadIdealProcessorEx(static_cast<HANDLE>(t.host_handle), &pn)) std::snprintf(ideal, sizeof ideal, "%u:%u", pn.Group, pn.Number);
    char buf[128];
    std::snprintf(buf, sizeof buf, "host affinity 0x%llx, ideal processor %s, last ran on processor %d (at its last SVC)",
                  static_cast<unsigned long long>(t.host_affinity.load(std::memory_order_relaxed)), ideal, t.last_proc.load(std::memory_order_relaxed));
    return buf;
}

void log_starvation(const KThread& t, const std::string& where, int window_ms, int polls, const CpuSnap& a, const CpuSnap& b,
                    uint64_t boost_no) {
    std::unordered_map<uint32_t, std::string> names;
    for (const ThreadRecord& r : diag_threads()) names[r.host_tid] = r.name;
    std::vector<std::pair<uint64_t, uint32_t>> mine;
    for (const auto& [tid, v] : b.threads) {
        auto it = a.threads.find(tid);
        const uint64_t d =
            (it != a.threads.end() && it->second.cpu_100ns <= v.cpu_100ns) ? v.cpu_100ns - it->second.cpu_100ns : 0;
        if (d) mine.emplace_back(d, tid);
    }
    std::sort(mine.begin(), mine.end(), [](const auto& x, const auto& y) { return x.first > y.first; });
    std::vector<std::pair<uint64_t, uint64_t>> procs;
    for (const auto& [pid, v] : b.procs) {
        auto it = a.procs.find(pid);
        if (it == a.procs.end() || it->second > v) continue;
        if (v - it->second) procs.emplace_back(v - it->second, pid);
    }
    std::sort(procs.begin(), procs.end(), [](const auto& x, const auto& y) { return x.first > y.first; });
    std::string busy, other;
    char buf[160];
    for (size_t i = 0; i < mine.size() && i < 5; i++) {
        auto it = names.find(mine[i].second);
        const std::string n = it != names.end() ? it->second : "host thread " + std::to_string(mine[i].second);
        std::snprintf(buf, sizeof buf, "%s%s %.0f", busy.empty() ? "" : ", ", n.c_str(), static_cast<double>(mine[i].first) / 10000.0);
        busy += buf;
    }
    for (size_t i = 0; i < procs.size() && i < 3; i++) {
        std::string n;
        auto it = b.names.find(procs[i].second);
        if (it != b.names.end())
            for (wchar_t c : it->second) n += c < 128 ? static_cast<char>(c) : '?';
        if (n.empty()) n = procs[i].second == 0 ? "idle" : "pid " + std::to_string(procs[i].second);
        std::snprintf(buf, sizeof buf, "%s%s %.0f", other.empty() ? "" : ", ", n.c_str(), static_cast<double>(procs[i].first) / 10000.0);
        other += buf;
    }
    NXLOG_W("sched", "starved: %s (console cores 0x%llx, band %s; %s) was ready throughout the nominal %d ms sampled window (%d polls): "
            "boosted for nominal %d ms (boost %llu). CPU ms in that window: busiest threads of this process: %s; busiest other processes: %s",
            t.name.c_str(), static_cast<unsigned long long>(t.core_mask), band_name(sched_host_priority(t.prio)), where.c_str(), window_ms, polls,
            kBoostMs, static_cast<unsigned long long>(boost_no), busy.empty() ? "none" : busy.c_str(), other.empty() ? "none" : other.c_str());
}

void loop(Guard* g, int poll_ms, int need_polls) {
    log_set_thread_name("starve-guard");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);        // it must run when everything else is starved
    NtQuery nt_query = reinterpret_cast<NtQuery>(GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQuerySystemInformation"));
    if (!nt_query) return;
    std::vector<uint8_t> buf(1 << 20);
    std::unordered_map<uint64_t, Seen> seen;       // by KThread::id, so a recycled host tid cannot inherit old boost state
    const uint32_t pid = GetCurrentProcessId();
    const int boost_polls = std::max(1, (kBoostMs + poll_ms - 1) / poll_ms);
    std::deque<CpuSnap> hist;                      // the last need_polls snapshots, oldest first
    ULONGLONG last_line = 0;
    uint64_t quiet = 0;                            // boosts not logged since the last line (at most one line per second)
    for (;;) {
        {
            std::unique_lock<std::mutex> lk(g->m);
            if (g->cv.wait_for(lk, std::chrono::milliseconds(poll_ms), [g] { return g->stop; })) return;
        }
        ULONG need = 0;
        LONG st = nt_query(kSystemProcessInformation, buf.data(), static_cast<ULONG>(buf.size()), &need);
        if (st < 0) {
            if (need > buf.size()) buf.resize(need + (need >> 3));
            continue;
        }
        const ThreadRec* mine = nullptr;
        ULONG nthreads = 0;
        CpuSnap snap;
        for (size_t off = 0;;) {
            const ProcRec* p = reinterpret_cast<const ProcRec*>(buf.data() + off);
            // UniqueProcessId sits at offset 0x50 of SYSTEM_PROCESS_INFORMATION on x64; UserTime 0x28, KernelTime 0x30, ImageName 0x38 (buffer at 0x40)
            const uint8_t* rec = buf.data() + off;
            const uint64_t ppid = *reinterpret_cast<const uint64_t*>(rec + 0x50);
            if (ppid == pid) {
                mine = reinterpret_cast<const ThreadRec*>(rec + sizeof(ProcRec));
                nthreads = p->number_of_threads;
            } else {
                snap.procs[ppid] = *reinterpret_cast<const uint64_t*>(rec + 0x28) + *reinterpret_cast<const uint64_t*>(rec + 0x30);
                const USHORT len = *reinterpret_cast<const USHORT*>(rec + 0x38);
                const wchar_t* nm = *reinterpret_cast<const wchar_t* const*>(rec + 0x40);
                if (nm && len) snap.names[ppid].assign(nm, len / sizeof(wchar_t));
            }
            if (!p->next_entry_offset) break;
            off += p->next_entry_offset;
        }
        if (!mine) continue;
        for (ULONG i = 0; i < nthreads; i++) {
            const ThreadRec& nt = mine[i];
            const uint32_t tid = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(nt.unique_thread));
            swait::Sample ts;
            ts.cpu_100ns = static_cast<uint64_t>(nt.kernel_time.QuadPart) + static_cast<uint64_t>(nt.user_time.QuadPart);
#ifndef _WIN32
            ts.valid = nt.wait_reason;
            ts.ready = nt.thread_state == kStateReady || nt.thread_state == kStateStandby;
            ts.identity = static_cast<uint64_t>(nt.create_time.QuadPart);
            ts.wait_ms = nt.wait_time;
            if (ts.valid & swait::kSchedstatValid) {
                ts.runtime_ns = nt.start.linux_runtime_ns;
                ts.slices = nt.priority_fields.linux_slices;
            }
            ts.switches = (ts.valid & swait::kCtxtValid) ? static_cast<uint64_t>(nt.context_switches)
                                                         : swait::kContextSwitchesUnknown;
#else
            ts.ready = nt.thread_state == kStateReady || nt.thread_state == kStateStandby;
            ts.wait_ms = nt.wait_time;
#endif
            snap.threads[tid] = ts;
        }
        hist.push_back(std::move(snap));
        while (hist.size() > static_cast<size_t>(need_polls)) hist.pop_front();
        std::unordered_map<uint32_t, const ThreadRec*> by_tid;
        for (ULONG i = 0; i < nthreads; i++) by_tid[static_cast<uint32_t>(reinterpret_cast<uintptr_t>(mine[i].unique_thread))] = &mine[i];
        std::unordered_set<uint64_t> live_ids;
        for (const std::shared_ptr<KThread>& t : threads()) {
            const bool live = boost_thread_live(t->started, t->exited.load(std::memory_order_acquire), t->host_handle != nullptr, t->host_tid != 0);
            if (!live) {
                auto sit = seen.find(t->id);
                if (sit != seen.end()) {
                    sit->second.boost.boosted = false;
                    sit->second.boost.boost_polls = 0;
                    seen.erase(sit);
                }
                t->aged = false;
                continue;
            }
            live_ids.insert(t->id);
            auto it = by_tid.find(t->host_tid);
            Seen& s = seen[t->id];
            if (it == by_tid.end()) {
                restore_boost(s.boost, true, [&] { sched_apply(*t); }, [&] { t->aged = false; });
                s = Seen{};
                continue;
            }
            const ThreadRec& r = *it->second;
            const bool ready = r.thread_state == kStateReady || r.thread_state == kStateStandby;
#ifdef _WIN32
            if (ready && r.context_switches == s.switches) s.ready_polls++;
            else s.ready_polls = ready ? 1 : 0;
#else
            // Linux: a runnable thread is state R whether it is on a processor or only queued. The wait
            // decision below uses valid counters and requires a full window.
            if (ready) s.ready_polls++;
            else s.ready_polls = 0;
#endif
            s.switches = r.context_switches;
#ifdef _WIN32
            const bool starved_now = s.ready_polls >= need_polls;
#else
            // Linux: a ready sample alone is not enough. Accept a completed runqueue-delay
            // increase or a fully valid window with no CPU, slice or context-switch progress.
            // The helper applies the CPU-time fallback when schedstat is unavailable.
            bool starved_now = false;
            if (s.ready_polls >= need_polls && hist.size() >= static_cast<size_t>(need_polls)) {
                const auto sample_at = [&](size_t index) -> const swait::Sample* {
                    const CpuSnap& snap = hist[index];
                    const auto it = snap.threads.find(t->host_tid);
                    return it == snap.threads.end() ? nullptr : &it->second;
                };
                starved_now = swait::decide_samples(hist.size(), need_polls, poll_ms, sample_at) != swait::Decision::None;
            }
#endif
            HANDLE h = static_cast<HANDLE>(t->host_handle);
            if (s.boost.boosted) {                              // boosted: keep it for boost_polls polls, then back to its band
                if (++s.boost.boost_polls >= boost_polls) {
                    restore_boost(s.boost, true, [&] { sched_apply(*t); }, [&] { t->aged = false; });
                    s.ready_polls = 0;
                }
            } else if (starved_now) {
                const std::string where = placement(*t);
                const SchedInfo si = sched_info();
                if (si.active && si.pool) {                     // strict: any idle processor of the pool; soft: already the pool
                    SetThreadAffinityMask(h, static_cast<DWORD_PTR>(si.pool));
                    t->host_affinity.store(si.pool, std::memory_order_relaxed);
                }
                SetThreadPriority(h, THREAD_PRIORITY_TIME_CRITICAL);
                t->aged = true;                                 // its yields keep the processor while it is aged
                s.boost.boosted = true;
                s.boost.boost_polls = 0;
                const uint64_t n = ++g->boosts;
                const ULONGLONG now = GetTickCount64();
                if (now - last_line >= 1000) {          // every boost names its starver, at most one line per second
                    last_line = now;
                    if (quiet) NXLOG_W("sched", "(%llu more starvation boosts since the last line)", static_cast<unsigned long long>(quiet));
                    quiet = 0;
                    log_starvation(*t, where, static_cast<int>((hist.size() - 1) * poll_ms), static_cast<int>(hist.size()),
                                   hist.front(), hist.back(), n);
                } else {
                    ++quiet;
                }
            }
        }
        for (auto it = seen.begin(); it != seen.end();) {
            if (!live_ids.count(it->first)) it = seen.erase(it);
            else ++it;
        }
    }
}

}  // namespace

void starvation_guard_start() {
    if (!config_get_bool("sched", "starvation_guard", true)) {
        NXLOG_I("sched", "[sched] starvation_guard = 0: guest threads the host leaves ready are not aged");
        return;
    }
    Guard& g = guard();
    std::lock_guard<std::mutex> lk(g.m);
    if (g.th.joinable()) return;
    // A thread counts as starved when it was ready at `need` polls in a row and the host wait evidence qualifies: proven ready for
    // (need - 1) polls. The old 150 ms poll with two polls let a starved game thread sit 150..300 ms (the ~230 ms hitches of the p1 soak
    // line up with boosts of main and guest-89); a 50 ms poll and 100 ms catch it after 100..150 ms.
    const int ms = static_cast<int>(std::max<int64_t>(1, config_get_int("sched", "starvation_ms", 100)));
    const int poll = static_cast<int>(std::clamp<int64_t>(config_get_int("sched", "starvation_poll_ms", 50), 10, 1000));
    const int need = (ms + poll - 1) / poll + 1;
    g.stop = false;
    g.th = std::thread(loop, &g, poll, need);
    NXLOG_I("sched", "starvation guard on: a guest thread ready throughout a nominal %d ms poll window (polled every %d ms) is boosted to top priority on the whole processor pool for nominal %d ms",
            (need - 1) * poll, poll, kBoostMs);
}

void starvation_guard_stop() {
    Guard& g = guard();
    {
        std::lock_guard<std::mutex> lk(g.m);
        if (!g.th.joinable()) return;
        g.stop = true;
    }
    g.cv.notify_all();
    g.th.join();
    for (const std::shared_ptr<KThread>& t : threads()) {
        if (!t->aged.load(std::memory_order_acquire)) continue;
        const bool live = boost_thread_live(t->started, t->exited.load(std::memory_order_acquire), t->host_handle != nullptr, t->host_tid != 0);
        if (live) sched_apply(*t);
        t->aged = false;
    }
}

uint64_t starvation_boosts() { return guard().boosts.load(); }

namespace {
// Gauge (include/nxrt/gauge.h). The guard object is never destroyed (see guard()), so the callback stays valid through exit.
const bool g_gauge_boosts_registered = [] {
    nxrt::gauge_register("kernel.starvation_boosts", [] { return static_cast<int64_t>(starvation_boosts()); });
    nxrt::hitch_add_counter("starvation_boosts", []() -> uint64_t { return starvation_boosts(); });   // the hitch line: a slow frame that ended with a boost
    return true;
}();
}  // namespace

}  // namespace nxrt::kernel
