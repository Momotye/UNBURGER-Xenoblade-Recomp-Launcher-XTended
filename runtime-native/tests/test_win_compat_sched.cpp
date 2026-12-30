// SPDX-License-Identifier: GPL-3.0-or-later
// Linux thread-priority policy transitions (win_compat_internal.h) and the starvation guard's
// boost restoration helpers (starvation_guard_internal.h). The scheduler calls are emulated so
// these cases do not need real-time privileges or change host priorities.
#include "test_framework.h"

#include <cstdint>
#include <vector>

#ifndef _WIN32
#include "nxrt/win_compat.h"
#include "../src/core/win_compat_internal.h"

#include <pthread.h>
#include <sched.h>
#endif

#include "../src/kernel/starvation_guard_internal.h"

NXTEST_GROUP(win_compat_sched)

// Missing snapshots and guard stop restore only a live thread with a handle and tid; an exited or
// partial object must not be scheduled, while its boost state and aged marker are cleared.
NXTEST(guard_stop_missing_and_exit_restore_guards) {
    using namespace nxrt::kernel;
    CHECK(boost_thread_live(true, false, true, true));
    CHECK(!boost_thread_live(false, false, true, true));
    CHECK(!boost_thread_live(true, true, true, true));
    CHECK(!boost_thread_live(true, false, false, true));
    CHECK(!boost_thread_live(true, false, true, false));

    BoostState state;
    state.boosted = true;
    state.boost_polls = 4;
    int applies = 0;
    int clears = 0;
    CHECK(restore_boost(state, true, [&] { ++applies; }, [&] { ++clears; }));
    CHECK_EQ(applies, 1);
    CHECK_EQ(clears, 1);
    CHECK(!state.boosted);
    CHECK_EQ(state.boost_polls, 0);
    CHECK(!restore_boost(state, true, [&] { ++applies; }, [&] { ++clears; }));
    CHECK_EQ(applies, 1);

    BoostState dead;
    dead.boosted = true;
    dead.boost_polls = 3;
    applies = 0;
    clears = 0;
    CHECK(!restore_boost(dead, false, [&] { ++applies; }, [&] { ++clears; }));
    CHECK_EQ(applies, 0);
    CHECK_EQ(clears, 1);
    CHECK(!dead.boosted);
    CHECK_EQ(dead.boost_polls, 0);

    BoostState none;
    applies = 0;
    clears = 0;
    CHECK(!restore_boost(none, true, [&] { ++applies; }, [&] { ++clears; }));
    CHECK_EQ(applies, 0);
    CHECK_EQ(clears, 0);
}

#ifndef _WIN32
namespace {

struct FakeSched {
    int get_result = 0;
    int get_policy = SCHED_OTHER;
    int get_priority = 0;
    int fail_set_call = 0;   // 1-based set call that returns -1; 0 means every set succeeds
    int get_calls = 0;
    int set_calls = 0;
    int nice_calls = 0;
    std::vector<int> set_policy_seq;
    std::vector<int> set_priority_seq;
    std::vector<int> nice_seq;
};

int fake_get(void* ctx, pthread_t, int* policy, sched_param* sp) {
    FakeSched* f = static_cast<FakeSched*>(ctx);
    ++f->get_calls;
    if (f->get_result != 0) return f->get_result;
    *policy = f->get_policy;
    sp->sched_priority = f->get_priority;
    return 0;
}

int fake_set(void* ctx, pthread_t, int policy, const sched_param* sp) {
    FakeSched* f = static_cast<FakeSched*>(ctx);
    ++f->set_calls;
    f->set_policy_seq.push_back(policy);
    f->set_priority_seq.push_back(sp ? sp->sched_priority : -1);
    return f->fail_set_call && f->set_calls == f->fail_set_call ? -1 : 0;
}

int fake_nice(void* ctx, uint32_t, int nicev) {
    FakeSched* f = static_cast<FakeSched*>(ctx);
    ++f->nice_calls;
    f->nice_seq.push_back(nicev);
    return 0;
}

wc::SchedOps fake_ops(FakeSched& f) {
    wc::SchedOps ops;
    ops.ctx = &f;
    ops.get = fake_get;
    ops.set = fake_set;
    ops.nice = fake_nice;
    return ops;
}

}  // namespace

NXTEST(time_critical_promotes_then_restores_saved_policy) {
    FakeSched f;
    wc::SchedState state;
    const wc::SchedOps ops = fake_ops(f);
    wc::sched_apply_priority(state, ops, pthread_t{}, 42, false, THREAD_PRIORITY_TIME_CRITICAL);
    CHECK_EQ(f.get_calls, 1);
    CHECK_EQ(f.set_calls, 1);
    CHECK_EQ(f.set_policy_seq[0], static_cast<int>(SCHED_FIFO));
    CHECK_EQ(f.set_priority_seq[0], 1);
    CHECK_EQ(f.nice_calls, 0);
    CHECK(state.saved);
    CHECK_EQ(state.saved_policy, static_cast<int>(SCHED_OTHER));
    CHECK_EQ(state.saved_priority, 0);

    wc::sched_apply_priority(state, ops, pthread_t{}, 42, false, THREAD_PRIORITY_LOWEST);
    CHECK_EQ(f.get_calls, 1);
    CHECK_EQ(f.set_calls, 2);
    CHECK_EQ(f.set_policy_seq[1], static_cast<int>(SCHED_OTHER));
    CHECK_EQ(f.set_priority_seq[1], 0);
    CHECK_EQ(f.nice_calls, 1);
    CHECK_EQ(f.nice_seq[0], 5);
    CHECK(!state.saved);
}

NXTEST(denied_promotion_uses_nice_fallback_without_saved_policy) {
    FakeSched f;
    f.fail_set_call = 1;
    wc::SchedState state;
    const wc::SchedOps ops = fake_ops(f);
    wc::sched_apply_priority(state, ops, pthread_t{}, 42, false, THREAD_PRIORITY_TIME_CRITICAL);
    CHECK_EQ(f.get_calls, 1);
    CHECK_EQ(f.set_calls, 1);
    CHECK_EQ(f.nice_calls, 1);
    CHECK_EQ(f.nice_seq[0], -14);
    CHECK(!state.saved);

    wc::sched_apply_priority(state, ops, pthread_t{}, 42, false, THREAD_PRIORITY_LOWEST);
    CHECK_EQ(f.get_calls, 1);
    CHECK_EQ(f.set_calls, 1);
    CHECK_EQ(f.nice_calls, 2);
    CHECK_EQ(f.nice_seq[1], 5);
    CHECK(!state.saved);
}

NXTEST(denied_policy_query_falls_back_without_policy_change) {
    FakeSched f;
    f.get_result = -1;
    wc::SchedState state;
    const wc::SchedOps ops = fake_ops(f);
    wc::sched_apply_priority(state, ops, pthread_t{}, 42, false, THREAD_PRIORITY_TIME_CRITICAL);
    CHECK_EQ(f.get_calls, 1);
    CHECK_EQ(f.set_calls, 0);
    CHECK_EQ(f.nice_calls, 1);
    CHECK_EQ(f.nice_seq[0], -14);
    CHECK(!state.saved);
}

NXTEST(repeated_promotion_keeps_saved_original_policy) {
    FakeSched f;
    f.get_policy = SCHED_RR;
    f.get_priority = 20;
    wc::SchedState state;
    const wc::SchedOps ops = fake_ops(f);
    wc::sched_apply_priority(state, ops, pthread_t{}, 42, false, THREAD_PRIORITY_TIME_CRITICAL);
    CHECK_EQ(f.get_calls, 1);
    CHECK_EQ(f.set_calls, 1);
    CHECK(state.saved);
    CHECK_EQ(state.saved_policy, static_cast<int>(SCHED_RR));
    CHECK_EQ(state.saved_priority, 20);

    wc::sched_apply_priority(state, ops, pthread_t{}, 42, false, THREAD_PRIORITY_TIME_CRITICAL);
    CHECK_EQ(f.get_calls, 1);
    CHECK_EQ(f.set_calls, 2);
    CHECK_EQ(f.set_policy_seq[1], static_cast<int>(SCHED_FIFO));
    CHECK_EQ(f.set_priority_seq[1], 1);
    CHECK(state.saved);
    CHECK_EQ(state.saved_policy, static_cast<int>(SCHED_RR));
    CHECK_EQ(state.saved_priority, 20);

    wc::sched_apply_priority(state, ops, pthread_t{}, 42, false, THREAD_PRIORITY_LOWEST);
    CHECK_EQ(f.set_calls, 3);
    CHECK_EQ(f.set_policy_seq[2], static_cast<int>(SCHED_RR));
    CHECK_EQ(f.set_priority_seq[2], 20);
    CHECK_EQ(f.nice_calls, 1);
    CHECK_EQ(f.nice_seq[0], 5);
    CHECK(!state.saved);
}

NXTEST(existing_real_time_policy_is_preserved) {
    FakeSched f;
    f.get_policy = SCHED_FIFO;
    f.get_priority = 50;
    wc::SchedState state;
    const wc::SchedOps ops = fake_ops(f);
    wc::sched_apply_priority(state, ops, pthread_t{}, 42, false, THREAD_PRIORITY_LOWEST);
    CHECK_EQ(f.get_calls, 0);
    CHECK_EQ(f.set_calls, 0);
    CHECK_EQ(f.nice_calls, 1);
    CHECK_EQ(f.nice_seq[0], 5);
    CHECK(!state.saved);

    wc::sched_apply_priority(state, ops, pthread_t{}, 42, false, THREAD_PRIORITY_TIME_CRITICAL);
    CHECK_EQ(f.get_calls, 1);
    CHECK_EQ(f.set_calls, 1);
    CHECK(state.saved);
    CHECK_EQ(state.saved_policy, static_cast<int>(SCHED_FIFO));
    CHECK_EQ(state.saved_priority, 50);
    wc::sched_apply_priority(state, ops, pthread_t{}, 42, false, THREAD_PRIORITY_BELOW_NORMAL);
    CHECK_EQ(f.set_calls, 2);
    CHECK_EQ(f.set_policy_seq[1], static_cast<int>(SCHED_FIFO));
    CHECK_EQ(f.set_priority_seq[1], 50);
    CHECK_EQ(f.nice_calls, 2);
    CHECK_EQ(f.nice_seq[1], 2);
    CHECK(!state.saved);
}

NXTEST(restore_failure_keeps_saved_state_for_retry) {
    FakeSched f;
    f.fail_set_call = 2;
    wc::SchedState state;
    const wc::SchedOps ops = fake_ops(f);
    wc::sched_apply_priority(state, ops, pthread_t{}, 42, false, THREAD_PRIORITY_TIME_CRITICAL);
    CHECK_EQ(f.set_calls, 1);
    CHECK(state.saved);

    wc::sched_apply_priority(state, ops, pthread_t{}, 42, false, THREAD_PRIORITY_LOWEST);
    CHECK_EQ(f.set_calls, 2);
    CHECK(state.saved);
    CHECK_EQ(f.nice_calls, 1);
    CHECK_EQ(f.nice_seq[0], 5);

    wc::sched_apply_priority(state, ops, pthread_t{}, 42, false, THREAD_PRIORITY_LOWEST);
    CHECK_EQ(f.set_calls, 3);
    CHECK_EQ(f.set_policy_seq[2], static_cast<int>(SCHED_OTHER));
    CHECK_EQ(f.set_priority_seq[2], 0);
    CHECK_EQ(f.nice_calls, 2);
    CHECK_EQ(f.nice_seq[1], 5);
    CHECK(!state.saved);
}

NXTEST(exited_thread_is_not_signalled) {
    FakeSched f;
    wc::SchedState state;
    const wc::SchedOps ops = fake_ops(f);
    wc::sched_apply_priority(state, ops, pthread_t{}, 42, true, THREAD_PRIORITY_TIME_CRITICAL);
    CHECK_EQ(f.get_calls, 0);
    CHECK_EQ(f.set_calls, 0);
    CHECK_EQ(f.nice_calls, 0);
    CHECK(!state.saved);
    wc::sched_apply_priority(state, ops, pthread_t{}, 42, true, THREAD_PRIORITY_LOWEST);
    CHECK_EQ(f.get_calls, 0);
    CHECK_EQ(f.set_calls, 0);
    CHECK_EQ(f.nice_calls, 0);
    CHECK(!state.saved);
}
#endif
