// SPDX-License-Identifier: GPL-3.0-or-later
#include "nvn_cmdq.h"
#include "nvn_pool_policy.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <new>
#include <thread>
#include <tuple>
#include <type_traits>

#include "nxrt/config.h"
#include "nxrt/diag.h"
#include "nxrt/gauge.h"
#include "nxrt/log.h"

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#define NXRT_CPU_PAUSE() _mm_pause()
#else
#define NXRT_CPU_PAUSE() std::this_thread::yield()
#endif

namespace nxrt::nvn::be::gpu::cmdq {
namespace {

#if defined(NXRT_CMD_TEST_HOOKS) && NXRT_CMD_TEST_HOOKS
#define NXRT_CMD_TEST_SEAM 1
#else
#define NXRT_CMD_TEST_SEAM 0
#endif

constexpr const char* kTag = "nvn.cmdq";
constexpr size_t kAlign = 32;
constexpr size_t kRing = 8u << 20;
constexpr size_t kMaxRecord = 256u << 10;   // anything larger waits for the ring to empty and is called directly
constexpr size_t kPublish = 4096;           // the record thread hears about new records in steps of this many bytes
constexpr int kSpins = 4000;                // before the record thread sleeps
constexpr int kSpinsWait = 4000;            // before a waiter yields

struct alignas(kAlign) Rec {
    void (*run)(const Rec*);   // null: the rest of the ring up to its end is unused
    VkCommandBuffer cb;
    size_t size;
    const std::byte* args() const { return reinterpret_cast<const std::byte*>(this + 1); }
};
static_assert(sizeof(Rec) == kAlign);

struct AlignedFree {
    void operator()(std::byte* p) const { ::operator delete[](p, std::align_val_t{kAlign}); }
};

struct OpenBuf {
    VkCommandBuffer cb;
    uint64_t session;
};

// Single producer: only the thread that opened command buffers with begin() may record into the queued ones. The
// lifecycle mutex serializes start, stop, begin, end, sync and abandon; the producer claim prevents a second producer
// thread from entering the ring while a session is running.
std::mutex g_lifecycle_mu;
std::atomic<VkDevice> g_dev{VK_NULL_HANDLE};
std::unique_ptr<std::byte[], AlignedFree> g_ring;
std::thread g_thread;
std::atomic<bool> g_on{false};
std::atomic<bool> g_stopping{false};
std::atomic<bool> g_dead{false};
std::atomic<bool> g_worker_failed{false};
std::atomic<uint64_t> g_session{0};
std::thread::id g_owner;
bool g_owner_set = false;   // guarded by g_lifecycle_mu
thread_local bool t_record_thread = false;
thread_local bool t_cmd_failed = false;
thread_local bool t_failure_logged = false;

// Byte positions that only grow; the ring offset is the position modulo kRing. g_head is committed only after a complete
// record is written, so another thread publishing from g_head never exposes a partial record.
std::atomic<uint64_t> g_head{0};
alignas(64) std::atomic<uint64_t> g_published{0};
alignas(64) std::atomic<uint64_t> g_tail{0};        // record thread: everything before it was called
std::atomic<uint64_t> g_wake{0};                    // publication and stop wake the waiting record thread
std::atomic<bool> g_stop{false};
std::atomic<uint64_t> g_wait_us{0};

// The command buffers opened by this thread (the submission's own and its upload prologue), tagged with the session
// that opened them so stale entries from an earlier session or thread cannot match a new command buffer handle.
thread_local OpenBuf t_open[4] = {};

#if NXRT_CMD_TEST_SEAM
// Test-only controls, reset by start() and never compiled into the production library.
std::atomic<int> g_test_next_begin{static_cast<int>(VK_SUCCESS)};
std::atomic<int> g_test_next_end{static_cast<int>(VK_SUCCESS)};
std::atomic<int64_t> g_test_fail_after{-1};
std::atomic<uint64_t> g_test_records{0};
std::atomic<bool> g_test_worker_waiting{false};
std::atomic<bool> g_test_worker_pause{false};
std::atomic<uint64_t> g_test_sync_waiters{0};
std::atomic<int64_t> g_test_expect_before_direct{-1};
std::atomic<uint64_t> g_test_order_violations{0};

struct SyncWaiterGuard {
    SyncWaiterGuard() { g_test_sync_waiters.fetch_add(1, std::memory_order_relaxed); }
    ~SyncWaiterGuard() { g_test_sync_waiters.fetch_sub(1, std::memory_order_relaxed); }
};
#endif

bool queued(VkCommandBuffer cb) {
    if (!cb || !g_on.load(std::memory_order_acquire)) return false;
    const uint64_t session = g_session.load(std::memory_order_acquire);
    for (const OpenBuf& e : t_open)
        if (e.cb == cb && e.session == session) return true;
    return false;
}

bool open_any() {
    if (!g_on.load(std::memory_order_acquire)) return false;
    const uint64_t session = g_session.load(std::memory_order_acquire);
    for (const OpenBuf& e : t_open)
        if (e.cb != VK_NULL_HANDLE && e.session == session) return true;
    return false;
}

bool pending_records() {
    return g_on.load(std::memory_order_acquire) && g_head.load(std::memory_order_acquire) != g_tail.load(std::memory_order_acquire);
}

bool worker_accepting() {
    return g_on.load(std::memory_order_acquire) && !g_stopping.load(std::memory_order_acquire) && !g_dead.load(std::memory_order_acquire) &&
           !g_worker_failed.load(std::memory_order_acquire);
}

void note_failure() {
    t_cmd_failed = true;
    if (!t_failure_logged) {
        t_failure_logged = true;
        NXLOG_E(kTag, "recording failed: later commands in the open command buffer are not sent to the driver");
    }
}

void wake_worker() {
    g_wake.fetch_add(1, std::memory_order_release);
    g_wake.notify_all();
}

void publish_at_least(uint64_t target) {
    if (!target) return;
    uint64_t cur = g_published.load(std::memory_order_relaxed);
    if (cur >= target) return;
    while (cur < target && !g_published.compare_exchange_weak(cur, target, std::memory_order_release, std::memory_order_relaxed)) {}
    wake_worker();
}

bool wait_tail_checked(uint64_t at_least) {
    if (t_record_thread) {
        if (g_tail.load(std::memory_order_acquire) >= at_least) return true;
        NXLOG_E(kTag, "the record thread cannot wait for its own queue");
        return false;
    }
    if (g_worker_failed.load(std::memory_order_acquire) || g_dead.load(std::memory_order_acquire)) return false;
    uint64_t seen = g_tail.load(std::memory_order_acquire);
    if (seen >= at_least) return true;
#if NXRT_CMD_TEST_SEAM
    SyncWaiterGuard waiter;
#endif
    const auto t0 = std::chrono::steady_clock::now();
    const auto add_wait = [&] {
        g_wait_us.fetch_add(static_cast<uint64_t>(
                                std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count()),
                            std::memory_order_relaxed);
    };
    for (uint64_t spins = 0;; ++spins) {
        if (g_worker_failed.load(std::memory_order_acquire) || g_dead.load(std::memory_order_acquire)) {
            add_wait();
            return false;
        }
        seen = g_tail.load(std::memory_order_acquire);
        if (seen >= at_least) {
            add_wait();
            return true;
        }
        if (spins < static_cast<uint64_t>(kSpinsWait)) NXRT_CPU_PAUSE();
        else std::this_thread::yield();
    }
}

bool reserve(uint64_t size) {
    const uint64_t head = g_head.load(std::memory_order_relaxed);
    const uint64_t tail = g_tail.load(std::memory_order_acquire);
    if (head + size - tail <= kRing) return true;
    publish_at_least(head);
    return wait_tail_checked(head + size - kRing);
}

Rec* alloc(size_t args, uint64_t* next_head) {
    const size_t size = (sizeof(Rec) + args + kAlign - 1) & ~(kAlign - 1);
    uint64_t head = g_head.load(std::memory_order_relaxed);
    const size_t left = kRing - (head % kRing);
    if (left < size) {
        if (!reserve(left)) return nullptr;
        head = g_head.load(std::memory_order_relaxed);
        new (g_ring.get() + head % kRing) Rec{nullptr, VK_NULL_HANDLE, left};
        head += left;
        g_head.store(head, std::memory_order_release);   // the wrap marker is complete before it is visible
    }
    if (!reserve(size)) return nullptr;
    head = g_head.load(std::memory_order_relaxed);
    Rec* r = reinterpret_cast<Rec*>(g_ring.get() + head % kRing);
    r->size = size;
    *next_head = head + size;
    return r;
}

void written() {
    const uint64_t head = g_head.load(std::memory_order_relaxed);
    if (head - g_published.load(std::memory_order_relaxed) >= kPublish) publish_at_least(head);
}

constexpr size_t up16(size_t n) { return (n + 15) & ~size_t{15}; }

struct Span {
    const void* p;
    size_t bytes;
};
template <class T>
Span span(const T* p, size_t n) { return {p, p ? n * sizeof(T) : 0}; }

// Hands the copied arrays back in the order they were given.
class Reader {
public:
    explicit Reader(const std::byte* p) : p_(p) {}
    template <class T>
    T* take(size_t n) {
        if (!n) return nullptr;
        T* r = reinterpret_cast<T*>(const_cast<std::byte*>(p_));
        p_ += up16(n * sizeof(T));
        return r;
    }

private:
    const std::byte* p_;
};

// Queues fn(cb, reader). `fn` holds the plain arguments by value. False: too large/unsupported, the caller syncs and calls
// the driver itself; or the record thread is not accepting work, in which case the caller fails closed through sync().
template <class F>
bool emit_array(VkCommandBuffer cb, F fn, const Span* arrays, size_t count) {
    static_assert(std::is_trivially_copyable_v<F> && std::is_trivially_destructible_v<F> && alignof(F) <= 16);
    if (!worker_accepting()) {
        note_failure();
        return false;
    }
    if (sizeof(F) > kMaxRecord) return false;
    size_t bytes = up16(sizeof(F));
    for (size_t i = 0; i < count; ++i) {
        const size_t n = up16(arrays[i].bytes);
        if (arrays[i].bytes > kMaxRecord || bytes > kMaxRecord - n || (arrays[i].bytes && !arrays[i].p)) return false;
        bytes += n;
    }
    uint64_t next = 0;
    Rec* r = alloc(bytes, &next);
    if (!r) {
        note_failure();
        return false;
    }
    r->cb = cb;
    r->run = [](const Rec* rec) { (*std::launder(reinterpret_cast<const F*>(rec->args())))(rec->cb, Reader(rec->args() + up16(sizeof(F)))); };
    std::byte* p = reinterpret_cast<std::byte*>(r + 1);
    new (p) F(fn);
    p += up16(sizeof(F));
    for (size_t i = 0; i < count; ++i) {
        const Span& s = arrays[i];
        if (!s.bytes) continue;
        std::memcpy(p, s.p, s.bytes);
        p += up16(s.bytes);
    }
    // The record is fully written before its head becomes visible; a concurrent sync() publishes only complete records.
    g_head.store(next, std::memory_order_release);
    written();
    return true;
}
template <class F>
bool emit(VkCommandBuffer cb, F fn, std::initializer_list<Span> arrays = {}) {
    return emit_array(cb, fn, arrays.begin(), arrays.size());
}

#if NXRT_CMD_TEST_SEAM
bool test_worker_should_fail() {
    const int64_t after = g_test_fail_after.load(std::memory_order_relaxed);
    return after >= 0 && g_test_records.load(std::memory_order_relaxed) >= static_cast<uint64_t>(after);
}
#endif

void worker_fail(const char* why) {
    NXLOG_E(kTag, "record thread stopped: %s", why ? why : "unknown");
    g_worker_failed.store(true, std::memory_order_release);
    g_dead.store(true, std::memory_order_release);
    wake_worker();
}

#if NXRT_CMD_TEST_SEAM
void pause_for_test() {
    while (g_test_worker_pause.load(std::memory_order_acquire) && !g_stop.load(std::memory_order_acquire)) std::this_thread::yield();
}
#endif

void record_loop() {
    t_record_thread = true;
    try {
        log_set_thread_name("nvn-record");
        diag_register_thread("nvn-record", nullptr);
        uint64_t pos = 0;
        for (;;) {
#if NXRT_CMD_TEST_SEAM
            pause_for_test();
            if (test_worker_should_fail()) {
                worker_fail("injected failure");
                return;
            }
#endif
            uint64_t end = g_published.load(std::memory_order_acquire);
            for (int i = 0; end == pos && i < kSpins && !g_stop.load(std::memory_order_acquire); ++i) {
                NXRT_CPU_PAUSE();
                end = g_published.load(std::memory_order_acquire);
            }
            if (end == pos) {
                if (g_stop.load(std::memory_order_acquire)) return;
                const uint64_t wake = g_wake.load(std::memory_order_acquire);
                if (g_stop.load(std::memory_order_acquire)) return;
                end = g_published.load(std::memory_order_acquire);
                if (end == pos) {
#if NXRT_CMD_TEST_SEAM
                    g_test_worker_waiting.store(true, std::memory_order_release);
#endif
                    g_wake.wait(wake);
#if NXRT_CMD_TEST_SEAM
                    g_test_worker_waiting.store(false, std::memory_order_release);
#endif
                    continue;
                }
            }
            while (pos != end) {
#if NXRT_CMD_TEST_SEAM
                pause_for_test();
                if (test_worker_should_fail()) {
                    worker_fail("injected failure");
                    return;
                }
#endif
                const Rec* r = reinterpret_cast<const Rec*>(g_ring.get() + pos % kRing);
                const size_t size = r->size;
                if (r->run) r->run(r);
                pos += size;
                g_tail.store(pos, std::memory_order_release);
#if NXRT_CMD_TEST_SEAM
                g_test_records.fetch_add(1, std::memory_order_relaxed);
#endif
            }
        }
    } catch (const std::exception& e) {
        worker_fail(e.what());
    } catch (...) {
        worker_fail("unknown exception");
    }
}

// ---- commands whose arguments are plain values ---------------------------------------------------------------------------
#define NXRT_PLAIN(X)                                                                                                            \
    X(BeginQuery) X(BeginQueryIndexedEXT) X(BindIndexBuffer) X(BindPipeline) X(CopyQueryPoolResults) X(Dispatch)                 \
    X(DispatchIndirect) X(Draw) X(DrawIndexed) X(DrawIndexedIndirect) X(DrawIndexedIndirectCount) X(DrawIndirect)                \
    X(DrawIndirectByteCountEXT) X(DrawIndirectCount) X(EndQuery) X(EndQueryIndexedEXT) X(EndRendering) X(FillBuffer)             \
    X(ResetQueryPool) X(SetCheckpointNV) X(SetCullMode) X(SetDepthBias) X(SetDepthBiasEnable) X(SetDepthBounds)                  \
    X(SetDepthBoundsTestEnable) X(SetDepthCompareOp) X(SetDepthTestEnable) X(SetDepthWriteEnable) X(SetFrontFace)                \
    X(SetLineWidth) X(SetPrimitiveRestartEnable) X(SetPrimitiveTopology) X(SetRasterizerDiscardEnable) X(SetStencilCompareMask)  \
    X(SetStencilOp) X(SetStencilReference) X(SetStencilTestEnable) X(SetStencilWriteMask) X(WriteTimestamp) X(WriteTimestamp2)   \
    X(EndDebugUtilsLabelEXT) X(WriteBufferMarkerAMD)

#define NXRT_ARRAYS(X)                                                                                                           \
    X(BeginRendering) X(BeginTransformFeedbackEXT) X(EndTransformFeedbackEXT) X(BindDescriptorSets)                              \
    X(BindTransformFeedbackBuffersEXT) X(BindVertexBuffers) X(BindVertexBuffers2) X(BlitImage) X(ClearAttachments)               \
    X(ClearColorImage) X(ClearDepthStencilImage) X(CopyBuffer) X(CopyBufferToImage) X(CopyBufferToImage2) X(CopyImage)           \
    X(CopyImageToBuffer) X(CopyImageToBuffer2) X(PipelineBarrier) X(PipelineBarrier2) X(PushConstants) X(PushDescriptorSetKHR)   \
    X(ResolveImage) X(SetBlendConstants) X(SetDepthBias2EXT) X(SetScissor) X(SetScissorWithCount) X(SetViewport)                 \
    X(SetViewportWithCount) X(UpdateBuffer) X(BeginDebugUtilsLabelEXT)

namespace real {
#define X(n) PFN_vkCmd##n n = nullptr;
NXRT_PLAIN(X)
NXRT_ARRAYS(X)
#undef X
PFN_vkUpdateDescriptorSets UpdateDescriptorSets = nullptr;
}  // namespace real

template <class P>
struct Plain;
template <class... A>
struct Plain<void(VKAPI_PTR*)(VkCommandBuffer, A...)> {
    using P = void(VKAPI_PTR*)(VkCommandBuffer, A...);
    template <P* Real>
    static void VKAPI_PTR call(VkCommandBuffer cb, A... a) {
        if (!queued(cb)) return (*Real)(cb, a...);
        if (emit(cb, [a...](VkCommandBuffer c, Reader) { (*Real)(c, a...); })) return;
        if (!sync()) {
            note_failure();
            return;
        }
        (*Real)(cb, a...);
    }
};

// Another command buffer, or an argument that can't be copied.
#define NXRT_DIRECT(cb, call)                                      \
    do {                                                           \
        if (queued(cb) && !sync()) {                               \
            note_failure();                                        \
            return;                                                \
        }                                                          \
        real::call;                                                \
    } while (0)

void VKAPI_PTR BeginRendering(VkCommandBuffer cb, const VkRenderingInfo* i) {
    bool plain = queued(cb) && !i->pNext;
    for (uint32_t k = 0; plain && k < i->colorAttachmentCount; ++k) plain = !i->pColorAttachments[k].pNext;
    if (plain && i->pDepthAttachment) plain = !i->pDepthAttachment->pNext;
    if (plain && i->pStencilAttachment) plain = !i->pStencilAttachment->pNext;
    if (plain && emit(cb, [i = *i, d = i->pDepthAttachment != nullptr, s = i->pStencilAttachment != nullptr](VkCommandBuffer c, Reader r) {
            VkRenderingInfo n = i;
            n.pColorAttachments = r.take<VkRenderingAttachmentInfo>(n.colorAttachmentCount);
            n.pDepthAttachment = r.take<VkRenderingAttachmentInfo>(d);
            n.pStencilAttachment = r.take<VkRenderingAttachmentInfo>(s);
            real::BeginRendering(c, &n);
        }, {span(i->pColorAttachments, i->colorAttachmentCount), span(i->pDepthAttachment, 1), span(i->pStencilAttachment, 1)}))
        return;
    NXRT_DIRECT(cb, BeginRendering(cb, i));
}

template <PFN_vkCmdBeginTransformFeedbackEXT* Real>
void VKAPI_PTR XfbCounters(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkBuffer* b, const VkDeviceSize* o) {
    if (queued(cb) && emit(cb, [=, hb = b != nullptr, ho = o != nullptr](VkCommandBuffer c, Reader r) {
            const VkBuffer* pb = r.take<VkBuffer>(hb ? n : 0);
            (*Real)(c, first, n, pb, r.take<VkDeviceSize>(ho ? n : 0));
        }, {span(b, n), span(o, n)}))
        return;
    if (queued(cb) && !sync()) {
        note_failure();
        return;
    }
    (*Real)(cb, first, n, b, o);
}
constexpr auto BeginTransformFeedbackEXT = XfbCounters<&real::BeginTransformFeedbackEXT>;
constexpr auto EndTransformFeedbackEXT = XfbCounters<&real::EndTransformFeedbackEXT>;

void VKAPI_PTR BindDescriptorSets(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout l, uint32_t first, uint32_t n, const VkDescriptorSet* s,
                                  uint32_t no, const uint32_t* o) {
    if (queued(cb) && emit(cb, [=](VkCommandBuffer c, Reader r) {
            const VkDescriptorSet* ps = r.take<VkDescriptorSet>(n);
            real::BindDescriptorSets(c, bp, l, first, n, ps, no, r.take<uint32_t>(no));
        }, {span(s, n), span(o, no)}))
        return;
    NXRT_DIRECT(cb, BindDescriptorSets(cb, bp, l, first, n, s, no, o));
}

void VKAPI_PTR BindTransformFeedbackBuffersEXT(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkBuffer* b, const VkDeviceSize* o, const VkDeviceSize* sz) {
    if (queued(cb) && emit(cb, [=, hs = sz != nullptr](VkCommandBuffer c, Reader r) {
            const VkBuffer* pb = r.take<VkBuffer>(n);
            const VkDeviceSize* po = r.take<VkDeviceSize>(n);
            real::BindTransformFeedbackBuffersEXT(c, first, n, pb, po, r.take<VkDeviceSize>(hs ? n : 0));
        }, {span(b, n), span(o, n), span(sz, n)}))
        return;
    NXRT_DIRECT(cb, BindTransformFeedbackBuffersEXT(cb, first, n, b, o, sz));
}

void VKAPI_PTR BindVertexBuffers(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkBuffer* b, const VkDeviceSize* o) {
    if (queued(cb) && emit(cb, [=](VkCommandBuffer c, Reader r) {
            const VkBuffer* pb = r.take<VkBuffer>(n);
            real::BindVertexBuffers(c, first, n, pb, r.take<VkDeviceSize>(n));
        }, {span(b, n), span(o, n)}))
        return;
    NXRT_DIRECT(cb, BindVertexBuffers(cb, first, n, b, o));
}

void VKAPI_PTR BindVertexBuffers2(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkBuffer* b, const VkDeviceSize* o, const VkDeviceSize* sz,
                                  const VkDeviceSize* st) {
    if (queued(cb) && emit(cb, [=, hs = sz != nullptr, ht = st != nullptr](VkCommandBuffer c, Reader r) {
            const VkBuffer* pb = r.take<VkBuffer>(n);
            const VkDeviceSize* po = r.take<VkDeviceSize>(n);
            const VkDeviceSize* ps = r.take<VkDeviceSize>(hs ? n : 0);
            real::BindVertexBuffers2(c, first, n, pb, po, ps, r.take<VkDeviceSize>(ht ? n : 0));
        }, {span(b, n), span(o, n), span(sz, n), span(st, n)}))
        return;
    NXRT_DIRECT(cb, BindVertexBuffers2(cb, first, n, b, o, sz, st));
}

void VKAPI_PTR BlitImage(VkCommandBuffer cb, VkImage s, VkImageLayout sl, VkImage d, VkImageLayout dl, uint32_t n, const VkImageBlit* p, VkFilter f) {
    if (queued(cb) && emit(cb, [=](VkCommandBuffer c, Reader r) { real::BlitImage(c, s, sl, d, dl, n, r.take<VkImageBlit>(n), f); }, {span(p, n)})) return;
    NXRT_DIRECT(cb, BlitImage(cb, s, sl, d, dl, n, p, f));
}

void VKAPI_PTR ClearAttachments(VkCommandBuffer cb, uint32_t n, const VkClearAttachment* a, uint32_t nr, const VkClearRect* q) {
    if (queued(cb) && emit(cb, [=](VkCommandBuffer c, Reader r) {
            const VkClearAttachment* pa = r.take<VkClearAttachment>(n);
            real::ClearAttachments(c, n, pa, nr, r.take<VkClearRect>(nr));
        }, {span(a, n), span(q, nr)}))
        return;
    NXRT_DIRECT(cb, ClearAttachments(cb, n, a, nr, q));
}

void VKAPI_PTR ClearColorImage(VkCommandBuffer cb, VkImage i, VkImageLayout l, const VkClearColorValue* v, uint32_t n, const VkImageSubresourceRange* p) {
    if (queued(cb) && emit(cb, [=, v = *v](VkCommandBuffer c, Reader r) { real::ClearColorImage(c, i, l, &v, n, r.take<VkImageSubresourceRange>(n)); }, {span(p, n)}))
        return;
    NXRT_DIRECT(cb, ClearColorImage(cb, i, l, v, n, p));
}

void VKAPI_PTR ClearDepthStencilImage(VkCommandBuffer cb, VkImage i, VkImageLayout l, const VkClearDepthStencilValue* v, uint32_t n,
                                      const VkImageSubresourceRange* p) {
    if (queued(cb) &&
        emit(cb, [=, v = *v](VkCommandBuffer c, Reader r) { real::ClearDepthStencilImage(c, i, l, &v, n, r.take<VkImageSubresourceRange>(n)); }, {span(p, n)}))
        return;
    NXRT_DIRECT(cb, ClearDepthStencilImage(cb, i, l, v, n, p));
}

void VKAPI_PTR CopyBuffer(VkCommandBuffer cb, VkBuffer s, VkBuffer d, uint32_t n, const VkBufferCopy* p) {
    if (queued(cb) && emit(cb, [=](VkCommandBuffer c, Reader r) { real::CopyBuffer(c, s, d, n, r.take<VkBufferCopy>(n)); }, {span(p, n)})) return;
    NXRT_DIRECT(cb, CopyBuffer(cb, s, d, n, p));
}

void VKAPI_PTR CopyBufferToImage(VkCommandBuffer cb, VkBuffer s, VkImage d, VkImageLayout dl, uint32_t n, const VkBufferImageCopy* p) {
    if (queued(cb) && emit(cb, [=](VkCommandBuffer c, Reader r) { real::CopyBufferToImage(c, s, d, dl, n, r.take<VkBufferImageCopy>(n)); }, {span(p, n)})) return;
    NXRT_DIRECT(cb, CopyBufferToImage(cb, s, d, dl, n, p));
}

template <class T>
bool no_chain(const T* p, uint32_t n) {
    for (uint32_t i = 0; i < n; ++i) if (p[i].pNext) return false;
    return true;
}

void VKAPI_PTR CopyBufferToImage2(VkCommandBuffer cb, const VkCopyBufferToImageInfo2* i) {
    if (queued(cb) && !i->pNext && no_chain(i->pRegions, i->regionCount) && emit(cb, [i = *i](VkCommandBuffer c, Reader r) {
            VkCopyBufferToImageInfo2 n = i;
            n.pRegions = r.take<VkBufferImageCopy2>(n.regionCount);
            real::CopyBufferToImage2(c, &n);
        }, {span(i->pRegions, i->regionCount)}))
        return;
    NXRT_DIRECT(cb, CopyBufferToImage2(cb, i));
}

void VKAPI_PTR CopyImage(VkCommandBuffer cb, VkImage s, VkImageLayout sl, VkImage d, VkImageLayout dl, uint32_t n, const VkImageCopy* p) {
    if (queued(cb) && emit(cb, [=](VkCommandBuffer c, Reader r) { real::CopyImage(c, s, sl, d, dl, n, r.take<VkImageCopy>(n)); }, {span(p, n)})) return;
    NXRT_DIRECT(cb, CopyImage(cb, s, sl, d, dl, n, p));
}

void VKAPI_PTR CopyImageToBuffer(VkCommandBuffer cb, VkImage s, VkImageLayout sl, VkBuffer d, uint32_t n, const VkBufferImageCopy* p) {
    if (queued(cb) && emit(cb, [=](VkCommandBuffer c, Reader r) { real::CopyImageToBuffer(c, s, sl, d, n, r.take<VkBufferImageCopy>(n)); }, {span(p, n)})) return;
    NXRT_DIRECT(cb, CopyImageToBuffer(cb, s, sl, d, n, p));
}

void VKAPI_PTR CopyImageToBuffer2(VkCommandBuffer cb, const VkCopyImageToBufferInfo2* i) {
    if (queued(cb) && !i->pNext && no_chain(i->pRegions, i->regionCount) && emit(cb, [i = *i](VkCommandBuffer c, Reader r) {
            VkCopyImageToBufferInfo2 n = i;
            n.pRegions = r.take<VkBufferImageCopy2>(n.regionCount);
            real::CopyImageToBuffer2(c, &n);
        }, {span(i->pRegions, i->regionCount)}))
        return;
    NXRT_DIRECT(cb, CopyImageToBuffer2(cb, i));
}

void VKAPI_PTR PipelineBarrier(VkCommandBuffer cb, VkPipelineStageFlags s, VkPipelineStageFlags d, VkDependencyFlags f, uint32_t nm, const VkMemoryBarrier* m,
                               uint32_t nb, const VkBufferMemoryBarrier* b, uint32_t ni, const VkImageMemoryBarrier* i) {
    if (queued(cb) && no_chain(m, nm) && no_chain(b, nb) && no_chain(i, ni) && emit(cb, [=](VkCommandBuffer c, Reader r) {
            const VkMemoryBarrier* pm = r.take<VkMemoryBarrier>(nm);
            const VkBufferMemoryBarrier* pb = r.take<VkBufferMemoryBarrier>(nb);
            real::PipelineBarrier(c, s, d, f, nm, pm, nb, pb, ni, r.take<VkImageMemoryBarrier>(ni));
        }, {span(m, nm), span(b, nb), span(i, ni)}))
        return;
    NXRT_DIRECT(cb, PipelineBarrier(cb, s, d, f, nm, m, nb, b, ni, i));
}

void VKAPI_PTR PipelineBarrier2(VkCommandBuffer cb, const VkDependencyInfo* i) {
    if (queued(cb) && !i->pNext && no_chain(i->pMemoryBarriers, i->memoryBarrierCount) && no_chain(i->pBufferMemoryBarriers, i->bufferMemoryBarrierCount) &&
        no_chain(i->pImageMemoryBarriers, i->imageMemoryBarrierCount) && emit(cb, [i = *i](VkCommandBuffer c, Reader r) {
            VkDependencyInfo n = i;
            n.pMemoryBarriers = r.take<VkMemoryBarrier2>(n.memoryBarrierCount);
            n.pBufferMemoryBarriers = r.take<VkBufferMemoryBarrier2>(n.bufferMemoryBarrierCount);
            n.pImageMemoryBarriers = r.take<VkImageMemoryBarrier2>(n.imageMemoryBarrierCount);
            real::PipelineBarrier2(c, &n);
        }, {span(i->pMemoryBarriers, i->memoryBarrierCount), span(i->pBufferMemoryBarriers, i->bufferMemoryBarrierCount),
            span(i->pImageMemoryBarriers, i->imageMemoryBarrierCount)}))
        return;
    NXRT_DIRECT(cb, PipelineBarrier2(cb, i));
}

void VKAPI_PTR PushConstants(VkCommandBuffer cb, VkPipelineLayout l, VkShaderStageFlags s, uint32_t off, uint32_t n, const void* v) {
    if (queued(cb) && emit(cb, [=](VkCommandBuffer c, Reader r) { real::PushConstants(c, l, s, off, n, r.take<std::byte>(n)); }, {Span{v, n}})) return;
    NXRT_DIRECT(cb, PushConstants(cb, l, s, off, n, v));
}

// One descriptor per write and buffers only, which is all the uniform push of the replay makes.
void VKAPI_PTR PushDescriptorSetKHR(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout l, uint32_t set, uint32_t n, const VkWriteDescriptorSet* w) {
    constexpr uint32_t kMax = 32;
    bool plain = queued(cb) && n <= kMax;
    VkDescriptorBufferInfo b[kMax];
    for (uint32_t i = 0; plain && i < n; ++i) {
        plain = !w[i].pNext && w[i].descriptorCount == 1 && w[i].pBufferInfo &&
                (w[i].descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER || w[i].descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
        if (plain) b[i] = *w[i].pBufferInfo;
    }
    if (plain && emit(cb, [=](VkCommandBuffer c, Reader r) {
            VkWriteDescriptorSet* pw = r.take<VkWriteDescriptorSet>(n);
            const VkDescriptorBufferInfo* pb = r.take<VkDescriptorBufferInfo>(n);
            for (uint32_t i = 0; i < n; ++i) pw[i].pBufferInfo = &pb[i];
            real::PushDescriptorSetKHR(c, bp, l, set, n, pw);
        }, {span(w, n), span(b, n)}))
        return;
    NXRT_DIRECT(cb, PushDescriptorSetKHR(cb, bp, l, set, n, w));
}

void VKAPI_PTR ResolveImage(VkCommandBuffer cb, VkImage s, VkImageLayout sl, VkImage d, VkImageLayout dl, uint32_t n, const VkImageResolve* p) {
    if (queued(cb) && emit(cb, [=](VkCommandBuffer c, Reader r) { real::ResolveImage(c, s, sl, d, dl, n, r.take<VkImageResolve>(n)); }, {span(p, n)})) return;
    NXRT_DIRECT(cb, ResolveImage(cb, s, sl, d, dl, n, p));
}

void VKAPI_PTR SetBlendConstants(VkCommandBuffer cb, const float v[4]) {
    if (queued(cb) && emit(cb, [](VkCommandBuffer c, Reader r) { real::SetBlendConstants(c, r.take<float>(4)); }, {span(v, 4)})) return;
    NXRT_DIRECT(cb, SetBlendConstants(cb, v));
}

void VKAPI_PTR SetDepthBias2EXT(VkCommandBuffer cb, const VkDepthBiasInfoEXT* i) {
    const auto* rep = static_cast<const VkDepthBiasRepresentationInfoEXT*>(i->pNext);   // the only structure this chain takes
    if (queued(cb) && (!rep || (rep->sType == VK_STRUCTURE_TYPE_DEPTH_BIAS_REPRESENTATION_INFO_EXT && !rep->pNext)) &&
        emit(cb, [i = *i, has = rep != nullptr](VkCommandBuffer c, Reader r) {
            VkDepthBiasInfoEXT n = i;
            n.pNext = r.take<VkDepthBiasRepresentationInfoEXT>(has);
            real::SetDepthBias2EXT(c, &n);
        }, {span(rep, 1)}))
        return;
    NXRT_DIRECT(cb, SetDepthBias2EXT(cb, i));
}

void VKAPI_PTR SetScissor(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkRect2D* p) {
    if (queued(cb) && emit(cb, [=](VkCommandBuffer c, Reader r) { real::SetScissor(c, first, n, r.take<VkRect2D>(n)); }, {span(p, n)})) return;
    NXRT_DIRECT(cb, SetScissor(cb, first, n, p));
}

void VKAPI_PTR SetScissorWithCount(VkCommandBuffer cb, uint32_t n, const VkRect2D* p) {
    if (queued(cb) && emit(cb, [=](VkCommandBuffer c, Reader r) { real::SetScissorWithCount(c, n, r.take<VkRect2D>(n)); }, {span(p, n)})) return;
    NXRT_DIRECT(cb, SetScissorWithCount(cb, n, p));
}

void VKAPI_PTR SetViewport(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkViewport* p) {
    if (queued(cb) && emit(cb, [=](VkCommandBuffer c, Reader r) { real::SetViewport(c, first, n, r.take<VkViewport>(n)); }, {span(p, n)})) return;
    NXRT_DIRECT(cb, SetViewport(cb, first, n, p));
}

void VKAPI_PTR SetViewportWithCount(VkCommandBuffer cb, uint32_t n, const VkViewport* p) {
    if (queued(cb) && emit(cb, [=](VkCommandBuffer c, Reader r) { real::SetViewportWithCount(c, n, r.take<VkViewport>(n)); }, {span(p, n)})) return;
    NXRT_DIRECT(cb, SetViewportWithCount(cb, n, p));
}

void VKAPI_PTR UpdateBuffer(VkCommandBuffer cb, VkBuffer d, VkDeviceSize off, VkDeviceSize n, const void* p) {
    if (queued(cb) && emit(cb, [=](VkCommandBuffer c, Reader r) { real::UpdateBuffer(c, d, off, n, r.take<std::byte>(n)); }, {Span{p, static_cast<size_t>(n)}})) return;
    NXRT_DIRECT(cb, UpdateBuffer(cb, d, off, n, p));
}

void VKAPI_PTR BeginDebugUtilsLabelEXT(VkCommandBuffer cb, const VkDebugUtilsLabelEXT* i) { NXRT_DIRECT(cb, BeginDebugUtilsLabelEXT(cb, i)); }

// Descriptor updates are host calls: queue them in the same order as the recorded commands, and on the record thread, so
// a command buffer that is still being recorded never races a host update of the same descriptor set. Anything with an
// extension chain, an unknown type or more than the copied batch limit syncs before the direct driver call.
#if NXRT_CMD_TEST_SEAM
void check_direct_update_order() {
    const int64_t expect = g_test_expect_before_direct.load(std::memory_order_acquire);
    if (expect >= 0 && g_test_records.load(std::memory_order_relaxed) < static_cast<uint64_t>(expect)) {
        g_test_order_violations.fetch_add(1, std::memory_order_relaxed);
        NXLOG_E(kTag, "a direct descriptor update ran before the queued records reached the driver");
    }
}
#else
inline void check_direct_update_order() {}
#endif

void VKAPI_PTR UpdateDescriptorSetsHook(VkDevice device, uint32_t n, const VkWriteDescriptorSet* w, uint32_t nc, const VkCopyDescriptorSet* c) {
    constexpr uint32_t kMaxDesc = 128;
    const bool open = open_any();
    const bool pending = pending_records();
    if (!open && !pending) {
        check_direct_update_order();
        real::UpdateDescriptorSets(device, n, w, nc, c);
        return;
    }
    if (!open || n > kMaxDesc || nc > kMaxDesc || (n && !w) || (nc && !c)) {
        if (!sync()) {
            note_failure();
            return;
        }
        check_direct_update_order();
        real::UpdateDescriptorSets(device, n, w, nc, c);
        return;
    }
    enum Kind : uint8_t { None, Image, Buffer, Texel };
    std::array<uint8_t, kMaxDesc> kinds{};
    Span spans[2 * kMaxDesc];
    size_t nspans = 0;
    spans[nspans++] = span(w, n);
    spans[nspans++] = span(c, nc);
    bool plain = true;
    for (uint32_t i = 0; plain && i < n; ++i) {
        if (w[i].pNext) { plain = false; break; }
        Kind k = None;
        switch (w[i].descriptorType) {
            case VK_DESCRIPTOR_TYPE_SAMPLER:
            case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:
            case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
            case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
            case VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT:
                k = Image;
                break;
            case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
            case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
            case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC:
            case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC:
                k = Buffer;
                break;
            case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
            case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
                k = Texel;
                break;
            default:
                plain = false;
                break;
        }
        if (!plain) break;
        kinds[i] = static_cast<uint8_t>(k);
        const uint32_t cnt = w[i].descriptorCount;
        if (!cnt) {
            spans[nspans++] = Span{nullptr, 0};
            continue;
        }
        if (k == Image) {
            if (!w[i].pImageInfo) plain = false;
            else spans[nspans++] = span(w[i].pImageInfo, cnt);
        } else if (k == Buffer) {
            if (!w[i].pBufferInfo) plain = false;
            else spans[nspans++] = span(w[i].pBufferInfo, cnt);
        } else {
            if (!w[i].pTexelBufferView) plain = false;
            else spans[nspans++] = span(w[i].pTexelBufferView, cnt);
        }
    }
    for (uint32_t i = 0; plain && i < nc; ++i)
        if (c[i].pNext) plain = false;
    if (!plain || !emit_array(VK_NULL_HANDLE, [=](VkCommandBuffer, Reader r) {
            VkWriteDescriptorSet* pw = r.take<VkWriteDescriptorSet>(n);
            const VkCopyDescriptorSet* pc = r.take<VkCopyDescriptorSet>(nc);
            for (uint32_t i = 0; i < n; ++i) {
                const uint32_t cnt = pw[i].descriptorCount;
                if (kinds[i] == Image) {
                    pw[i].pImageInfo = r.take<VkDescriptorImageInfo>(cnt);
                    pw[i].pBufferInfo = nullptr;
                    pw[i].pTexelBufferView = nullptr;
                } else if (kinds[i] == Buffer) {
                    pw[i].pBufferInfo = r.take<VkDescriptorBufferInfo>(cnt);
                    pw[i].pImageInfo = nullptr;
                    pw[i].pTexelBufferView = nullptr;
                } else if (kinds[i] == Texel) {
                    pw[i].pTexelBufferView = r.take<VkBufferView>(cnt);
                    pw[i].pImageInfo = nullptr;
                    pw[i].pBufferInfo = nullptr;
                } else {
                    pw[i].pImageInfo = nullptr;
                    pw[i].pBufferInfo = nullptr;
                    pw[i].pTexelBufferView = nullptr;
                }
            }
            real::UpdateDescriptorSets(device, n, pw, nc, pc);
        }, spans, nspans)) {
        if (!sync()) {
            note_failure();
            return;
        }
        check_direct_update_order();
        real::UpdateDescriptorSets(device, n, w, nc, c);
    }
}

// The driver's pointers as volk loaded them; a second device gets them replaced again. A null one (missing extension) stays null.
void hook(bool on) {
#define X(n)                                                                    \
    if (on) {                                                                   \
        real::n = vkCmd##n;                                                     \
        if (real::n) vkCmd##n = &Plain<PFN_vkCmd##n>::call<&real::n>;           \
    } else if (real::n) {                                                       \
        vkCmd##n = real::n;                                                     \
    }
    NXRT_PLAIN(X)
#undef X
#define X(n)                                                                    \
    if (on) {                                                                   \
        real::n = vkCmd##n;                                                     \
        if (real::n) vkCmd##n = cmdq::n;                                        \
    } else if (real::n) {                                                       \
        vkCmd##n = real::n;                                                     \
    }
    NXRT_ARRAYS(X)
#undef X
    if (on) {
        real::UpdateDescriptorSets = vkUpdateDescriptorSets;
        if (real::UpdateDescriptorSets) vkUpdateDescriptorSets = &UpdateDescriptorSetsHook;
    } else if (real::UpdateDescriptorSets) {
        vkUpdateDescriptorSets = real::UpdateDescriptorSets;
    }
}

}  // namespace

void start(VkDevice dev, uint32_t vendor) {
    std::lock_guard lk(g_lifecycle_mu);
    if (g_on.load(std::memory_order_acquire)) return;
    g_dev.store(dev, std::memory_order_release);
    // Off on other vendors: on an RX 7800 XT (driver 32.0.32031.5009) Xenoblade 3 drew wrong textures and torn meshes with it, or hung the GPU.
    if (!nxrt::config_get_bool("nvn", "record_thread", vendor == kVendorNvidia)) {
        NXLOG_I(kTag, "record thread off: [nvn] record_thread is off or unset for vendor 0x%04x (the default is on for NVIDIA only)", vendor);
        return;
    }
    if (std::thread::hardware_concurrency() < 6) {
        NXLOG_I(kTag, "record thread off: %u logical processors (six required)", std::thread::hardware_concurrency());
        return;   // the game keeps two to three threads busy already
    }
    g_ring.reset(static_cast<std::byte*>(::operator new[](kRing, std::align_val_t{kAlign})));
    g_head.store(0, std::memory_order_relaxed);
    g_published.store(0, std::memory_order_relaxed);
    g_tail.store(0, std::memory_order_relaxed);
    g_wake.store(0, std::memory_order_relaxed);
    g_stop.store(false, std::memory_order_relaxed);
    g_stopping.store(false, std::memory_order_relaxed);
    g_dead.store(false, std::memory_order_relaxed);
    g_worker_failed.store(false, std::memory_order_relaxed);
    g_session.fetch_add(1, std::memory_order_acq_rel);
    g_owner = std::thread::id{};
    g_owner_set = false;
#if NXRT_CMD_TEST_SEAM
    g_test_next_begin.store(static_cast<int>(VK_SUCCESS), std::memory_order_relaxed);
    g_test_next_end.store(static_cast<int>(VK_SUCCESS), std::memory_order_relaxed);
    g_test_fail_after.store(-1, std::memory_order_relaxed);
    g_test_records.store(0, std::memory_order_relaxed);
    g_test_worker_waiting.store(false, std::memory_order_relaxed);
    g_test_worker_pause.store(false, std::memory_order_relaxed);
    g_test_sync_waiters.store(0, std::memory_order_relaxed);
    g_test_expect_before_direct.store(-1, std::memory_order_relaxed);
    g_test_order_violations.store(0, std::memory_order_relaxed);
#endif
    std::fill(std::begin(t_open), std::end(t_open), OpenBuf{});
    t_cmd_failed = false;
    t_failure_logged = false;
    hook(true);
    try {
        g_thread = std::thread(record_loop);
    } catch (...) {
        hook(false);
        g_ring.reset();
        g_dev.store(VK_NULL_HANDLE, std::memory_order_release);
        throw;
    }
    g_on.store(true, std::memory_order_release);
    static const bool counted = [] {
        nxrt::hitch_add_counter("record_wait_us", []() -> uint64_t { return g_wait_us.load(std::memory_order_relaxed); });
        return true;
    }();
    (void)counted;
    NXLOG_I(kTag, "record thread on: Vulkan recording calls run beside the replay ([nvn] record_thread = 0 turns it off)");
}

bool stop() {
    std::lock_guard lk(g_lifecycle_mu);
    if (!g_on.load(std::memory_order_acquire)) {
        g_dev.store(VK_NULL_HANDLE, std::memory_order_release);
        g_owner = std::thread::id{};
        g_owner_set = false;
        return !g_worker_failed.load(std::memory_order_acquire) && !g_dead.load(std::memory_order_acquire);
    }
    g_stopping.store(true, std::memory_order_release);
#if NXRT_CMD_TEST_SEAM
    g_test_worker_pause.store(false, std::memory_order_relaxed);
#endif
    bool drained = false;
    if (!g_worker_failed.load(std::memory_order_acquire) && !g_dead.load(std::memory_order_acquire)) {
        const uint64_t target = g_head.load(std::memory_order_acquire);
        publish_at_least(target);
        drained = wait_tail_checked(target);
    }
    if (!drained) {
        NXLOG_E(kTag, "stop: queued recording work did not complete");
        g_worker_failed.store(true, std::memory_order_release);
        g_dead.store(true, std::memory_order_release);
    }
    g_stop.store(true, std::memory_order_release);
    wake_worker();
    if (g_thread.joinable()) g_thread.join();
    hook(false);
    g_dev.store(VK_NULL_HANDLE, std::memory_order_release);
    g_on.store(false, std::memory_order_release);
    g_ring.reset();
    std::fill(std::begin(t_open), std::end(t_open), OpenBuf{});
    t_cmd_failed = false;
    t_failure_logged = false;
    g_head.store(0, std::memory_order_relaxed);
    g_published.store(0, std::memory_order_relaxed);
    g_tail.store(0, std::memory_order_relaxed);
    g_wake.store(0, std::memory_order_relaxed);
    g_stop.store(false, std::memory_order_relaxed);
    g_stopping.store(false, std::memory_order_relaxed);
    g_owner = std::thread::id{};
    g_owner_set = false;
#if NXRT_CMD_TEST_SEAM
    g_test_worker_waiting.store(false, std::memory_order_relaxed);
#endif
    NXLOG_I(kTag, "record thread off");
    return drained;
}

bool active() { return g_on.load(std::memory_order_acquire) && !g_worker_failed.load(std::memory_order_acquire) && !g_dead.load(std::memory_order_acquire); }

bool failed() { return g_worker_failed.load(std::memory_order_acquire) || g_dead.load(std::memory_order_acquire); }

bool sync_unlocked() {
    if (!g_on.load(std::memory_order_acquire)) return true;
    if (g_worker_failed.load(std::memory_order_acquire) || g_dead.load(std::memory_order_acquire)) return false;
    const uint64_t target = g_head.load(std::memory_order_acquire);
    publish_at_least(target);
    return wait_tail_checked(target);
}

VkResult begin(VkCommandBuffer cb, const VkCommandBufferBeginInfo* bi) {
    std::lock_guard lk(g_lifecycle_mu);
    if (!g_on.load(std::memory_order_acquire)) return vkBeginCommandBuffer(cb, bi);
    if (!cb) {
        NXLOG_E(kTag, "begin: null command buffer");
        return VK_ERROR_UNKNOWN;
    }
    if (g_worker_failed.load(std::memory_order_acquire) || g_dead.load(std::memory_order_acquire)) {
        NXLOG_E(kTag, "begin: the record thread has stopped; recording cannot continue");
        return VK_ERROR_UNKNOWN;
    }
    if (g_stopping.load(std::memory_order_acquire)) {
        NXLOG_E(kTag, "begin: the record thread is stopping");
        return VK_ERROR_UNKNOWN;
    }
    if (!g_owner_set) {
        g_owner = std::this_thread::get_id();
        g_owner_set = true;
    } else if (g_owner != std::this_thread::get_id()) {
        NXLOG_E(kTag, "begin: command buffers are recorded by one producer thread only");
        return VK_ERROR_UNKNOWN;
    }
    if (bi && (bi->pNext || bi->pInheritanceInfo)) {
        if (!sync_unlocked()) {
            note_failure();
            return VK_ERROR_UNKNOWN;
        }
        return vkBeginCommandBuffer(cb, bi);
    }
    if (queued(cb)) {
        NXLOG_E(kTag, "begin: the command buffer is already open");
        return VK_ERROR_UNKNOWN;
    }
    const bool had_open = open_any();
    if (!sync_unlocked()) {
        note_failure();
        return VK_ERROR_UNKNOWN;
    }
#if NXRT_CMD_TEST_SEAM
    const VkResult injected = static_cast<VkResult>(g_test_next_begin.exchange(static_cast<int>(VK_SUCCESS), std::memory_order_acq_rel));
    const VkResult r = injected != VK_SUCCESS ? injected : vkBeginCommandBuffer(cb, bi);
#else
    const VkResult r = vkBeginCommandBuffer(cb, bi);
#endif
    if (r != VK_SUCCESS) {
        NXLOG_E(kTag, "vkBeginCommandBuffer failed (%d)", static_cast<int>(r));
        return r;
    }
    const uint64_t session = g_session.load(std::memory_order_acquire);
    OpenBuf* slot = nullptr;
    for (OpenBuf& e : t_open)
        if (!slot && (e.cb == VK_NULL_HANDLE || e.session != session)) slot = &e;
    if (!slot) {
        NXLOG_E(kTag, "begin: too many open command buffers for the record thread");
        vkEndCommandBuffer(cb);
        return VK_ERROR_UNKNOWN;
    }
    slot->cb = cb;
    slot->session = session;
    if (!had_open) {
        t_cmd_failed = false;
        t_failure_logged = false;
    }
    return VK_SUCCESS;
}

VkResult end(VkCommandBuffer cb) {
    std::lock_guard lk(g_lifecycle_mu);
    if (!g_on.load(std::memory_order_acquire)) return vkEndCommandBuffer(cb);
    if (!queued(cb)) return vkEndCommandBuffer(cb);
    const uint64_t session = g_session.load(std::memory_order_acquire);
    OpenBuf* slot = nullptr;
    for (OpenBuf& e : t_open)
        if (e.cb == cb && e.session == session) {
            slot = &e;
            break;
        }
    const bool failed_before = t_cmd_failed;
    const bool synced = sync_unlocked();
    const bool worker_bad = g_worker_failed.load(std::memory_order_acquire) || g_dead.load(std::memory_order_acquire);
    if (slot) {
        slot->cb = VK_NULL_HANDLE;
        slot->session = 0;
    }
    if (!synced || failed_before || worker_bad) {
        note_failure();
        return VK_ERROR_UNKNOWN;
    }
#if NXRT_CMD_TEST_SEAM
    const VkResult injected = static_cast<VkResult>(g_test_next_end.exchange(static_cast<int>(VK_SUCCESS), std::memory_order_acq_rel));
    if (injected != VK_SUCCESS) {
        NXLOG_E(kTag, "vkEndCommandBuffer failed (%d)", static_cast<int>(injected));
        return injected;
    }
#endif
    const VkResult r = vkEndCommandBuffer(cb);
    if (r != VK_SUCCESS) NXLOG_E(kTag, "vkEndCommandBuffer failed (%d)", static_cast<int>(r));
    return r;
}

bool sync() {
    if (t_record_thread) return sync_unlocked();
    std::lock_guard lk(g_lifecycle_mu);
    return sync_unlocked();
}

bool abandon() {
    std::lock_guard lk(g_lifecycle_mu);
    bool ok = true;
    if (g_on.load(std::memory_order_acquire)) ok = sync_unlocked();
    std::fill(std::begin(t_open), std::end(t_open), OpenBuf{});
    t_cmd_failed = false;
    t_failure_logged = false;
    return ok;
}

void push_template(VkCommandBuffer cb, VkDescriptorUpdateTemplate tpl, VkPipelineLayout layout, uint32_t set, const void* data, size_t bytes) {
    if (queued(cb)) {
        if (emit(cb, [=](VkCommandBuffer c, Reader r) { vkCmdPushDescriptorSetWithTemplateKHR(c, tpl, layout, set, r.take<std::byte>(bytes)); },
                 {Span{data, bytes}}))
            return;
        if (!sync()) {
            note_failure();
            return;
        }
    }
    vkCmdPushDescriptorSetWithTemplateKHR(cb, tpl, layout, set, data);
}

void update_template(VkDevice dev, VkDescriptorSet ds, VkDescriptorUpdateTemplate tpl, const void* data, size_t bytes) {
    if (!dev) {
        NXLOG_E(kTag, "update_template: no device");
        return;
    }
    if (open_any()) {
        if (emit(VK_NULL_HANDLE, [=](VkCommandBuffer, Reader r) { vkUpdateDescriptorSetWithTemplate(dev, ds, tpl, r.take<std::byte>(bytes)); },
                 {Span{data, bytes}}))
            return;
        if (!sync()) {
            note_failure();
            return;
        }
        check_direct_update_order();
        vkUpdateDescriptorSetWithTemplate(dev, ds, tpl, data);
        return;
    }
    if (pending_records()) {
        if (!sync()) {
            note_failure();
            return;
        }
    }
    check_direct_update_order();
    vkUpdateDescriptorSetWithTemplate(dev, ds, tpl, data);
}

#if NXRT_CMD_TEST_SEAM
void test_set_next_begin_result(VkResult r) { g_test_next_begin.store(static_cast<int>(r), std::memory_order_release); }
void test_set_next_end_result(VkResult r) { g_test_next_end.store(static_cast<int>(r), std::memory_order_release); }
void test_arm_worker_failure(int64_t after_records) {
    g_test_fail_after.store(after_records < 0 ? -1 : static_cast<int64_t>(g_test_records.load(std::memory_order_relaxed)) + after_records,
                            std::memory_order_release);
}
uint64_t test_records_recorded() { return g_test_records.load(std::memory_order_acquire); }
bool test_worker_waiting() { return g_test_worker_waiting.load(std::memory_order_acquire); }
bool test_is_queued(VkCommandBuffer cb) { return queued(cb); }
void test_set_worker_pause(bool pause) { g_test_worker_pause.store(pause, std::memory_order_release); }
uint64_t test_sync_waiters() { return g_test_sync_waiters.load(std::memory_order_acquire); }
void test_expect_records_before_direct_update(uint64_t records) { g_test_expect_before_direct.store(static_cast<int64_t>(records), std::memory_order_release); }
void test_clear_direct_update_expectation() { g_test_expect_before_direct.store(-1, std::memory_order_release); }
uint64_t test_order_violations() { return g_test_order_violations.load(std::memory_order_acquire); }
#endif

}  // namespace nxrt::nvn::be::gpu::cmdq
