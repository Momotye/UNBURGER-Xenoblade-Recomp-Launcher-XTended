// SPDX-License-Identifier: GPL-3.0-or-later
// Submission-scoped micro-cache of mirror_capture_bind results: 256 direct-mapped slots keyed by (address, size, flags).
// Entries are valid only in the generation they were stored in. begin_submission() and clear() advance the generation, so no
// entry survives a submission boundary. A write bind or an update invalidates every entry whose range overlaps the written
// range. Pure, so the cache rules are covered by tests without a device.
#pragma once

#include <cstddef>
#include <cstdint>

namespace nxrt::nvn {

template <class T>
class MirrorBindCache {
public:
    static constexpr size_t kSlots = 256;
    struct Slot {
        uint64_t gen = 0;
        uint64_t addr = 0;
        uint64_t size = 0;
        uint8_t flags = 0;
        T value{};
    };

    void begin_submission() { advance_generation(); }
    void clear() { advance_generation(); }
    uint64_t generation() const { return gen_; }

    bool find(uint64_t addr, uint64_t size, uint8_t flags, T& out) const {
        const Slot& s = slots_[index_for(addr, size, flags)];
        if (s.gen != gen_ || s.addr != addr || s.size != size || s.flags != flags) return false;
        out = s.value;
        return true;
    }

    void store(uint64_t addr, uint64_t size, uint8_t flags, const T& value) {
        Slot& s = slots_[index_for(addr, size, flags)];
        s.gen = gen_;
        s.addr = addr;
        s.size = size;
        s.flags = flags;
        s.value = value;
    }

    // Clears cached entries whose range overlaps [addr, addr + size). A zero size is the open range [addr, UINT64_MAX),
    // because a zero-sized pool bind means "all bytes left in the pool from addr".
    void invalidate_range(uint64_t addr, uint64_t size) {
        const uint64_t end = size && addr <= UINT64_MAX - size ? addr + size : UINT64_MAX;
        for (Slot& s : slots_) {
            if (s.gen != gen_) continue;
            const uint64_t s_end = s.addr <= UINT64_MAX - s.size ? s.addr + s.size : UINT64_MAX;
            if (addr < s_end && s.addr < end) s = Slot{};
        }
    }

    size_t slot_count() const { return kSlots; }
    const Slot& slot(size_t i) const { return slots_[i]; }

private:
    static size_t index_for(uint64_t addr, uint64_t size, uint8_t flags) {
        uint64_t h = addr * 0x9e3779b97f4a7c15ull;
        h ^= size * 0xbf58476d1ce4e5b9ull;
        h ^= static_cast<uint64_t>(flags) * 0x94d049bb133111ebull;
        h ^= h >> 30;
        h *= 0xbf58476d1ce4e5b9ull;
        h ^= h >> 27;
        return static_cast<size_t>(h) & (kSlots - 1);
    }
    void advance_generation() {
        ++gen_;
        if (gen_ == 0) {
            for (Slot& s : slots_) s = Slot{};
            gen_ = 1;
        }
    }

    Slot slots_[kSlots];
    uint64_t gen_ = 1;
};

}  // namespace nxrt::nvn
