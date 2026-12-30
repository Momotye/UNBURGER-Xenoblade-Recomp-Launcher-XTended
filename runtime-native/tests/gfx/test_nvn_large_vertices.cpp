// SPDX-License-Identifier: GPL-3.0-or-later
// Bounded 16 MiB mirror window for an oversized vertex stream, exercised on a real heap pool
// (mem::heap_create + heap_commit + heap_private_view import) with synthetic SPIR-V and validation active.
// A known DrawArrays/DrawElements reach below the window cuts the binding; a wider reach and 32-bit indices fall
// back to the full binding. If the heap section cannot be imported on this GPU (shared memfd view), the test
// records the skip condition; the dedicated import probe records the failure.
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include "nxrt/win_compat.h"
#endif

#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "nvn_app.h"
#include "nvn_gpu_internal.h"
#include "nxrt/config.h"
#include "nxrt/memory.h"
#include "nxrt/nvn_backend.h"
#include "stage_a_gap_spirv.inc"
#include "test_framework.h"
NXTEST_GROUP(gfx_nvn_large_vertices)

using namespace nvnapp;
namespace fs = std::filesystem;
namespace gpu = nxrt::nvn::be::gpu;

namespace {

constexpr int kW = 64, kH = 48;
constexpr uint64_t MiB = 1ull << 20;

struct Block {
    std::vector<uint8_t> code, control;
    std::vector<uint32_t> spirv;
    std::string hash;
};
void put32(std::vector<uint8_t>& v, size_t off, uint32_t x) { std::memcpy(v.data() + off, &x, 4); }
void put16(std::vector<uint8_t>& v, size_t off, uint16_t x) { std::memcpy(v.data() + off, &x, 2); }
Block make_block(uint8_t seed, int stage, const uint32_t* words, size_t count) {
    Block b;
    b.code.resize(0x100);
    for (size_t i = 0; i < b.code.size(); ++i) b.code[i] = static_cast<uint8_t>(seed * 31 + i * 7);
    b.control.assign(0xe0, 0);
    put32(b.control, 0, nxrt::nvn::be::kShaderControlMagic);
    put32(b.control, 4, 201);
    put32(b.control, 8, 20);
    put32(b.control, 0x38, 0x100);
    put32(b.control, 0x44, 0x100);
    put16(b.control, 0x56, static_cast<uint16_t>(stage));
    b.spirv.assign(words, words + count);
    b.hash = nxrt::nvn::be::shader_hash(b.code.data(), static_cast<uint32_t>(b.code.size()));
    return b;
}

struct Fixture {
    fs::path dir;
    Block tri_vs, tri_fs;
    bool ok = false;
    Fixture() {
        nxrt::config_set("memory", "heap_section", "auto");
        nxrt::config_set("nvn", "pool_mirror", "on");
        nxrt::config_set("nvn", "mirror_capture", "1");
        nxrt::config_set("nvn", "mirror_max_bind_mb", "16");     // cap below the 24 MiB binding
        nxrt::config_set("nvn", "pool_import_granule_mb", "16"); // one 16 MiB mirror chunk plus 12 MiB overlap
        nxrt::config_set("nvn", "pool_import_chunk_mb", "0");
        nxrt::config_set("nvn", "pool_prefetch", "0");
        nxrt::config_set("nvn", "pool_prefetch_init", "0");
        nxrt::config_set("nvn", "snapshot_instances", "0");
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        dir = fs::temp_directory_path() / ("nxrt_large_vertices_" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(stamp));
        std::error_code ec;
        fs::create_directories(dir, ec);
        tri_vs = make_block(31, 0, kSpvGapTriVs, sizeof(kSpvGapTriVs) / 4);
        tri_fs = make_block(32, 1, kSpvGapTriFs, sizeof(kSpvGapTriFs) / 4);
        std::string tsv = "hash\tstage\tstatus\tresources\n";
        for (Block* b : {&tri_vs, &tri_fs}) {
            std::ofstream(dir / (b->hash + ".spv"), std::ios::binary)
                .write(reinterpret_cast<const char*>(b->spirv.data()), static_cast<std::streamsize>(b->spirv.size() * 4));
            tsv += b->hash + "\t-\tok\t\n";
        }
        std::ofstream(dir / "results.tsv", std::ios::binary) << tsv;
        const std::string d = dir.generic_string();
        _putenv_s("NXRT_NVN_SHADER_CACHE", d.c_str());
        nxrt::config_set("nvn", "shader_cache", d.c_str());
        nxrt::config_set("nvn", "shader_order", "");
        nxrt::config_set("nvn", "shader_pack", "false");
        nxrt::config_set("nvn", "ondemand", "0");
        if (!nxrt::nvn::be::shader_cache().is_open()) nxrt::nvn::be::shader_cache().open(d);
        ok = nxrt::nvn::be::shader_cache().is_open() && nxrt::nvn::be::shader_cache().dir() == d;
    }
    ~Fixture() {
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
    App::ShaderBlob blob(const Block& b) const { return App::ShaderBlob{b.code, b.control, "", ""}; }
};
Fixture& fixture() {
    static Fixture f;
    return f;
}

void bind_defaults(App& app, NVNcommandBuffer* c) {
    auto& api = app.api;
    NVNblendState bs; api.nvnBlendStateSetDefaults(&bs);
    NVNcolorState cs; api.nvnColorStateSetDefaults(&cs);
    NVNchannelMaskState ms; api.nvnChannelMaskStateSetDefaults(&ms);
    NVNpolygonState ps; api.nvnPolygonStateSetDefaults(&ps);
    api.nvnPolygonStateSetCullFace(&ps, NVN_FACE_NONE);
    NVNdepthStencilState ds; api.nvnDepthStencilStateSetDefaults(&ds);
    NVNmultisampleState mss; api.nvnMultisampleStateSetDefaults(&mss);
    api.nvnCommandBufferBindBlendState(c, &bs);
    api.nvnCommandBufferBindColorState(c, &cs);
    api.nvnCommandBufferBindChannelMaskState(c, &ms);
    api.nvnCommandBufferBindPolygonState(c, &ps);
    api.nvnCommandBufferBindDepthStencilState(c, &ds);
    api.nvnCommandBufferBindMultisampleState(c, &mss);
    api.nvnCommandBufferSetTexturePool(c, app.tex_pool.get());
    api.nvnCommandBufferSetSamplerPool(c, app.smp_pool.get());
    NVNvertexAttribState a;
    api.nvnVertexAttribStateSetDefaults(&a);
    api.nvnVertexAttribStateSetFormat(&a, NVN_FORMAT_RGB32F, 0);
    api.nvnVertexAttribStateSetStreamIndex(&a, 0);
    NVNvertexStreamState s;
    api.nvnVertexStreamStateSetDefaults(&s);
    api.nvnVertexStreamStateSetStride(&s, 12);
    api.nvnCommandBufferBindVertexAttribState(c, 1, &a);
    api.nvnCommandBufferBindVertexStreamState(c, 1, &s);
}

template <class Record>
bool frame(App& app, Record&& record, std::vector<uint8_t>* px) {
    const int idx = app.acquire();
    if (idx < 0) return false;
    auto cb = app.make_cmdbuf();
    if (!cb) return false;
    NVNcommandBuffer* c = cb->obj.get();
    NVNtexture* targets[] = {app.window_textures[idx]->obj.get()};
    app.api.nvnCommandBufferBeginRecording(c);
    app.api.nvnCommandBufferSetRenderTargets(c, 1, targets, nullptr, nullptr, nullptr);
    app.api.nvnCommandBufferSetViewport(c, 0, 0, kW, kH);
    app.api.nvnCommandBufferSetScissor(c, 0, 0, kW, kH);
    const float black[4] = {0, 0, 0, 1};
    app.api.nvnCommandBufferClearColor(c, 0, black, NVN_CLEAR_COLOR_MASK_RGBA);
    bind_defaults(app, c);
    record(c);
    app.end_and_submit(*cb);
    const bool got = app.present_and_capture(idx, px);
    app.finish();
    return got;
}

size_t magenta_count(const std::vector<uint8_t>& px) {
    size_t n = 0;
    for (size_t i = 0; i + 3 < px.size(); i += 4)
        if (px[i] == 255 && px[i + 1] == 0 && px[i + 2] == 255) ++n;
    return n;
}

}  // namespace

NXTEST(oversized_vertex_stream_window_and_fallbacks) {
    Fixture& fx = fixture();
    REQUIRE(fx.ok);
    nxrt::mem::shutdown();
    CHECK(nxrt::mem::init());
    constexpr uint64_t kHeapBytes = 64 * MiB;
    CHECK(nxrt::mem::heap_create(kHeapBytes));
    const bool section = nxrt::mem::heap_has_section();
    std::printf("    heap: %s, reserved %llu MiB\n", section ? "shared section" : "private memory",
                static_cast<unsigned long long>(nxrt::mem::heap_reserved() >> 20));
    CHECK(nxrt::mem::heap_commit(0, kHeapBytes));
    App app;
    App::Opts o;
    o.width = kW;
    o.height = kH;
    o.private_pool_memory = true;
    REQUIRE(app.init(o));
    App::ShaderBlob vs = fx.blob(fx.tri_vs), fsh = fx.blob(fx.tri_fs);
    auto prog = app.make_program({&vs, &fsh});
    REQUIRE(prog != nullptr);

    constexpr uint64_t kPoolBytes = 40 * MiB;
    auto pool = std::make_unique<NVNmemoryPool>();
    std::memset(pool.get(), 0, sizeof(NVNmemoryPool));
    NVNmemoryPoolBuilder b;
    app.api.nvnMemoryPoolBuilderSetDevice(&b, app.device.get());
    app.api.nvnMemoryPoolBuilderSetDefaults(&b);
    app.api.nvnMemoryPoolBuilderSetStorage(&b, reinterpret_cast<void*>(nxrt::mem::kHeapBase), kPoolBytes);
    app.api.nvnMemoryPoolBuilderSetFlags(&b, NVN_MEMORY_POOL_FLAGS_CPU_UNCACHED | NVN_MEMORY_POOL_FLAGS_GPU_CACHED);
    REQUIRE(app.api.nvnMemoryPoolInitialize(pool.get(), &b));
    const uint64_t base = app.api.nvnMemoryPoolGetBufferAddress(pool.get());
    uint8_t* heap = reinterpret_cast<uint8_t*>(nxrt::mem::kHeapBase);
    constexpr uint64_t kDataOff = 0x1000;
    const float left[] = {-1, -1, 0, 0, -1, 0, 0, 1, 0, -1, -1, 0, 0, 1, 0, -1, 1, 0};
    std::memcpy(heap + kDataOff, left, sizeof left);
    constexpr uint64_t kBindingBytes = 24 * MiB;
    // A wider known reach (> 16 MiB needed bytes) at a valid offset in the same 24 MiB binding.
    constexpr uint32_t kWideFirst = 1400000;
    std::memcpy(heap + kDataOff + static_cast<uint64_t>(kWideFirst) * 12, left, sizeof left);

    // Detect whether this GPU can import the production heap view at all; the separate import probe reports
    // a failure of that view. If the import fails here, skip this window test.
    gpu::BufRef probe;
    VkBuffer dummy = VK_NULL_HANDLE;
    gpu::run_on_render_thread([&] {
        dummy = gpu::dummy_buffer();
        probe = gpu::resolve_buffer(base + kDataOff, 4096);
    });
    const auto st_import = nxrt::nvn::backend_stats();
    std::printf("    production heap import: ok %d dummy %d, imports %llu unresolved %llu\n", probe.ok ? 1 : 0,
                probe.buffer == dummy ? 1 : 0, static_cast<unsigned long long>(gpu::pool_imports()),
                static_cast<unsigned long long>(st_import.unresolved_addresses));
    if (!probe.ok || probe.buffer == dummy || probe.buffer == VK_NULL_HANDLE) {
        app.api.nvnMemoryPoolFinalize(pool.get());
        app.shutdown();
        nxrt::mem::shutdown();
        nxtest::skip("production heap section view is not importable on this GPU (shared memfd mapping)");
        return;
    }
    uint64_t cuts0 = 0, refusals0 = 0;
    gpu::replay_vertex_window_stats(&cuts0, &refusals0);
    const auto st0 = nxrt::nvn::backend_stats();
    std::vector<uint8_t> px;
    auto bind_input = [&](NVNcommandBuffer* c) {
        NVNvertexAttribState a;
        app.api.nvnVertexAttribStateSetDefaults(&a);
        app.api.nvnVertexAttribStateSetFormat(&a, NVN_FORMAT_RGB32F, 0);
        app.api.nvnVertexAttribStateSetStreamIndex(&a, 0);
        NVNvertexStreamState s;
        app.api.nvnVertexStreamStateSetDefaults(&s);
        app.api.nvnVertexStreamStateSetStride(&s, 12);
        app.api.nvnCommandBufferBindVertexAttribState(c, 1, &a);
        app.api.nvnCommandBufferBindVertexStreamState(c, 1, &s);
        app.api.nvnCommandBufferBindVertexBuffer(c, 0, base + kDataOff, kBindingBytes);
    };
    // 1. Known reach 0..6 vertices: 72 bytes, fits the bounded window.
    REQUIRE(frame(app, [&](NVNcommandBuffer* c) {
        app.api.nvnCommandBufferBindProgram(c, prog.get(), NVN_SHADER_STAGE_VERTEX_BIT | NVN_SHADER_STAGE_FRAGMENT_BIT);
        bind_input(c);
        app.api.nvnCommandBufferDrawArrays(c, NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 6);
    }, &px));
    uint64_t cuts1 = 0, refusals1 = 0;
    gpu::replay_vertex_window_stats(&cuts1, &refusals1);
    std::printf("    fast path: magenta %zu, window cuts +%llu, refusals +%llu\n", magenta_count(px),
                static_cast<unsigned long long>(cuts1 - cuts0), static_cast<unsigned long long>(refusals1 - refusals0));
    CHECK_EQ(magenta_count(px), size_t(32) * kH);
    CHECK_EQ(cuts1 - cuts0, 1ull);
    CHECK_EQ(refusals1 - refusals0, 0ull);

    // 2. Wider known reach: 1,400,000 * 12 + 72 bytes > 16 MiB -> conservative full binding.
    REQUIRE(frame(app, [&](NVNcommandBuffer* c) {
        app.api.nvnCommandBufferBindProgram(c, prog.get(), NVN_SHADER_STAGE_VERTEX_BIT | NVN_SHADER_STAGE_FRAGMENT_BIT);
        bind_input(c);
        app.api.nvnCommandBufferDrawArrays(c, NVN_DRAW_PRIMITIVE_TRIANGLES, kWideFirst, 6);
    }, &px));
    uint64_t cuts2 = 0, refusals2 = 0;
    gpu::replay_vertex_window_stats(&cuts2, &refusals2);
    std::printf("    wider reach: window cuts +%llu, refusals +%llu\n",
                static_cast<unsigned long long>(cuts2 - cuts1), static_cast<unsigned long long>(refusals2 - refusals1));
    CHECK_EQ(cuts2 - cuts1, 0ull);
    CHECK_EQ(refusals2 - refusals1, 1ull);

    // 3. 32-bit indices: unknown reach is never truncated; full binding is used, and the indices still draw.
    NVNvertexAttribState a;
    app.api.nvnVertexAttribStateSetDefaults(&a);
    app.api.nvnVertexAttribStateSetFormat(&a, NVN_FORMAT_RGB32F, 0);
    app.api.nvnVertexAttribStateSetStreamIndex(&a, 0);
    NVNvertexStreamState s;
    app.api.nvnVertexStreamStateSetDefaults(&s);
    app.api.nvnVertexStreamStateSetStride(&s, 12);
    const uint32_t idx[6] = {0, 1, 2, 3, 4, 5};
    App::Buf ib = app.make_buffer(sizeof idx, idx);
    REQUIRE(frame(app, [&](NVNcommandBuffer* c) {
        app.api.nvnCommandBufferBindProgram(c, prog.get(), NVN_SHADER_STAGE_VERTEX_BIT | NVN_SHADER_STAGE_FRAGMENT_BIT);
        app.api.nvnCommandBufferBindVertexAttribState(c, 1, &a);
        app.api.nvnCommandBufferBindVertexStreamState(c, 1, &s);
        app.api.nvnCommandBufferBindVertexBuffer(c, 0, base + kDataOff, kBindingBytes);
        app.api.nvnCommandBufferDrawElements(c, NVN_DRAW_PRIMITIVE_TRIANGLES, NVN_INDEX_TYPE_UNSIGNED_INT, 6, ib.address);
    }, &px));
    uint64_t cuts3 = 0, refusals3 = 0;
    gpu::replay_vertex_window_stats(&cuts3, &refusals3);
    std::printf("    index32: magenta %zu, window cuts +%llu, refusals +%llu\n", magenta_count(px),
                static_cast<unsigned long long>(cuts3 - cuts2), static_cast<unsigned long long>(refusals3 - refusals2));
    CHECK(magenta_count(px) > 0);
    CHECK_EQ(cuts3 - cuts2, 0ull);
    CHECK(refusals3 > refusals2);

    const auto st1 = nxrt::nvn::backend_stats();
    const auto v = app.validation();
    std::printf("    imports %llu, unresolved %llu, draws %llu, validation %llu errors, %llu warnings %s\n",
                static_cast<unsigned long long>(gpu::pool_imports()), static_cast<unsigned long long>(st1.unresolved_addresses),
                static_cast<unsigned long long>(st1.draws - st0.draws), static_cast<unsigned long long>(v.errors),
                static_cast<unsigned long long>(v.warnings), v.first_error.c_str());
    CHECK(gpu::pool_imports() > 0);
    CHECK_EQ(st1.unresolved_addresses - st_import.unresolved_addresses, 0ull);
    CHECK_EQ(v.errors, 0ull);
    CHECK_EQ(v.warnings, 0ull);
    app.api.nvnMemoryPoolFinalize(pool.get());
    app.shutdown();
    nxrt::mem::shutdown();
}
