// SPDX-License-Identifier: GPL-3.0-or-later
#include "gpu_trace.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <memory>
#include <mutex>
#include <type_traits>

namespace nxrt::gfx::gputrace {
namespace {

constexpr uint32_t kEntries = 1u << 17;   // several frames of commands
constexpr uint32_t kArgs = 9;

struct Entry {
    const char* name;   // null: a Device::cmd_checkpoint, its text is in the tags
    VkCommandBuffer cb;
    uint32_t n;
    uint32_t nargs;
    uint64_t a[kArgs];
};

std::atomic<uint32_t> g_seq{0};
std::atomic<uint32_t> g_checkpoint_seq{0};
std::atomic<bool> g_on{false};
std::unique_ptr<Entry[]> g_log;
uint64_t g_logged = 0;                          // under g_mu
std::mutex g_mu;
VkBuffer g_buf = VK_NULL_HANDLE;
const volatile uint32_t* g_words = nullptr;
const std::vector<std::string>* g_tags = nullptr;

void put(Entry* e, uint64_t v) { if (e->nargs < kArgs) e->a[e->nargs++] = v; }

template <class T>
void arg(Entry* e, T v) {
    if constexpr (std::is_enum_v<T> || std::is_integral_v<T>) put(e, static_cast<uint64_t>(v));
    else if constexpr (std::is_same_v<T, VkBuffer> || std::is_same_v<T, VkImage> || std::is_same_v<T, VkQueryPool>) put(e, reinterpret_cast<uint64_t>(v));
}
void arg(Entry* e, const VkBufferCopy* p) { put(e, p->srcOffset); put(e, p->dstOffset); put(e, p->size); }
void arg(Entry* e, const VkBufferImageCopy* p) { put(e, p->bufferOffset); put(e, p->imageExtent.width); put(e, p->imageExtent.height); }
void arg(Entry* e, const VkImageCopy* p) { put(e, p->extent.width); put(e, p->extent.height); }
void arg(Entry* e, const VkRenderingInfo* p) {
    put(e, p->renderArea.extent.width);
    put(e, p->renderArea.extent.height);
    put(e, p->colorAttachmentCount);
    for (uint32_t i = 0; i < std::min(p->colorAttachmentCount, 2u); ++i) put(e, p->pColorAttachments[i].imageLayout);
    put(e, p->pDepthAttachment ? 1 : 0);
}
void arg(Entry* e, const VkDependencyInfo* p) {
    put(e, p->memoryBarrierCount);
    put(e, p->bufferMemoryBarrierCount);
    put(e, p->imageMemoryBarrierCount);
    if (!p->imageMemoryBarrierCount) return;
    put(e, reinterpret_cast<uint64_t>(p->pImageMemoryBarriers[0].image));
    put(e, p->pImageMemoryBarriers[0].oldLayout);
    put(e, p->pImageMemoryBarriers[0].newLayout);
}

PFN_vkCmdWriteBufferMarkerAMD g_mark = nullptr;

Entry* log(VkCommandBuffer cb, const char* name, uint32_t n) {   // under g_mu
    Entry* e = &g_log[g_logged++ % kEntries];
    *e = {name, cb, n, 0, {}};
    return e;
}

void VKAPI_PTR WriteBufferMarkerAMDHook(VkCommandBuffer cb, VkPipelineStageFlagBits stage, VkBuffer b, VkDeviceSize off, uint32_t n) {
    if (on() && b == g_buf && off == 0) {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_log) log(cb, nullptr, n);
    }
    if (g_mark) g_mark(cb, stage, b, off, n);
}

template <class P>
struct Cmd;
template <class... A>
struct Cmd<void(VKAPI_PTR*)(VkCommandBuffer, A...)> {
    using P = void(VKAPI_PTR*)(VkCommandBuffer, A...);
    template <P* Real, const char* const* Name>
    static void VKAPI_PTR call(VkCommandBuffer cb, A... a) {
        if (!on() || !g_log) {
            (*Real)(cb, a...);
            return;
        }
        const uint32_t n = next();
        {
            std::lock_guard<std::mutex> lk(g_mu);
            if (g_log) {
                Entry* e = log(cb, *Name, n);
                (void)e;
                (arg(e, a), ...);
            }
        }
        if (g_mark) g_mark(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, g_buf, 0, n);
        (*Real)(cb, a...);
        if (g_mark) g_mark(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g_buf, 4, n);
    }
};

#define NXRT_TRACED(X)                                                                                                            \
    X(BeginRendering) X(EndRendering) X(Draw) X(DrawIndexed) X(DrawIndirect) X(DrawIndexedIndirect) X(DrawIndirectCount)          \
    X(DrawIndexedIndirectCount) X(DrawIndirectByteCountEXT) X(Dispatch) X(DispatchIndirect) X(CopyBuffer) X(CopyImage)            \
    X(CopyBufferToImage) X(CopyImageToBuffer) X(CopyBufferToImage2) X(CopyImageToBuffer2) X(BlitImage) X(ResolveImage)            \
    X(FillBuffer) X(UpdateBuffer) X(ClearAttachments) X(ClearColorImage) X(ClearDepthStencilImage) X(PipelineBarrier)             \
    X(PipelineBarrier2) X(BeginQuery) X(EndQuery) X(BeginQueryIndexedEXT) X(EndQueryIndexedEXT) X(CopyQueryPoolResults)           \
    X(ResetQueryPool) X(BeginTransformFeedbackEXT) X(EndTransformFeedbackEXT)

namespace real {
#define X(n) PFN_vkCmd##n n = nullptr;
NXRT_TRACED(X)
#undef X
}  // namespace real
namespace name {
#define X(n) constexpr const char* n = #n;
NXRT_TRACED(X)
#undef X
}  // namespace name

std::string text(const Entry& e) {
    if (!e.name) {
        if (!g_tags || g_tags->empty()) return {};
        return (*g_tags)[(e.n & ~kCheckpointBit) % g_tags->size()];
    }
    std::string s = e.name;
    char b[24];
    for (uint32_t i = 0; i < e.nargs; ++i) {
        std::snprintf(b, sizeof b, e.a[i] > 0xFFFFFF ? " %llx" : " %llu", static_cast<unsigned long long>(e.a[i]));
        s += b;
    }
    return s;
}

}  // namespace

bool on() { return g_on.load(std::memory_order_relaxed); }
uint32_t next() { return g_seq.fetch_add(1, std::memory_order_relaxed) + 1; }
uint32_t next_checkpoint() {
    uint32_t low = (g_checkpoint_seq.fetch_add(1, std::memory_order_relaxed) + 1) & ~kCheckpointBit;
    if (!low) low = 1;
    return kCheckpointBit | low;
}
uint32_t last() { return g_seq.load(std::memory_order_relaxed); }

void install(const Buffer& marker, const std::vector<std::string>* tags) {
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_on.load(std::memory_order_relaxed)) return;
    g_log = std::make_unique<Entry[]>(kEntries);
    g_logged = 0;
    g_seq.store(0, std::memory_order_relaxed);
    g_checkpoint_seq.store(0, std::memory_order_relaxed);
    g_buf = marker.buffer;
    g_words = static_cast<const volatile uint32_t*>(marker.mapped);
    g_tags = tags;
    g_mark = vkCmdWriteBufferMarkerAMD;
    vkCmdWriteBufferMarkerAMD = &WriteBufferMarkerAMDHook;
#define X(n) \
    real::n = vkCmd##n; \
    if (real::n) vkCmd##n = &Cmd<PFN_vkCmd##n>::call<&real::n, &name::n>;
    NXRT_TRACED(X)
#undef X
    g_on.store(true, std::memory_order_relaxed);
}

void uninstall() {
    std::lock_guard<std::mutex> lk(g_mu);
    if (!g_on.load(std::memory_order_relaxed)) return;
    g_on.store(false, std::memory_order_relaxed);
#define X(n) \
    if (real::n && vkCmd##n == &Cmd<PFN_vkCmd##n>::call<&real::n, &name::n>) vkCmd##n = real::n; \
    real::n = nullptr;
    NXRT_TRACED(X)
#undef X
    if (g_mark && vkCmdWriteBufferMarkerAMD == &WriteBufferMarkerAMDHook) vkCmdWriteBufferMarkerAMD = g_mark;
    g_mark = nullptr;
    g_words = nullptr;
    g_tags = nullptr;
    g_buf = VK_NULL_HANDLE;
    g_log.reset();
    g_logged = 0;
}

std::string report() {
    if (!on()) return {};
    std::lock_guard<std::mutex> lk(g_mu);
    if (!g_words || !g_log || !g_tags) return {};
    const uint32_t reached = g_words[0], done = g_words[1];
    const uint64_t first = g_logged > kEntries ? g_logged - kEntries : 0;
    uint64_t at_reached = UINT64_MAX, at_done = UINT64_MAX;
    for (uint64_t i = g_logged; i-- > first;) {
        const uint32_t n = g_log[i % kEntries].n;
        if (n == reached) at_reached = i;
        if (n == done) at_done = i;
        if (at_reached != UINT64_MAX && at_done != UINT64_MAX) break;
    }
    std::string out = "GPU started #" + std::to_string(reached) + ", last finished #" + std::to_string(done) + ", recorded up to #" + std::to_string(last()) + "\n";
    // Commands in the order they were recorded; command buffers on different threads can interleave, so each line names its command buffer.
    const auto list = [&](const char* title, uint64_t from, uint64_t to) {
        out += title;
        for (uint64_t i = std::max(from, first); i < std::min(to, g_logged); ++i) {
            const Entry& e = g_log[i % kEntries];
            char b[64];
            std::snprintf(b, sizeof b, "%s%s [%05llx] #%u ", e.n == done ? "finished>" : "         ", e.n == reached ? "started>" : "        ",
                          static_cast<unsigned long long>(reinterpret_cast<uint64_t>(e.cb) >> 4 & 0xFFFFF), e.n);
            out += b + text(e) + "\n";
        }
    };
    const auto back = [](uint64_t i, uint64_t n) { return i > n ? i - n : 0; };
    if (at_done == UINT64_MAX || at_reached == UINT64_MAX) return out + "  those commands are no longer known\n";
    if (at_reached >= at_done && at_reached - at_done < 600) {
        list("commands from before the last finished one to after the last started one:\n", back(at_done, 160), at_reached + 60);
    } else {
        list("around the last finished command:\n", back(at_done, 160), at_done + 60);
        list("around the last started command:\n", back(at_reached, 60), at_reached + 60);
    }
    return out;
}

}  // namespace nxrt::gfx::gputrace
