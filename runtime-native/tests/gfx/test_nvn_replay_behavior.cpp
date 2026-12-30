// SPDX-License-Identifier: GPL-3.0-or-later
// Synthetic NVN replay behaviour without the game shader corpus: isolated occlusion-query windows built from the test
// SPIR-V shaders of stage_a_gap_spirv.inc, with validation enabled. The fixtures live in a temporary shader cache.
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
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>
#ifndef _WIN32
#include <sys/wait.h>
#endif

#include "nvn_app.h"
#include "nvn_gpu_internal.h"
#include "nvn_pipeline.h"
#include "nvn_shaders.h"
#include "nxrt/config.h"
#include "stage_a_gap_spirv.inc"
#include "test_framework.h"
NXTEST_GROUP(gfx_nvn_replay_behavior)

using namespace nvnapp;
namespace fs = std::filesystem;
namespace gpu = nxrt::nvn::be::gpu;

namespace {

constexpr uint64_t kUntouched = 0xeeeeeeeeeeeeeeeeull;

uint64_t report_word(const std::vector<uint8_t>& mem, size_t offset) {
    uint64_t v = 0;
    std::memcpy(&v, mem.data() + offset, sizeof v);
    return v;
}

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
    Block tri_vs, tri_fs, full_vs, tex_fs;
    bool ok = false;
    Fixture() {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        dir = fs::temp_directory_path() / ("nxrt_replay_behavior_" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(stamp));
        std::error_code ec;
        fs::create_directories(dir, ec);
        tri_vs = make_block(7, 0, kSpvGapTriVs, sizeof(kSpvGapTriVs) / 4);
        tri_fs = make_block(8, 1, kSpvGapTriFs, sizeof(kSpvGapTriFs) / 4);
        full_vs = make_block(9, 0, kSpvGapFullscreenVs, sizeof(kSpvGapFullscreenVs) / 4);
        tex_fs = make_block(10, 1, kSpvGapTexFs, sizeof(kSpvGapTexFs) / 4);
        std::string tsv = "hash\tstage\tstatus\tresources\n";
        for (Block* b : {&tri_vs, &tri_fs, &full_vs, &tex_fs}) {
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
    NVNvertexAttribState attr;
    api.nvnVertexAttribStateSetDefaults(&attr);
    api.nvnVertexAttribStateSetFormat(&attr, NVN_FORMAT_RGB32F, 0);
    api.nvnVertexAttribStateSetStreamIndex(&attr, 0);
    NVNvertexStreamState stream;
    api.nvnVertexStreamStateSetDefaults(&stream);
    api.nvnVertexStreamStateSetStride(&stream, 12);
    api.nvnCommandBufferBindVertexAttribState(c, 1, &attr);
    api.nvnCommandBufferBindVertexStreamState(c, 1, &stream);
    api.nvnCommandBufferSetTexturePool(c, app.tex_pool.get());
    api.nvnCommandBufferSetSamplerPool(c, app.smp_pool.get());
}

}  // namespace

NXTEST(occlusion_counter_wraps_one_draw_and_falls_back_on_other_windows) {
    Fixture& fx = fixture();
    REQUIRE(fx.ok);
    App app;
    App::Opts o;
    o.width = 64;
    o.height = 48;
    o.private_pool_memory = true;
    REQUIRE(app.init(o));
    const bool precise = app.dev->features().occlusion_query_precise;
    std::printf("    occlusion_query_precise %d, attachment_feedback_loop_layout %d\n",
                precise ? 1 : 0, app.dev->features().attachment_feedback_loop_layout ? 1 : 0);

    App::ShaderBlob vs = fx.blob(fx.tri_vs), fsh = fx.blob(fx.tri_fs);
    auto prog = app.make_program({&vs, &fsh});
    REQUIRE(prog != nullptr);
    const float verts[] = {-0.5f, -0.5f, 0.0f, 0.5f, -0.5f, 0.0f, 0.0f, 0.5f, 0.0f};
    App::Buf vb = app.make_buffer(sizeof verts, verts);
    App::Buf rep = app.make_buffer(4 * 16);
    std::memset(rep.ptr, 0xee, 4 * 16);

    auto cb = app.make_cmdbuf();
    REQUIRE(cb != nullptr);
    NVNcommandBuffer* c = cb->obj.get();
    const int idx = app.acquire();
    REQUIRE(idx >= 0);
    NVNtexture* targets[] = {app.window_textures[idx]->obj.get()};
    auto& api = app.api;
    api.nvnCommandBufferBeginRecording(c);
    api.nvnCommandBufferSetRenderTargets(c, 1, targets, nullptr, nullptr, nullptr);
    api.nvnCommandBufferSetViewport(c, 0, 0, 64, 48);
    api.nvnCommandBufferSetScissor(c, 0, 0, 64, 48);
    const float black[4] = {0, 0, 0, 1};
    api.nvnCommandBufferClearColor(c, 0, black, NVN_CLEAR_COLOR_MASK_RGBA);
    bind_defaults(app, c);
    api.nvnCommandBufferBindProgram(c, prog.get(), NVN_SHADER_STAGE_VERTEX_BIT | NVN_SHADER_STAGE_FRAGMENT_BIT);
    api.nvnCommandBufferBindVertexBuffer(c, 0, vb.address, vb.size);

    // one draw: the query wraps the draw inside its pass
    api.nvnCommandBufferResetCounter(c, NVN_COUNTER_TYPE_SAMPLES_PASSED);
    api.nvnCommandBufferDrawArrays(c, NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3);
    api.nvnCommandBufferReportCounter(c, NVN_COUNTER_TYPE_SAMPLES_PASSED, rep.address + 0);
    // no draw: an empty query reports zero
    api.nvnCommandBufferResetCounter(c, NVN_COUNTER_TYPE_SAMPLES_PASSED);
    api.nvnCommandBufferReportCounter(c, NVN_COUNTER_TYPE_SAMPLES_PASSED, rep.address + 16);
    // two draws: not a single-draw window, the general query path covers both
    api.nvnCommandBufferResetCounter(c, NVN_COUNTER_TYPE_SAMPLES_PASSED);
    api.nvnCommandBufferDrawArrays(c, NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3);
    api.nvnCommandBufferDrawArrays(c, NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3);
    api.nvnCommandBufferReportCounter(c, NVN_COUNTER_TYPE_SAMPLES_PASSED, rep.address + 32);
    // a window with no report ends cleanly at submit
    api.nvnCommandBufferResetCounter(c, NVN_COUNTER_TYPE_SAMPLES_PASSED);
    api.nvnCommandBufferDrawArrays(c, NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3);
    app.end_and_submit(*cb);
    app.finish();

    const std::vector<uint8_t> bytes(rep.ptr, rep.ptr + 4 * 16);
    uint64_t cnt[3] = {}, ts[3] = {};
    for (int i = 0; i < 3; ++i) {
        cnt[i] = report_word(bytes, static_cast<size_t>(i) * 16);
        ts[i] = report_word(bytes, static_cast<size_t>(i) * 16 + 8);
    }
    const auto st = nxrt::nvn::backend_stats();
    std::printf("    imports %llu, unresolved %llu, samples: one draw %llu, no draw %llu, two draws %llu\n",
                static_cast<unsigned long long>(gpu::pool_imports()), static_cast<unsigned long long>(st.unresolved_addresses),
                static_cast<unsigned long long>(cnt[0]), static_cast<unsigned long long>(cnt[1]), static_cast<unsigned long long>(cnt[2]));
    CHECK(gpu::pool_imports() > 0);
    CHECK_EQ(st.unresolved_addresses, 0ull);
    for (int i = 0; i < 3; ++i) {
        CHECK_MSG(cnt[i] != kUntouched, "the report counter must replace the untouched buffer");
        CHECK_MSG(ts[i] != kUntouched, "the report timestamp must replace the untouched buffer");
    }
    CHECK(cnt[0] > 0);
    CHECK_EQ(cnt[1], 0ull);
    CHECK(cnt[2] > 0);
    if (precise) {
        CHECK(cnt[0] >= 360 && cnt[0] <= 410);
        CHECK(cnt[2] > cnt[0]);
    }
    const auto v = app.validation();
    std::printf("    validation: %llu errors, %llu warnings %s\n", static_cast<unsigned long long>(v.errors),
                static_cast<unsigned long long>(v.warnings), v.first_error.c_str());
    CHECK_EQ(v.errors, 0ull);
    app.shutdown();
}

NXTEST(decal_barrier_uses_local_read_only_when_the_device_supports_it) {
    Fixture& fx = fixture();
    REQUIRE(fx.ok);
    nxrt::config_set("nvn", "feedback_loop_hw", "1");
    App app;
    App::Opts o;
    o.width = 64;
    o.height = 48;
    o.private_pool_memory = true;
    REQUIRE(app.init(o));
    const bool has_feedback = app.dev->features().attachment_feedback_loop_layout;
    const bool has_local = app.dev->features().dynamic_rendering_local_read;
    std::printf("    capability: attachment_feedback_loop_layout %d, dynamic_rendering_local_read %d\n",
                has_feedback ? 1 : 0, has_local ? 1 : 0);
    App::ShaderBlob vs = fx.blob(fx.full_vs), fsh = fx.blob(fx.tex_fs);
    auto prog = app.make_program({&vs, &fsh});
    REQUIRE(prog != nullptr);
    auto tex = app.make_texture_2d(NVN_FORMAT_RGBA8, 64, 48, 0, 1, true);
    REQUIRE(tex != nullptr);
    const int smp = app.make_nearest_sampler();
    const uint64_t th = app.texture_handle(tex->id, smp);
    App::Buf rep = app.make_buffer(16);
    std::memset(rep.ptr, 0, 16);

    auto cb = app.make_cmdbuf();
    REQUIRE(cb != nullptr);
    NVNcommandBuffer* c = cb->obj.get();
    auto& api = app.api;
    const auto s0 = nxrt::nvn::backend_stats();
    api.nvnCommandBufferBeginRecording(c);
    NVNtexture* targets[] = {tex->obj.get()};
    api.nvnCommandBufferSetRenderTargets(c, 1, targets, nullptr, nullptr, nullptr);
    api.nvnCommandBufferSetViewport(c, 0, 0, 64, 48);
    api.nvnCommandBufferSetScissor(c, 0, 0, 64, 48);
    bind_defaults(app, c);
    api.nvnCommandBufferBindProgram(c, prog.get(), NVN_SHADER_STAGE_VERTEX_BIT | NVN_SHADER_STAGE_FRAGMENT_BIT);
    api.nvnCommandBufferBindTexture(c, NVN_SHADER_STAGE_FRAGMENT, 0, th);
    api.nvnCommandBufferDrawArrays(c, NVN_DRAW_PRIMITIVE_TRIANGLE_STRIP, 0, 4);
    api.nvnCommandBufferBarrier(c, 0x14);
    api.nvnCommandBufferDrawArrays(c, NVN_DRAW_PRIMITIVE_TRIANGLE_STRIP, 0, 4);
    app.end_and_submit(*cb);
    app.finish();

    const auto s1 = nxrt::nvn::backend_stats();
    const uint64_t new_passes = s1.passes - s0.passes;
    const auto v = app.validation();
    std::printf("    imports %llu, unresolved %llu, passes %llu (one pass when the in-pass barrier keeps the pass open), validation %llu errors, %llu warnings %s\n",
                static_cast<unsigned long long>(gpu::pool_imports()), static_cast<unsigned long long>(s1.unresolved_addresses),
                static_cast<unsigned long long>(new_passes), static_cast<unsigned long long>(v.errors),
                static_cast<unsigned long long>(v.warnings), v.first_error.c_str());
    CHECK(gpu::pool_imports() > 0);
    CHECK_EQ(s1.unresolved_addresses, 0ull);
    CHECK_EQ(v.errors, 0ull);
    CHECK_EQ(v.warnings, 0ull);
    if (has_feedback && has_local) {
        CHECK_EQ(new_passes, 1ull);
    } else {
        CHECK(new_passes >= 1ull);
    }
    app.shutdown();
}

NXTEST(primitive_counter_windows_use_cpu_counts_for_plain_draws) {
    Fixture& fx = fixture();
    REQUIRE(fx.ok);
    App app;
    App::Opts o;
    o.width = 64;
    o.height = 48;
    o.private_pool_memory = true;
    REQUIRE(app.init(o));
    App::ShaderBlob vs = fx.blob(fx.tri_vs), fsh = fx.blob(fx.tri_fs);
    auto prog = app.make_program({&vs, &fsh});
    REQUIRE(prog != nullptr);
    const float verts[] = {-0.5f, -0.5f, 0.0f, 0.5f, -0.5f, 0.0f, 0.0f, 0.5f, 0.0f};
    App::Buf vb = app.make_buffer(sizeof verts, verts);
    App::Buf rep = app.make_buffer(3 * 16);
    std::memset(rep.ptr, 0xee, 3 * 16);

    auto cb = app.make_cmdbuf();
    REQUIRE(cb != nullptr);
    NVNcommandBuffer* c = cb->obj.get();
    const int idx = app.acquire();
    REQUIRE(idx >= 0);
    NVNtexture* targets[] = {app.window_textures[idx]->obj.get()};
    auto& api = app.api;
    api.nvnCommandBufferBeginRecording(c);
    api.nvnCommandBufferSetRenderTargets(c, 1, targets, nullptr, nullptr, nullptr);
    api.nvnCommandBufferSetViewport(c, 0, 0, 64, 48);
    api.nvnCommandBufferSetScissor(c, 0, 0, 64, 48);
    const float black[4] = {0, 0, 0, 1};
    api.nvnCommandBufferClearColor(c, 0, black, NVN_CLEAR_COLOR_MASK_RGBA);
    bind_defaults(app, c);
    api.nvnCommandBufferBindProgram(c, prog.get(), NVN_SHADER_STAGE_VERTEX_BIT | NVN_SHADER_STAGE_FRAGMENT_BIT);
    api.nvnCommandBufferBindVertexBuffer(c, 0, vb.address, vb.size);
    api.nvnCommandBufferResetCounter(c, NVN_COUNTER_TYPE_PRIMITIVES_GENERATED);
    api.nvnCommandBufferDrawArrays(c, NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3);
    api.nvnCommandBufferDrawArrays(c, NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3);
    api.nvnCommandBufferReportCounter(c, NVN_COUNTER_TYPE_PRIMITIVES_GENERATED, rep.address + 0);
    api.nvnCommandBufferResetCounter(c, NVN_COUNTER_TYPE_PRIMITIVES_GENERATED);
    api.nvnCommandBufferReportCounter(c, NVN_COUNTER_TYPE_PRIMITIVES_GENERATED, rep.address + 16);
    api.nvnCommandBufferResetCounter(c, NVN_COUNTER_TYPE_PRIMITIVES_GENERATED);
    api.nvnCommandBufferDrawArrays(c, NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3);
    app.end_and_submit(*cb);
    app.finish();

    const std::vector<uint8_t> bytes(rep.ptr, rep.ptr + 3 * 16);
    const uint64_t cnt0 = report_word(bytes, 0), cnt1 = report_word(bytes, 16);
    const uint64_t ts0 = report_word(bytes, 8), ts1 = report_word(bytes, 24);
    const auto st = nxrt::nvn::backend_stats();
    std::printf("    imports %llu, unresolved %llu, primitives: two draws %llu, empty window %llu\n",
                static_cast<unsigned long long>(gpu::pool_imports()), static_cast<unsigned long long>(st.unresolved_addresses),
                static_cast<unsigned long long>(cnt0), static_cast<unsigned long long>(cnt1));
    CHECK(gpu::pool_imports() > 0);
    CHECK_EQ(st.unresolved_addresses, 0ull);
    CHECK_MSG(cnt0 != kUntouched && ts0 != kUntouched, "the first report must replace the untouched buffer");
    CHECK_MSG(cnt1 != kUntouched && ts1 != kUntouched, "the empty report must replace the untouched buffer");
    CHECK_EQ(cnt0, 2ull);
    CHECK_EQ(cnt1, 0ull);
    const auto v = app.validation();
    std::printf("    validation: %llu errors, %llu warnings %s\n", static_cast<unsigned long long>(v.errors),
                static_cast<unsigned long long>(v.warnings), v.first_error.c_str());
    CHECK_EQ(v.errors, 0ull);
    app.shutdown();
}

// The main draw's production demand decision runs through the real replay: with [nvn] pipe_skip explicitly recent/all
// and the GPL shader parts still queued (workers resting at present 2), a window-texture draw is deferred and leaves
// draws_deferred up by one. Missing, empty, off and unrecognised values keep the draw Required, which builds the
// pipeline at the draw (draws_deferred unchanged). Each case is a fresh process because the decision and the GPL mode
// are read once at the first draw. Validation stays active.
namespace {
int child_exit_code(int rc) {
#ifdef _WIN32
    return rc;
#else
    return WIFEXITED(rc) ? WEXITSTATUS(rc) : 128 + WTERMSIG(rc);
#endif
}

int run_pipe_skip_wiring(const std::string& token) {
    Fixture& fx = fixture();
    if (!fx.ok) return 75;
    const std::string keys = (fx.dir / "pipeline_keys.bin").string();
    const std::string cache = (fx.dir / "pipeline_cache.bin").string();
    nxrt::config_set("nvn", "pipeline_keys", keys.c_str());
    nxrt::config_set("nvn", "pipeline_cache", cache.c_str());
    nxrt::config_set("nvn", "prewarm", "0");
    nxrt::config_set("nvn", "gpl", "1");
    nxrt::config_set("nvn", "gpl_async", "1");
    nxrt::config_set("nvn", "gpl_ab_pause", "1");
    nxrt::config_set("nvn", "gpl_pace_ms", "0");
    if (token != "-") {
        const std::string mode = token == "empty" ? std::string() : token;
        nxrt::config_set("nvn", "pipe_skip", mode.c_str());
    }
    App app;
    App::Opts o;
    o.width = 64;
    o.height = 48;
    o.private_pool_memory = true;
    if (!app.init(o)) return 76;
    if (!gpu::gpl_active()) {
        app.shutdown();
        return 77;
    }
    auto& api = app.api;
    App::ShaderBlob vsA = fx.blob(fx.tri_vs), fsA = fx.blob(fx.tri_fs);
    auto progA = app.make_program({&vsA, &fsA});
    if (!progA) { app.shutdown(); return 78; }
    const float verts[] = {-0.5f, -0.5f, 0.0f, 0.5f, -0.5f, 0.0f, 0.0f, 0.5f, 0.0f};
    App::Buf vb = app.make_buffer(sizeof verts, verts);
    auto warm_frame = [&]() -> bool {
        auto cb = app.make_cmdbuf();
        if (!cb) return false;
        NVNcommandBuffer* c = cb->obj.get();
        const int idx = app.acquire();
        if (idx < 0) return false;
        NVNtexture* targets[] = {app.window_textures[idx]->obj.get()};
        api.nvnCommandBufferBeginRecording(c);
        api.nvnCommandBufferSetRenderTargets(c, 1, targets, nullptr, nullptr, nullptr);
        api.nvnCommandBufferSetViewport(c, 0, 0, 64, 48);
        api.nvnCommandBufferSetScissor(c, 0, 0, 64, 48);
        const float black[4] = {0, 0, 0, 1};
        api.nvnCommandBufferClearColor(c, 0, black, NVN_CLEAR_COLOR_MASK_RGBA);
        bind_defaults(app, c);
        api.nvnCommandBufferBindProgram(c, progA.get(), NVN_SHADER_STAGE_VERTEX_BIT | NVN_SHADER_STAGE_FRAGMENT_BIT);
        api.nvnCommandBufferBindVertexBuffer(c, 0, vb.address, vb.size);
        api.nvnCommandBufferDrawArrays(c, NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3);
        app.end_and_submit(*cb);
        std::vector<uint8_t> px;
        return app.present_and_capture(idx, &px);
    };
    if (!warm_frame() || !warm_frame()) { app.shutdown(); return 79; }
    // presents == 2: frames are flowing for the GPL async gate and the pause window rests the workers, so the new
    // program's shader parts cannot finish before the draw below.
    App::ShaderBlob vsB = fx.blob(fx.full_vs), fsB = fx.blob(fx.tex_fs);
    auto progB = app.make_program({&vsB, &fsB});
    auto tex = app.make_texture_2d(NVN_FORMAT_RGBA8, 64, 48, 0, 1, true);
    if (!progB || !tex) { app.shutdown(); return 80; }
    const int smp = app.make_nearest_sampler();
    const uint64_t th = app.texture_handle(tex->id, smp);
    const uint64_t deferred_before = gpu::gpl_stats().draws_deferred;
    auto test_frame = [&]() -> bool {
        auto cb = app.make_cmdbuf();
        if (!cb) return false;
        NVNcommandBuffer* c = cb->obj.get();
        const int idx = app.acquire();
        if (idx < 0) return false;
        NVNtexture* targets[] = {app.window_textures[idx]->obj.get()};
        api.nvnCommandBufferBeginRecording(c);
        api.nvnCommandBufferSetRenderTargets(c, 1, targets, nullptr, nullptr, nullptr);
        api.nvnCommandBufferSetViewport(c, 0, 0, 64, 48);
        api.nvnCommandBufferSetScissor(c, 0, 0, 64, 48);
        const float black[4] = {0, 0, 0, 1};
        api.nvnCommandBufferClearColor(c, 0, black, NVN_CLEAR_COLOR_MASK_RGBA);
        bind_defaults(app, c);
        api.nvnCommandBufferBindProgram(c, progB.get(), NVN_SHADER_STAGE_VERTEX_BIT | NVN_SHADER_STAGE_FRAGMENT_BIT);
        api.nvnCommandBufferBindTexture(c, NVN_SHADER_STAGE_FRAGMENT, 0, th);
        api.nvnCommandBufferDrawArrays(c, NVN_DRAW_PRIMITIVE_TRIANGLE_STRIP, 0, 4);
        app.end_and_submit(*cb);
        std::vector<uint8_t> px;
        return app.present_and_capture(idx, &px);
    };
    if (!test_frame()) { app.shutdown(); return 81; }
    const uint64_t deferred_after = gpu::gpl_stats().draws_deferred;
    const auto v = app.validation();
    const bool want_defer = token == "recent" || token == "any" || token == "all";
    const bool got_defer = deferred_after == deferred_before + 1;
    std::printf("    pipe_skip=%s deferred %llu->%llu (want_defer=%d), validation %llu/%llu\n", token.c_str(),
                static_cast<unsigned long long>(deferred_before), static_cast<unsigned long long>(deferred_after),
                want_defer ? 1 : 0, static_cast<unsigned long long>(v.errors), static_cast<unsigned long long>(v.warnings));
    if (got_defer != want_defer || v.errors != 0) {
        std::fprintf(stderr, "pipe_skip=%s deferred %llu->%llu (want_defer=%d) validation=%llu/%llu %s\n", token.c_str(),
                     static_cast<unsigned long long>(deferred_before), static_cast<unsigned long long>(deferred_after),
                     want_defer ? 1 : 0, static_cast<unsigned long long>(v.errors), static_cast<unsigned long long>(v.warnings),
                     v.first_error.c_str());
        app.shutdown();
        return 82;
    }
    app.shutdown();
    return 0;
}

std::string replay_child_exe() {
    char exe[MAX_PATH] = {};
    GetModuleFileNameA(nullptr, exe, MAX_PATH);
    return exe;
}
}  // namespace

NXTEST(main_draw_pipe_skip_opt_in_wiring) {
    const char* modes[] = {"-", "empty", "off", "unexpected", "recent", "all"};
    for (const char* mode : modes) {
        const std::string cmd = "\"" + replay_child_exe() + "\" --child gfx_nvn_pipe_skip_wiring \"" + mode + "\"";
        const int rc = child_exit_code(std::system(cmd.c_str()));
        if (rc == 77 || rc == 75) {
            nxtest::skip("pipeline libraries or the synthetic shader cache are not available");
            return;
        }
        CHECK_MSG(rc == 0, std::string("pipe_skip wiring case ") + mode + " returned " + std::to_string(rc));
    }
}

NXTEST_CHILD(gfx_nvn_pipe_skip_wiring) {
    if (argc < 1) return 2;
    return run_pipe_skip_wiring(argv[0]);
}
