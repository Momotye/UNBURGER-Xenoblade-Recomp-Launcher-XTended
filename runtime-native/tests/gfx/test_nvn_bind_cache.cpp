// SPDX-License-Identifier: GPL-3.0-or-later
// The submission-scoped mirror bind micro-cache (src/gfx/nvn/nvn_bind_cache.h): hits, flag keys, invalidation and the
// submission boundary.
#include <cstdint>

#include "nvn_bind_cache.h"
#include "test_framework.h"

NXTEST_GROUP(gfx_nvn_bind_cache)

using nxrt::nvn::MirrorBindCache;

namespace {
struct Value {
    uint64_t id = 0;
    bool operator==(const Value& o) const { return id == o.id; }
};
constexpr uint8_t kRead = 0;
constexpr uint8_t kVertex = 4;
}  // namespace

NXTEST(a_read_bind_hits_within_one_submission) {
    MirrorBindCache<Value> c;
    Value out;
    CHECK(!c.find(0x1000, 0x2000, kRead, out));
    c.store(0x1000, 0x2000, kRead, Value{7});
    CHECK(c.find(0x1000, 0x2000, kRead, out));
    CHECK_EQ(out.id, 7ull);
    // A different address, size or flag set is a different key.
    CHECK(!c.find(0x2000, 0x2000, kRead, out));
    CHECK(!c.find(0x1000, 0x3000, kRead, out));
    CHECK(!c.find(0x1000, 0x2000, kVertex, out));
    c.store(0x1000, 0x2000, kVertex, Value{9});
    CHECK(c.find(0x1000, 0x2000, kVertex, out));
    CHECK_EQ(out.id, 9ull);
}

NXTEST(a_new_submission_invalidates_every_entry) {
    MirrorBindCache<Value> c;
    Value out;
    const uint64_t g0 = c.generation();
    c.store(0x1000, 0x1000, kRead, Value{1});
    CHECK(c.find(0x1000, 0x1000, kRead, out));
    c.begin_submission();
    CHECK(c.generation() != g0);
    CHECK(!c.find(0x1000, 0x1000, kRead, out));
    // A result stored in the new generation is visible until the next boundary.
    c.store(0x1000, 0x1000, kRead, Value{2});
    CHECK(c.find(0x1000, 0x1000, kRead, out));
    CHECK_EQ(out.id, 2ull);
    c.begin_submission();
    CHECK(!c.find(0x1000, 0x1000, kRead, out));
}

NXTEST(a_write_range_invalidates_overlapping_entries_only) {
    MirrorBindCache<Value> c;
    Value out;
    c.store(0x1000, 0x4000, kRead, Value{1});      // [0x1000, 0x5000)
    c.store(0x9000, 0x1000, kRead, Value{2});      // [0x9000, 0xa000)
    c.store(0x4000, 0x2000, kVertex, Value{3});    // [0x4000, 0x6000)
    c.invalidate_range(0x4800, 0x1000);            // [0x4800, 0x5800)
    CHECK(!c.find(0x1000, 0x4000, kRead, out));
    CHECK(c.find(0x9000, 0x1000, kRead, out));
    CHECK(!c.find(0x4000, 0x2000, kVertex, out));
    // A write before or after a cached range leaves it alone.
    c.store(0x1000, 0x1000, kRead, Value{4});
    c.invalidate_range(0x8000, 0x1000);
    CHECK(c.find(0x1000, 0x1000, kRead, out));
    // A zero-sized write means the rest of the address space from that address.
    c.store(0x8000, 0x1000, kRead, Value{5});
    c.store(0xa000, 0x1000, kRead, Value{6});
    c.invalidate_range(0x9000, 0);
    CHECK(c.find(0x1000, 0x1000, kRead, out));
    CHECK(!c.find(0x9000, 0x1000, kRead, out));
    CHECK(!c.find(0xa000, 0x1000, kRead, out));
}

NXTEST(clear_drops_all_slots) {
    MirrorBindCache<Value> c;
    Value out;
    c.store(0x10000, 0x100, kRead, Value{1});
    CHECK(c.find(0x10000, 0x100, kRead, out));
    for (uint64_t i = 0; i < c.slot_count(); ++i) c.store(0x20000 + i * 0x100, 0x100, kRead, Value{i + 2});
    c.clear();
    CHECK(!c.find(0x10000, 0x100, kRead, out));
    for (uint64_t i = 0; i < c.slot_count(); ++i) CHECK(!c.find(0x20000 + i * 0x100, 0x100, kRead, out));
}
