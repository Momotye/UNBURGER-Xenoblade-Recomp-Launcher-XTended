// SPDX-License-Identifier: GPL-3.0-or-later
// Internal state helpers for the starvation guard (starvation_guard.cpp).
#pragma once

#include <cstdint>

namespace nxrt::kernel {

// Guard boost state for one KThread. starvation_guard.cpp keys its map by KThread::id so a
// recycled host tid cannot inherit another thread's boost state.
struct BoostState {
    bool boosted = false;
    int boost_polls = 0;
};

inline bool boost_thread_live(bool started, bool exited, bool has_handle, bool has_tid) {
    return started && !exited && has_handle && has_tid;
}

// Restores an active boost only when live is true. The boost state and aged marker are cleared
// even when the thread is no longer live; apply is called only when live is true. Returns true
// when apply ran.
template <class Apply, class ClearAged>
inline bool restore_boost(BoostState& state, bool live, Apply apply, ClearAged clear_aged) {
    if (!state.boosted) return false;
    state.boosted = false;
    state.boost_polls = 0;
    if (live) apply();
    clear_aged();
    return live;
}

}  // namespace nxrt::kernel
