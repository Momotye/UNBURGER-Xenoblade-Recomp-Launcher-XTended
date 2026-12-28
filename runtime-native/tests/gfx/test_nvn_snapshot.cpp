// SPDX-License-Identifier: GPL-3.0-or-later
// Synthetic feedback and 3D snapshot copies with validation: the snapshot images must use the Vulkan format of the target or source,
// including a target promoted to float16 between draws, and a copy that cannot match must be skipped without self-sampling.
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
#include <memory>
#include <string>
#include <vector>

#include "nvn_app.h"
#include "nvn_core.h"
#include "nvn_gpu_internal.h"
#include "nvn_pipeline.h"
#include "nvn_shaders.h"
#include "nxrt/config.h"
#include "gpu_trace.h"
#include "snapshot_spirv.inc"
#include "stage_a_gap_spirv.inc"
#include "test_framework.h"
NXTEST_GROUP(gfx_nvn_snapshot)

using namespace nvnapp;
namespace fs = std::filesystem;
namespace gpu = nxrt::nvn::be::gpu;

namespace {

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
    Block full_vs, tri_fs, tex_fs, tex3d_fs;
    bool ok = false;
    Fixture() {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        dir = fs::temp_directory_path() / ("nxrt_snapshot_" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(stamp));
        std::error_code ec;
        fs::create_directories(dir, ec);
        full_vs = make_block(11, 0, kSpvGapFullscreenVs, sizeof(kSpvGapFullscreenVs) / 4);
        tri_fs = make_block(12, 1, kSpvGapTriFs, sizeof(kSpvGapTriFs) / 4);
        tex_fs = make_block(13, 1, kSpvGapTexFs, sizeof(kSpvGapTexFs) / 4);
        tex3d_fs = make_block(14, 1, kSpvSnapTex3dFs, sizeof(kSpvSnapTex3dFs) / 4);
        std::string tsv = "hash\tstage\tstatus\tresources\n";
        for (Block* b : {&full_vs, &tri_fs, &tex_fs, &tex3d_fs}) {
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

void configure_snapshot_test() {
    nxrt::config_set("nvn", "feedback_loop_hw", "0");   // force snapshot copies on every vendor
    nxrt::config_set("nvn", "fb_reuse", "0");          // take a fresh snapshot on each feedback draw
}

bool pixel_magenta(const std::vector<uint8_t>& px, uint32_t w, uint32_t h, uint32_t x, uint32_t y) {
    if (px.size() < static_cast<size_t>(w) * h * 4) return false;
    const size_t i = (static_cast<size_t>(y) * w + x) * 4;
    std::printf("    pixel (%u,%u): %u %u %u %u\n", x, y, px[i], px[i + 1], px[i + 2], px[i + 3]);
    return px[i] > 200 && px[i + 1] < 60 && px[i + 2] > 200;
}

void draw_fullscreen(App& app, NVNcommandBuffer* c, NVNprogram* prog, NVNtexture* target, const uint64_t* tex_handle) {
    auto& api = app.api;
    NVNtexture* targets[] = {target};
    api.nvnCommandBufferSetRenderTargets(c, 1, targets, nullptr, nullptr, nullptr);
    api.nvnCommandBufferSetViewport(c, 0, 0, static_cast<int>(app.width), static_cast<int>(app.height));
    api.nvnCommandBufferSetScissor(c, 0, 0, static_cast<int>(app.width), static_cast<int>(app.height));
    bind_defaults(app, c);
    api.nvnCommandBufferBindProgram(c, prog, NVN_SHADER_STAGE_VERTEX_BIT | NVN_SHADER_STAGE_FRAGMENT_BIT);
    if (tex_handle) api.nvnCommandBufferBindTexture(c, NVN_SHADER_STAGE_FRAGMENT, 0, *tex_handle);
    api.nvnCommandBufferDrawArrays(c, NVN_DRAW_PRIMITIVE_TRIANGLE_STRIP, 0, 4);
}

// Present a render target through the window so the result is checked as displayed RGBA8 pixels.
bool show_target(App& app, NVNprogram* tex_prog, NVNtexture* target, uint64_t handle, std::vector<uint8_t>* out) {
    auto cb = app.make_cmdbuf();
    if (!cb) return false;
    NVNcommandBuffer* c = cb->obj.get();
    const int idx = app.acquire();
    if (idx < 0) return false;
    app.api.nvnCommandBufferBeginRecording(c);
    draw_fullscreen(app, c, tex_prog, app.window_textures[idx]->obj.get(), &handle);
    app.end_and_submit(*cb);
    return app.present_and_capture(idx, out);
}

bool check_validation(App& app, const char* where) {
    const auto v = app.validation();
    std::printf("    validation (%s): %llu errors, %llu warnings %s\n", where, static_cast<unsigned long long>(v.errors),
                static_cast<unsigned long long>(v.warnings), v.first_error.c_str());
    CHECK_EQ(v.errors, 0ull);
    CHECK_EQ(v.warnings, 0ull);
    return v.errors == 0;
}

}  // namespace

NXTEST(feedback_float16_snapshot_matches_target_and_recreates_clone) {
    Fixture& fx = fixture();
    REQUIRE(fx.ok);
    configure_snapshot_test();
    App app;
    App::Opts o;
    o.width = 64;
    o.height = 48;
    o.private_pool_memory = true;
    REQUIRE(app.init(o));
    App::ShaderBlob vs = fx.blob(fx.full_vs), fill_fs = fx.blob(fx.tri_fs), tex_fs = fx.blob(fx.tex_fs);
    auto fill = app.make_program({&vs, &fill_fs});
    auto tex = app.make_program({&vs, &tex_fs});
    REQUIRE(fill != nullptr && tex != nullptr);
    auto rt = app.make_texture_2d(NVN_FORMAT_RGBA8, 64, 48);
    REQUIRE(rt != nullptr);
    const int smp = app.make_nearest_sampler();
    const uint64_t handle = app.texture_handle(rt->id, smp);
    auto* host = nxrt::nvn::be::host_of<nxrt::nvn::be::Texture>(rt->obj.get());
    REQUIRE(host != nullptr);

    // Fill the render target with magenta.
    {
        auto cb = app.make_cmdbuf();
        REQUIRE(cb != nullptr);
        app.api.nvnCommandBufferBeginRecording(cb->obj.get());
        draw_fullscreen(app, cb->obj.get(), fill.get(), rt->obj.get(), nullptr);
        app.end_and_submit(*cb);
        app.finish();
    }

    // 8-bit control: a self-sampling draw takes a valid 8-bit snapshot and writes the sampled magenta.
    {
        auto cb = app.make_cmdbuf();
        REQUIRE(cb != nullptr);
        app.api.nvnCommandBufferBeginRecording(cb->obj.get());
        draw_fullscreen(app, cb->obj.get(), tex.get(), rt->obj.get(), &handle);
        app.end_and_submit(*cb);
        app.finish();
    }
    std::vector<uint8_t> px;
    REQUIRE(show_target(app, tex.get(), rt->obj.get(), handle, &px));
    CHECK(pixel_magenta(px, 64, 48, 32, 24));
    CHECK_EQ(gpu::tex_vk_format(host), VK_FORMAT_R8G8B8A8_UNORM);
    CHECK(check_validation(app, "8-bit feedback"));

    // Promote the target to float16 between draws; the old 8-bit clone must be replaced by a float16 copy.
    bool promoted = false;
    gpu::run_frame_sync([&](gpu::Frame& f) { promoted = gpu::tex_promote_float(host, f, "snapshot test"); });
    CHECK(promoted);
    std::printf("    target format after promotion: %d\n", static_cast<int>(gpu::tex_vk_format(host)));
    CHECK_EQ(gpu::tex_vk_format(host), VK_FORMAT_R16G16B16A16_SFLOAT);
    {
        auto cb = app.make_cmdbuf();
        REQUIRE(cb != nullptr);
        app.api.nvnCommandBufferBeginRecording(cb->obj.get());
        draw_fullscreen(app, cb->obj.get(), tex.get(), rt->obj.get(), &handle);
        app.end_and_submit(*cb);
        app.finish();
    }
    px.clear();
    REQUIRE(show_target(app, tex.get(), rt->obj.get(), handle, &px));
    CHECK(pixel_magenta(px, 64, 48, 32, 24));
    CHECK(check_validation(app, "float16 feedback"));
    app.shutdown();
}

NXTEST(vol3d_float16_copy_matches_source_format) {
    Fixture& fx = fixture();
    REQUIRE(fx.ok);
    configure_snapshot_test();
    App app;
    App::Opts o;
    o.width = 64;
    o.height = 48;
    o.private_pool_memory = true;
    REQUIRE(app.init(o));
    App::ShaderBlob vs = fx.blob(fx.full_vs), fill_fs = fx.blob(fx.tri_fs), tex3d_fs = fx.blob(fx.tex3d_fs);
    auto fill = app.make_program({&vs, &fill_fs});
    auto prog3d = app.make_program({&vs, &tex3d_fs});
    REQUIRE(fill != nullptr && prog3d != nullptr);
    auto src = app.make_texture_2d(NVN_FORMAT_RGBA8, 64, 48);
    REQUIRE(src != nullptr);
    const int smp = app.make_nearest_sampler();
    const uint64_t handle = app.texture_handle(src->id, smp);
    auto* host = nxrt::nvn::be::host_of<nxrt::nvn::be::Texture>(src->obj.get());
    REQUIRE(host != nullptr);

    {
        auto cb = app.make_cmdbuf();
        REQUIRE(cb != nullptr);
        app.api.nvnCommandBufferBeginRecording(cb->obj.get());
        draw_fullscreen(app, cb->obj.get(), fill.get(), src->obj.get(), nullptr);
        app.end_and_submit(*cb);
        app.finish();
    }

    auto run_3d = [&](const char* what) {
        auto cb = app.make_cmdbuf();
        REQUIRE(cb != nullptr);
        const int idx = app.acquire();
        REQUIRE(idx >= 0);
        app.api.nvnCommandBufferBeginRecording(cb->obj.get());
        draw_fullscreen(app, cb->obj.get(), prog3d.get(), app.window_textures[idx]->obj.get(), &handle);
        app.end_and_submit(*cb);
        std::vector<uint8_t> px;
        REQUIRE(app.present_and_capture(idx, &px));
        CHECK(pixel_magenta(px, 64, 48, 32, 24));
        CHECK(check_validation(app, what));
    };
    run_3d("8-bit 3D copy");

    bool promoted = false;
    gpu::run_frame_sync([&](gpu::Frame& f) { promoted = gpu::tex_promote_float(host, f, "snapshot test 3D"); });
    CHECK(promoted);
    std::printf("    3D source format after promotion: %d\n", static_cast<int>(gpu::tex_vk_format(host)));
    CHECK_EQ(gpu::tex_vk_format(host), VK_FORMAT_R16G16B16A16_SFLOAT);
    run_3d("float16 3D copy");
    app.shutdown();
}

NXTEST(snapshot_format_copy_checks_and_refused_clone_fail_closed) {
    Fixture& fx = fixture();
    REQUIRE(fx.ok);
    configure_snapshot_test();
    App app;
    App::Opts o;
    o.width = 64;
    o.height = 48;
    o.private_pool_memory = true;
    REQUIRE(app.init(o));
    App::ShaderBlob vs = fx.blob(fx.full_vs), fill_fs = fx.blob(fx.tri_fs);
    auto fill = app.make_program({&vs, &fill_fs});
    REQUIRE(fill != nullptr);
    auto src = app.make_texture_2d(NVN_FORMAT_RGBA8, 64, 48);
    REQUIRE(src != nullptr);
    auto* host = nxrt::nvn::be::host_of<nxrt::nvn::be::Texture>(src->obj.get());
    REQUIRE(host != nullptr);
    {
        auto cb = app.make_cmdbuf();
        REQUIRE(cb != nullptr);
        app.api.nvnCommandBufferBeginRecording(cb->obj.get());
        draw_fullscreen(app, cb->obj.get(), fill.get(), src->obj.get(), nullptr);
        app.end_and_submit(*cb);
        app.finish();
    }
    gpu::run_frame_sync([&](gpu::Frame& f) { gpu::tex_promote_float(host, f, "snapshot format test"); });
    REQUIRE(gpu::tex_vk_format(host) == VK_FORMAT_R16G16B16A16_SFLOAT);

    std::unique_ptr<nxrt::nvn::be::Texture> copy(new nxrt::nvn::be::Texture());
    copy->b = host->b;
    copy->fmt = host->fmt;
    copy->levels = host->levels;
    copy->layers = host->layers;
    copy->block_linear = host->block_linear;
    copy->cpu_dirty.store(false);
    copy->id = 0x7d000001;
    std::unique_ptr<nxrt::nvn::be::Texture> mismatch(new nxrt::nvn::be::Texture());
    mismatch->b = host->b;
    mismatch->fmt = host->fmt;
    mismatch->levels = host->levels;
    mismatch->layers = host->layers;
    mismatch->block_linear = host->block_linear;
    mismatch->cpu_dirty.store(false);
    mismatch->id = 0x7d000002;
    std::unique_ptr<nxrt::nvn::be::Texture> refused(new nxrt::nvn::be::Texture());
    refused->b = host->b;
    refused->fmt = host->fmt;
    refused->levels = host->levels;
    refused->layers = host->layers;
    refused->block_linear = host->block_linear;
    refused->cpu_dirty.store(false);
    refused->id = 0x7d000003;

    VkFormat unsupported = VK_FORMAT_UNDEFINED;
    for (VkFormat f : {VK_FORMAT_G8B8G8R8_422_UNORM, VK_FORMAT_PVRTC1_2BPP_UNORM_BLOCK_IMG, VK_FORMAT_ETC2_R8G8B8_UNORM_BLOCK}) {
        nxrt::gfx::ImageDesc d;
        d.format = f;
        d.width = 16;
        d.height = 16;
        d.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
        if (!app.dev->image_supported(d)) {
            unsupported = f;
            break;
        }
    }
    std::printf("    forced unsupported format: %d\n", static_cast<int>(unsupported));
    CHECK(unsupported != VK_FORMAT_UNDEFINED);
    refused->snapshot_format = unsupported;

    bool copy_ok = false, mismatch_ok = true, refused_image = true, refused_copy_ok = true;
    gpu::run_frame_sync([&](gpu::Frame&) {
        gpu::tex_snapshot_set_source(copy.get(), host);
        copy_ok = gpu::tex_gpu_scaled(copy.get(), 1.0f) != nullptr && gpu::tex_vk_format(copy.get()) == gpu::tex_vk_format(host) &&
                  gpu::tex_snapshot_copy_ok(host, copy.get());
        mismatch_ok = gpu::tex_gpu_scaled(mismatch.get(), 1.0f) != nullptr && gpu::tex_snapshot_copy_ok(host, mismatch.get());
        refused_image = gpu::tex_gpu_scaled(refused.get(), 1.0f) != nullptr || gpu::tex_image(refused.get()) == VK_NULL_HANDLE;
        refused_copy_ok = gpu::tex_snapshot_copy_ok(host, refused.get());
    });
    CHECK(copy_ok);
    CHECK(!mismatch_ok);
    CHECK(refused_image);
    CHECK(!refused_copy_ok);
    CHECK(check_validation(app, "format checks"));
    app.shutdown();
}

NXTEST(replay_trace_checkpoint_names_shaders) {
    Fixture& fx = fixture();
    REQUIRE(fx.ok);
    configure_snapshot_test();
    nxrt::config_set("nvn", "gpu_trace", "1");
    App app;
    App::Opts o;
    o.width = 64;
    o.height = 48;
    o.private_pool_memory = true;
    REQUIRE(app.init(o));
    if (!nxrt::gfx::gputrace::on()) {
        CHECK(check_validation(app, "trace unavailable on this device"));
        app.shutdown();
        nxrt::config_set("nvn", "gpu_trace", "0");
        nxtest::skip("VK_AMD_buffer_marker command trace needs a non-NVIDIA device with the extension");
        return;
    }
    App::ShaderBlob vs = fx.blob(fx.full_vs), fill_fs = fx.blob(fx.tri_fs);
    auto fill = app.make_program({&vs, &fill_fs});
    REQUIRE(fill != nullptr);
    auto cb = app.make_cmdbuf();
    REQUIRE(cb != nullptr);
    const int idx = app.acquire();
    REQUIRE(idx >= 0);
    app.api.nvnCommandBufferBeginRecording(cb->obj.get());
    draw_fullscreen(app, cb->obj.get(), fill.get(), app.window_textures[idx]->obj.get(), nullptr);
    app.end_and_submit(*cb);
    app.finish();
    const std::string q = app.dev->query_checkpoints();
    std::printf("    replay checkpoints: %.500s\n", q.c_str());
    CHECK(q.find("GPU started #") != std::string::npos);
    CHECK(q.find("vs ") != std::string::npos);
    CHECK(q.find("fs ") != std::string::npos);
    CHECK(check_validation(app, "traced replay"));
    app.shutdown();
    nxrt::config_set("nvn", "gpu_trace", "0");
}
