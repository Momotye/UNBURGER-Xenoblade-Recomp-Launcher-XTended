// SPDX-License-Identifier: GPL-3.0-or-later
// NVN texture GPU module (src/gfx/nvn/nvn_gpu_texture.cpp) on a headless device with validation: upload and readback of every level
// (bit exact), BC and ASTC (ASTC to BC7 when the GPU has no ASTC), views (cube, array, 3D, cache), depth and colour targets,
// layout transitions, samplers and border colours, CPU and GPU write rules, the download of a render target, the failure path and
// the dummy views. Each case builds its own device and textures and checks that validation reports nothing and that no VMA
// allocation is left after shutdown.
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <random>
#include <set>
#include <string>
#include <vector>

#include <nxrt/config.h>

#include "nvn_core.h"
#include "nvn_enums.h"
#include "nvn_format.h"
#include "nvn_gpu.h"
#include "nvn_gpu_internal.h"
#include "nvn_hudless.h"
#include "nvn_texdata.h"
#include "nvn_texprep.h"
#include "nvn_texture_layout.h"
#include "nxrt/game.h"
#include "nxrt/gfx.h"
#include "nxrt/gfx_tuning.h"
#include "nxrt/nvn_backend.h"
#include "nxrt/render_quality.h"
#include "play/play_game.h"
#include "tegra_tiling.h"
#include "test_framework.h"
NXTEST_GROUP(gfx_nvn_texgpu)

namespace nxrt::nvn::be::gpu {
// Frees the samplers, dummy views and dummy images (defined in nvn_gpu_texture.cpp). Render thread, no texture alive.
void tex_shutdown();
}  // namespace nxrt::nvn::be::gpu

using namespace nxrt;
using namespace nxrt::gfx;
using namespace nxrt::nvn;
using nxrt::nvn::be::Ref;
using nxrt::nvn::be::Texture;
using nxrt::nvn::be::TexLayout;
using nxrt::nvn::be::compute_texture_layout;
using nxrt::nvn::be::gpu::Frame;
using nxrt::nvn::be::gpu::ViewRequest;
namespace gpu = nxrt::nvn::be::gpu;

namespace {

uint32_t g_next_id = 100;

// Texture data is cached on disk by prepare_texture: the tests keep the cache off (the env var wins over the config).
void no_cache() {
#ifdef _WIN32
    _putenv_s("NXRT_NVN_BC7_CACHE", "");
#else
    unsetenv("NXRT_NVN_BC7_CACHE");
#endif
    config_set("nvn", "bc7_cache", "");
}

TextureBuilderInfo info(int target, int w, int h, int depth, int levels, int format, int flags = 0) {
    TextureBuilderInfo b;
    b.target = target;
    b.width = w;
    b.height = h;
    b.depth = depth;
    b.levels = levels;
    b.format = format;
    b.flags = flags;
    return b;
}

// A texture built by hand: its layout, the linear image (ground truth, levels back to back) and the tiled storage the game holds.
struct Tex {
    Ref<Texture> t;
    TexLayout L;
    std::vector<uint8_t> lin;
    std::vector<uint8_t> mem;
};

bool make_tex(Tex& x, const TextureBuilderInfo& b) {
    x.L = compute_texture_layout(b);
    if (!x.L.valid || !x.L.block_linear) {
        std::printf("    layout of the test texture is invalid\n");
        return false;
    }
    x.lin.assign(static_cast<size_t>(x.L.layout.linear_size), 0);
    x.mem.assign(static_cast<size_t>(x.L.storage_size), 0);
    x.t = Ref<Texture>(new Texture());
    Texture& t = *x.t;
    t.b = b;
    t.fmt = x.L.fmt;
    t.mem = x.mem.data();
    t.storage_size = x.L.storage_size;
    t.block_linear = true;
    t.block_height_gobs = x.L.layout.levels[0].gob_blocks_y;
    t.levels = x.L.levels;
    t.layers = x.L.layers;
    t.id = g_next_id++;
    t.is_display = (b.flags & NVN_TEXTURE_FLAGS_DISPLAY) != 0;
    return true;
}

void fill_random(std::vector<uint8_t>& v, uint32_t seed) {
    std::mt19937 rng(seed);
    for (uint8_t& b : v) b = static_cast<uint8_t>(rng());
}

// Writes the linear image into the tiled storage (what the game does with its memory).
void tile_into_storage(Tex& x) { tegra::tile(x.L.desc, x.L.layout, x.lin.data(), x.mem.data()); }

// Copies every level and layer of the image into a host buffer (tight rows: the same layout as the linear image). The image is moved
// to TRANSFER_SRC and back to the layout it had.
bool read_back(Device& dev, Texture* t, const TexLayout& L, std::vector<uint8_t>& out) {
    const uint64_t size = L.layout.linear_size;
    out.assign(static_cast<size_t>(size), 0);
    gfx::Buffer rb;
    gpu::finish();
    gpu::run_frame_sync([&](Frame& f) {
        if (dev.create_buffer(size, VK_BUFFER_USAGE_TRANSFER_DST_BIT, MemoryUse::Readback, &rb, "test readback") != VK_SUCCESS) return;
        const VkImageLayout prev = gpu::tex_layout(t);
        gpu::tex_transition(t, f, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        std::vector<VkBufferImageCopy> regions;
        for (uint32_t l = 0; l < L.levels; ++l) {
            const tegra::LevelLayout& lv = L.layout.levels[l];
            VkBufferImageCopy r = {};
            r.bufferOffset = lv.linear_offset;
            r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, l, 0, L.layers};
            r.imageExtent = {lv.width, lv.height, lv.depth};
            regions.push_back(r);
        }
        vkCmdCopyImageToBuffer(f.cb, gpu::tex_image(t), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb.buffer, static_cast<uint32_t>(regions.size()),
                               regions.data());
        if (prev != VK_IMAGE_LAYOUT_UNDEFINED) gpu::tex_transition(t, f, prev);
    });
    if (!rb) return false;
    dev.invalidate_buffer(rb);
    std::memcpy(out.data(), rb.mapped, static_cast<size_t>(size));
    dev.destroy_buffer(rb);
    return true;
}

// Index of the first differing byte, or -1 when equal.
long first_diff(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {
    if (a.size() != b.size()) return 0;
    for (size_t i = 0; i < a.size(); ++i)
        if (a[i] != b[i]) return static_cast<long>(i);
    return -1;
}

// Upload through the module and read the image back: must equal the source bytes exactly.
bool roundtrip(Device& dev, const char* what, const TextureBuilderInfo& b, uint32_t seed) {
    Tex x;
    if (!make_tex(x, b)) {
        CHECK_MSG(false, what);
        return false;
    }
    fill_random(x.lin, seed);
    tile_into_storage(x);
    Texture* t = x.t.get();
    gpu::run_frame_sync([&](Frame& f) { gpu::tex_ensure_current(t, f); });
    std::vector<uint8_t> got;
    const bool read = read_back(dev, t, x.L, got);
    CHECK_MSG(read, what);
    const long diff = read ? first_diff(got, x.lin) : 0;
    CHECK_MSG(diff < 0, (std::string(what) + ": first differing byte " + std::to_string(diff)).c_str());
    std::printf("    %s: %zu bytes, %s\n", what, x.lin.size(), diff < 0 ? "bit exact" : "DIFFERS");
    return read && diff < 0;
}

// Per-case device: created with validation, torn down after every texture of the case is gone.
struct Rig {
    std::unique_ptr<Device> dev;
    uint64_t baseline_allocs = 0;
};

bool bring_up(Rig& r) {
    no_cache();
    DeviceDesc dd;
    dd.validation = 1;
    dd.headless = 1;
    std::string err;
    r.dev = Device::create(dd, &err);
    if (!r.dev) {
        std::printf("    device: %s\n", err.c_str());
        return false;
    }
    CHECK(r.dev->validation_enabled());
    r.baseline_allocs = r.dev->memory_stats().allocations;
    if (!gpu::init_for_test(*r.dev, nullptr)) {
        std::printf("    back end did not start\n");
        return false;
    }
    return true;
}

// Frees what the module keeps, shuts the back end down, then checks validation and the allocation count.
void teardown(Rig& r) {
    if (!r.dev) return;
    gpu::finish();
    gpu::run_on_render_thread([] { gpu::tex_shutdown(); });
    gpu::shutdown_for_test();
    const ValidationStats v = r.dev->validation_stats();
    std::printf("    validation: %llu errors, %llu warnings\n", static_cast<unsigned long long>(v.errors), static_cast<unsigned long long>(v.warnings));
    if (!v.first_error.empty()) std::printf("      first error: %s\n", v.first_error.c_str());
    CHECK_EQ(v.errors, 0ull);
    CHECK_EQ(v.warnings, 0ull);
    CHECK_EQ(r.dev->memory_stats().allocations, r.baseline_allocs);
    r.dev.reset();
}

// A synthetic fixed-scene title configured through the same game, tuning, config and NVN calls the game build uses; the
// fixture restores the process state after the case.
struct FixedSceneQualityFixture {
    const nxrt::game::Info* previous_game = nxrt::game::current();
    nxrt::play::GamePlay game_play;
    nxrt::game::Info game_info;
    int previous_w = 0, previous_h = 0;
    bool previous_host = false;

    FixedSceneQualityFixture(const char* config_text, int fixed_w, int fixed_h, bool host_enabled,
                             bool fixed_resolution = true) {
        auto& t = nxrt::gfx::tuning();
        previous_w = t.fixed_scene_width.load(std::memory_order_relaxed);
        previous_h = t.fixed_scene_height.load(std::memory_order_relaxed);
        previous_host = t.fixed_scene_host_scale_enabled.load(std::memory_order_relaxed);
        game_play.fixed_render_resolution = fixed_resolution;
        game_info.id = "fixed-scene-test";
        game_info.play = &game_play;
        nxrt::game::set_current(&game_info);
        nxrt::config_load_string(config_text);
        t.fixed_scene_width.store(fixed_w, std::memory_order_relaxed);
        t.fixed_scene_height.store(fixed_h, std::memory_order_relaxed);
        t.fixed_scene_host_scale_enabled.store(host_enabled, std::memory_order_release);
        nxrt::nvn::reset_render_quality_live();
    }

    ~FixedSceneQualityFixture() {
        nxrt::nvn::reset_render_quality_live();
        auto& t = nxrt::gfx::tuning();
        t.fixed_scene_width.store(previous_w, std::memory_order_relaxed);
        t.fixed_scene_height.store(previous_h, std::memory_order_relaxed);
        t.fixed_scene_host_scale_enabled.store(previous_host, std::memory_order_release);
        nxrt::config_clear();
        nxrt::game::set_current(previous_game);
    }
};

}  // namespace

// ---- 1: RGBA8, four levels, every level bit exact -----------------------------------------------------------------------
NXTEST(upload_readback_rgba8_levels) {
    Rig r;
    if (!bring_up(r)) {
        CHECK(false);
        return;
    }
    {
        const bool ok = roundtrip(*r.dev, "RGBA8 64x64, 4 levels", info(NVN_TEXTURE_TARGET_2D, 64, 64, 1, 4, NVN_FORMAT_RGBA8), 1);
        CHECK(ok);
    }
    teardown(r);
}

// ---- 2: other uncompressed and block formats, bit exact ------------------------------------------------------------------
NXTEST(upload_readback_formats) {
    Rig r;
    if (!bring_up(r)) {
        CHECK(false);
        return;
    }
    {
        CHECK(roundtrip(*r.dev, "R8 32x16, 3 levels", info(NVN_TEXTURE_TARGET_2D, 32, 16, 1, 3, NVN_FORMAT_R8), 2));
        CHECK(roundtrip(*r.dev, "RGBA16F 40x24, 3 levels", info(NVN_TEXTURE_TARGET_2D, 40, 24, 1, 3, NVN_FORMAT_RGBA16F), 3));
        if (!r.dev->features().bc) {
            nxtest::skip("textureCompressionBC is not available on this GPU");
        } else {
            CHECK(roundtrip(*r.dev, "BC1 64x48, 3 levels", info(NVN_TEXTURE_TARGET_2D, 64, 48, 1, 3, NVN_FORMAT_RGBA_DXT1), 4));
            CHECK(roundtrip(*r.dev, "BC7 64x64, 4 levels", info(NVN_TEXTURE_TARGET_2D, 64, 64, 1, 4, NVN_FORMAT_BPTC_UNORM), 5));
        }
    }
    teardown(r);
}

// ---- 3: ASTC 5x4 becomes BC7 when the GPU has no ASTC -----------------------------------------------------------------------
NXTEST(astc_becomes_bc7) {
    Rig r;
    if (!bring_up(r)) {
        CHECK(false);
        return;
    }
    if (!r.dev->features().bc && !r.dev->features().astc_ldr) {
        nxtest::skip("neither BC nor ASTC is available on this GPU");
    } else {
        Tex x;
        if (make_tex(x, info(NVN_TEXTURE_TARGET_2D, 40, 32, 1, 1, NVN_FORMAT_RGBA_ASTC_5x4))) {
            // Constant-colour void-extent blocks (valid ASTC of every footprint, with a known colour).
            const tegra::LevelLayout& lv = x.L.layout.levels[0];
            std::mt19937 rng(7);
            for (uint32_t y = 0; y < lv.blocks_y; ++y)
                for (uint32_t bx = 0; bx < lv.blocks_x; ++bx) {
                    uint8_t* blk = x.lin.data() + lv.linear_offset + y * lv.linear_row_stride + bx * 16;
                    blk[0] = 0xFC;
                    blk[1] = 0xFD;
                    std::memset(blk + 2, 0xFF, 6);
                    uint16_t c[4];
                    for (uint16_t& v : c) v = static_cast<uint16_t>(rng());
                    std::memcpy(blk + 8, c, 8);
                }
            tile_into_storage(x);
            Texture* t = x.t.get();
            uint64_t uploads0 = 0, transcodes0 = 0, uploads1 = 0, transcodes1 = 0;
            VkFormat vk = VK_FORMAT_UNDEFINED;
            gpu::run_on_render_thread([&] {
                uploads0 = gpu::tex_stats().uploads;
                transcodes0 = gpu::tex_stats().transcodes;
            });
            gpu::run_frame_sync([&](Frame& f) {
                gpu::tex_ensure_current(t, f);
                vk = gpu::tex_vk_format(t);
            });
            gpu::run_on_render_thread([&] {
                uploads1 = gpu::tex_stats().uploads;
                transcodes1 = gpu::tex_stats().transcodes;
            });
            CHECK_EQ(uploads1 - uploads0, 1ull);
            if (r.dev->features().astc_ldr) {
                std::printf("    this GPU has ASTC: the image is native ASTC\n");
                CHECK_EQ(vk, VK_FORMAT_ASTC_5x4_UNORM_BLOCK);
                CHECK_EQ(transcodes1 - transcodes0, 0ull);
            } else {
                std::printf("    image format %d (BC7 UNORM is %d), transcodes %llu\n", static_cast<int>(vk), static_cast<int>(VK_FORMAT_BC7_UNORM_BLOCK),
                            static_cast<unsigned long long>(transcodes1 - transcodes0));
                CHECK(vk == VK_FORMAT_BC7_UNORM_BLOCK || vk == VK_FORMAT_BC7_SRGB_BLOCK);
                CHECK_EQ(transcodes1 - transcodes0, 1ull);
            }
        } else {
            CHECK(false);
        }
    }
    teardown(r);
}

// ---- 4: cube, 2D array and 3D views ------------------------------------------------------------------------------------------
NXTEST(views_cube_array_3d) {
    Rig r;
    if (!bring_up(r)) {
        CHECK(false);
        return;
    }
    {
        Tex cube, arr, plain;
        CHECK(make_tex(cube, info(NVN_TEXTURE_TARGET_CUBEMAP, 16, 16, 1, 1, NVN_FORMAT_RGBA8)));
        CHECK(make_tex(arr, info(NVN_TEXTURE_TARGET_2D_ARRAY, 16, 16, 4, 1, NVN_FORMAT_RGBA8)));
        CHECK(make_tex(plain, info(NVN_TEXTURE_TARGET_2D, 16, 16, 1, 1, NVN_FORMAT_RGBA8)));
        Texture* tc = cube.t.get();
        Texture* ta = arr.t.get();
        Texture* tp = plain.t.get();
        gpu::run_on_render_thread([&] {
            ViewRequest q;
            q.type = VK_IMAGE_VIEW_TYPE_CUBE;
            CHECK(gpu::tex_sampled_view(tc, q) != VK_NULL_HANDLE);
            q.type = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
            CHECK(gpu::tex_sampled_view(tc, q) != VK_NULL_HANDLE);
            CHECK(gpu::tex_sampled_view(ta, q) != VK_NULL_HANDLE);
            q.base_layer = 2;
            q.layer_count = 2;
            CHECK(gpu::tex_sampled_view(ta, q) != VK_NULL_HANDLE);
            q = ViewRequest();
            q.type = VK_IMAGE_VIEW_TYPE_2D;
            q.base_layer = 2;
            CHECK(gpu::tex_sampled_view(ta, q) != VK_NULL_HANDLE);
            q = ViewRequest();
            q.type = VK_IMAGE_VIEW_TYPE_3D;
            CHECK(gpu::tex_sampled_view(tp, q) == VK_NULL_HANDLE);
            q.type = VK_IMAGE_VIEW_TYPE_CUBE;
            CHECK(gpu::tex_sampled_view(tp, q) == VK_NULL_HANDLE);
            q.type = VK_IMAGE_VIEW_TYPE_2D;
            CHECK(gpu::tex_sampled_view(tp, q) != VK_NULL_HANDLE);
        });
    }
    {
        // A real 3D image: a 3D view and a 2D view of one slice.
        Tex vol;
        CHECK(make_tex(vol, info(NVN_TEXTURE_TARGET_3D, 8, 8, 4, 1, NVN_FORMAT_RGBA8)));
        Texture* tv = vol.t.get();
        gpu::run_on_render_thread([&] {
            ViewRequest q;
            q.type = VK_IMAGE_VIEW_TYPE_3D;
            CHECK(gpu::tex_sampled_view(tv, q) != VK_NULL_HANDLE);
            q.type = VK_IMAGE_VIEW_TYPE_2D;
            CHECK(gpu::tex_sampled_view(tv, q) != VK_NULL_HANDLE);
        });
    }
    teardown(r);
}

// ---- 5: the sampled view cache -------------------------------------------------------------------------------------------------
NXTEST(sampled_view_cache) {
    Rig r;
    if (!bring_up(r)) {
        CHECK(false);
        return;
    }
    {
        Tex x;
        CHECK(make_tex(x, info(NVN_TEXTURE_TARGET_2D, 32, 32, 1, 3, NVN_FORMAT_RGBA8)));
        Texture* t = x.t.get();
        gpu::run_on_render_thread([&] {
            ViewRequest q;
            q.type = VK_IMAGE_VIEW_TYPE_2D;
            const VkImageView a = gpu::tex_sampled_view(t, q);
            const VkImageView b = gpu::tex_sampled_view(t, q);
            CHECK(a != VK_NULL_HANDLE);
            CHECK(a == b);
            q.base_level = 1;
            q.level_count = 2;
            const VkImageView c = gpu::tex_sampled_view(t, q);
            CHECK(c != VK_NULL_HANDLE);
            CHECK(c != a);
            CHECK(gpu::tex_sampled_view(t, q) == c);
        });
    }
    teardown(r);
}

// ---- 6: depth and depth-stencil textures: no upload, attachment views -------------------------------------------------------------
NXTEST(depth_textures) {
    Rig r;
    if (!bring_up(r)) {
        CHECK(false);
        return;
    }
    {
        Tex d32, d24s8;
        CHECK(make_tex(d32, info(NVN_TEXTURE_TARGET_2D, 32, 32, 1, 1, NVN_FORMAT_DEPTH32F)));
        CHECK(make_tex(d24s8, info(NVN_TEXTURE_TARGET_2D, 32, 32, 1, 1, NVN_FORMAT_DEPTH24_STENCIL8)));
        Texture* td = d32.t.get();
        Texture* ts = d24s8.t.get();
        uint64_t uploads0 = 0, uploads1 = 0;
        gpu::run_on_render_thread([&] { uploads0 = gpu::tex_stats().uploads; });
        gpu::run_frame_sync([&](Frame& f) {
            gpu::tex_ensure_current(td, f);
            gpu::tex_ensure_current(ts, f);
        });
        gpu::run_on_render_thread([&] {
            uploads1 = gpu::tex_stats().uploads;
            CHECK(gpu::tex_is_depth(td));
            CHECK_EQ(gpu::tex_vk_format(td), VK_FORMAT_D32_SFLOAT);
            CHECK_EQ(gpu::tex_aspect(td), VK_IMAGE_ASPECT_DEPTH_BIT);
            CHECK(gpu::tex_attachment_view(td, 0, 0, 1, VK_FORMAT_UNDEFINED) != VK_NULL_HANDLE);
            const VkFormat f24 = gpu::tex_vk_format(ts);
            CHECK(f24 == VK_FORMAT_D24_UNORM_S8_UINT || f24 == VK_FORMAT_D32_SFLOAT_S8_UINT);
            CHECK_EQ(gpu::tex_aspect(ts), VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
            CHECK(gpu::tex_attachment_view(ts, 0, 0, 1, VK_FORMAT_UNDEFINED) != VK_NULL_HANDLE);
            ViewRequest q;
            q.type = VK_IMAGE_VIEW_TYPE_2D;
            q.depth_aspect = true;
            CHECK(gpu::tex_sampled_view(ts, q) != VK_NULL_HANDLE);
            q.depth_aspect = false;
            CHECK(gpu::tex_sampled_view(ts, q) != VK_NULL_HANDLE);
        });
        CHECK_EQ(uploads1 - uploads0, 0ull);
    }
    teardown(r);
}

// ---- 7: colour target transitions -----------------------------------------------------------------------------------------------
NXTEST(color_target_transitions) {
    Rig r;
    if (!bring_up(r)) {
        CHECK(false);
        return;
    }
    {
        Tex x;
        CHECK(make_tex(x, info(NVN_TEXTURE_TARGET_2D, 64, 32, 1, 1, NVN_FORMAT_RGBA8, NVN_TEXTURE_FLAGS_DISPLAY)));
        Texture* t = x.t.get();
        VkImageLayout after_first = VK_IMAGE_LAYOUT_UNDEFINED, after_back = VK_IMAGE_LAYOUT_UNDEFINED;
        gpu::run_frame_sync([&](Frame& f) {
            gpu::tex_transition(t, f, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
            after_first = gpu::tex_layout(t);
            gpu::tex_transition(t, f, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            after_back = gpu::tex_layout(t);
        });
        CHECK_EQ(after_first, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        CHECK_EQ(after_back, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    }
    teardown(r);
}

// ---- 8: samplers: distinct states, equal states share, border colours and anisotropy --------------------------------------------
NXTEST(samplers) {
    Rig r;
    if (!bring_up(r)) {
        CHECK(false);
        return;
    }
    gpu::run_on_render_thread([&] {
        std::set<VkSampler> distinct;
        for (int i = 0; i < 10; ++i) {
            SamplerInfo s;
            s.min_filter = i % 6;
            s.wrap_s = i < 6 ? NVN_WRAP_MODE_REPEAT : NVN_WRAP_MODE_CLAMP;
            distinct.insert(gpu::sampler_for(s));
        }
        CHECK_EQ(distinct.size(), 10u);
        SamplerInfo a, b;
        a.min_filter = NVN_MIN_FILTER_LINEAR_MIPMAP_LINEAR;
        b = a;
        CHECK(gpu::sampler_for(a) == gpu::sampler_for(b));
        CHECK(gpu::sampler_for(a) != VK_NULL_HANDLE);

        // Border colours: transparent black, opaque white, custom floats, and an integer border.
        SamplerInfo tb;
        tb.wrap_s = NVN_WRAP_MODE_CLAMP_TO_BORDER;
        SamplerInfo ow = tb;
        for (float& c : ow.border_color) c = 1.0f;
        SamplerInfo custom[4];
        const float vals[4] = {0.25f, 0.5f, 0.75f, 1.0f};
        for (int i = 0; i < 4; ++i) {
            custom[i] = tb;
            for (float& c : custom[i].border_color) c = vals[i];
        }
        SamplerInfo ints = tb;
        const int32_t iv[4] = {1, 2, 3, 4};
        std::memcpy(ints.border_color, iv, sizeof iv);
        ints.border_kind = 1;
        SamplerInfo aniso = tb;
        aniso.max_anisotropy = 16.0f;
        aniso.min_filter = NVN_MIN_FILTER_LINEAR;
        aniso.mag_filter = 1;

        const VkSampler dummy = gpu::dummy_sampler();
        CHECK(dummy != VK_NULL_HANDLE);
        std::set<VkSampler> bords;
        bords.insert(gpu::sampler_for(tb));
        bords.insert(gpu::sampler_for(ow));
        for (int i = 0; i < 4; ++i) bords.insert(gpu::sampler_for(custom[i]));
        bords.insert(gpu::sampler_for(ints));
        CHECK(bords.count(VK_NULL_HANDLE) == 0);
        CHECK(gpu::sampler_for(aniso) != VK_NULL_HANDLE);
        CHECK(gpu::sampler_for(aniso) == gpu::sampler_for(aniso));
    });
    teardown(r);
}

// ---- 8b: display tuning on the samplers: anisotropy and LOD bias only where the rules allow ---------------------------------------
NXTEST(sampler_tuning) {
    Rig r;
    if (!bring_up(r)) {
        CHECK(false);
        return;
    }
    const bool aniso_ok = r.dev->features().sampler_anisotropy;
    std::printf("    sampler_anisotropy on this device: %s\n", aniso_ok ? "yes" : "no");
    gpu::run_on_render_thread([&] {
        // Puts the tuning back to its defaults when the case ends, also when a check above failed.
        struct Reset {
            ~Reset() {
                gfx::tuning().anisotropy.store(0);
                gfx::tuning().lod_bias.store(0.0f);
            }
        } reset;
        auto set_tuning = [](int aniso, float bias) {
            gfx::tuning().anisotropy.store(aniso);
            gfx::tuning().lod_bias.store(bias);
        };

        // 1 and 2: linear-mipmap-linear filters take both the anisotropy and the LOD bias.
        SamplerInfo L;
        L.min_filter = NVN_MIN_FILTER_LINEAR_MIPMAP_LINEAR;
        L.mag_filter = NVN_MAG_FILTER_LINEAR;
        L.max_anisotropy = 1;
        set_tuning(0, 0.0f);
        const VkSampler base = gpu::sampler_for(L);
        CHECK(base != VK_NULL_HANDLE);

        set_tuning(8, 0.0f);
        const VkSampler aniso8 = gpu::sampler_for(L);
        if (aniso_ok) {
            CHECK(aniso8 != base);
        } else {
            std::printf("    anisotropy is not available on this GPU: the anisotropy handle check is skipped\n");
        }
        set_tuning(0, 0.0f);
        CHECK(gpu::sampler_for(L) == base);

        set_tuning(0, 0.5f);
        const VkSampler bias05 = gpu::sampler_for(L);
        CHECK(bias05 != base);
        CHECK(bias05 != aniso8);
        set_tuning(0, 0.0f);
        CHECK(gpu::sampler_for(L) == base);

        // 3: nearest filtering is never changed.
        SamplerInfo N;
        N.min_filter = NVN_MIN_FILTER_NEAREST;
        N.mag_filter = NVN_MAG_FILTER_NEAREST;
        set_tuning(0, 0.0f);
        const VkSampler nearest0 = gpu::sampler_for(N);
        CHECK(nearest0 != VK_NULL_HANDLE);
        set_tuning(16, -1.0f);
        CHECK(gpu::sampler_for(N) == nearest0);
        set_tuning(0, 0.0f);

        // 4: comparison samplers are never changed.
        SamplerInfo C = L;
        C.compare_mode = NVN_COMPARE_MODE_COMPARE_R_TO_TEXTURE;
        set_tuning(0, 0.0f);
        const VkSampler cmp0 = gpu::sampler_for(C);
        CHECK(cmp0 != VK_NULL_HANDLE);
        set_tuning(16, 0.0f);
        CHECK(gpu::sampler_for(C) == cmp0);
        set_tuning(0, 1.0f);
        CHECK(gpu::sampler_for(C) == cmp0);
        set_tuning(0, 0.0f);

        // 5: linear minification without mipmaps is changed by neither the anisotropy nor the LOD bias.
        SamplerInfo Lin;
        Lin.min_filter = NVN_MIN_FILTER_LINEAR;
        Lin.mag_filter = NVN_MAG_FILTER_LINEAR;
        set_tuning(0, 0.0f);
        const VkSampler lin0 = gpu::sampler_for(Lin);
        CHECK(lin0 != VK_NULL_HANDLE);
        set_tuning(16, 0.0f);
        CHECK(gpu::sampler_for(Lin) == lin0);
        set_tuning(0, 1.0f);
        CHECK(gpu::sampler_for(Lin) == lin0);
    });
    teardown(r);
}

// ---- 8c: the XC3 off-upscaler negative material bias drops only material samplers and invalidates the sampler cache -------
NXTEST(sampler_drop_game_lod_bias) {
    Rig r;
    if (!bring_up(r)) {
        CHECK(false);
        return;
    }
    gpu::run_on_render_thread([&] {
        struct Reset {
            ~Reset() {
                gfx::tuning().anisotropy.store(0);
                gfx::tuning().lod_bias.store(0.0f);
                gfx::tuning().upscale_lod_bias.store(0.0f);
                gfx::tuning().drop_game_lod_bias.store(false);
            }
        } reset;
        SamplerInfo material;
        material.min_filter = NVN_MIN_FILTER_LINEAR_MIPMAP_LINEAR;
        material.mag_filter = NVN_MAG_FILTER_LINEAR;
        material.max_anisotropy = 4.0f;
        material.lod_bias = -1.5f;
        SamplerInfo non_material = material;
        non_material.max_anisotropy = 1.0f;
        SamplerInfo positive = material;
        positive.lod_bias = 1.0f;
        auto set_drop = [](bool value) { gfx::tuning().drop_game_lod_bias.store(value, std::memory_order_relaxed); };

        set_drop(false);
        const VkSampler base_material = gpu::sampler_for(material);
        const VkSampler base_non_material = gpu::sampler_for(non_material);
        const VkSampler base_positive = gpu::sampler_for(positive);
        CHECK(base_material != VK_NULL_HANDLE);
        CHECK(base_non_material != VK_NULL_HANDLE);
        CHECK(base_positive != VK_NULL_HANDLE);

        set_drop(true);
        const VkSampler dropped_material = gpu::sampler_for(material);
        CHECK(dropped_material != VK_NULL_HANDLE);
        CHECK(dropped_material != base_material);
        CHECK(gpu::sampler_for(non_material) == base_non_material);
        CHECK(gpu::sampler_for(positive) == base_positive);
        set_drop(false);
        CHECK(gpu::sampler_for(material) == base_material);   // cache reuses the original state

        // The player's manual bias still applies with the game's bias cleared.
        gfx::tuning().lod_bias.store(0.25f, std::memory_order_relaxed);
        set_drop(false);
        const VkSampler manual_base = gpu::sampler_for(material);
        set_drop(true);
        const VkSampler manual_dropped = gpu::sampler_for(material);
        CHECK(manual_dropped != manual_base);
        CHECK(manual_dropped != dropped_material);
        set_drop(false);
        gfx::tuning().lod_bias.store(0.0f, std::memory_order_relaxed);

        // The automatic temporal bias still adds on material samplers after the drop.
        gfx::tuning().upscale_lod_bias.store(-0.5f, std::memory_order_relaxed);
        set_drop(true);
        CHECK(gpu::sampler_for(material) != dropped_material);
        gfx::tuning().upscale_lod_bias.store(0.0f, std::memory_order_relaxed);
        set_drop(false);
    });
    teardown(r);
}

// ---- 9: CPU rewrites are uploaded; a GPU write suppresses uploads until the CPU writes again ----------------------------------
NXTEST(cpu_dirty_and_gpu_written) {
    Rig r;
    if (!bring_up(r)) {
        CHECK(false);
        return;
    }
    {
        Tex x;
        CHECK(make_tex(x, info(NVN_TEXTURE_TARGET_2D, 16, 16, 1, 1, NVN_FORMAT_RGBA8)));
        Texture* t = x.t.get();
        fill_random(x.lin, 11);
        tile_into_storage(x);
        gpu::run_frame_sync([&](Frame& f) { gpu::tex_ensure_current(t, f); });
        std::vector<uint8_t> got;
        CHECK(read_back(*r.dev, t, x.L, got));
        CHECK(first_diff(got, x.lin) < 0);
        uint64_t u0 = 0, u1 = 0, u2 = 0;
        gpu::run_on_render_thread([&] { u0 = gpu::tex_stats().uploads; });

        // The CPU writes new data and marks it: the next use uploads it.
        fill_random(x.lin, 12);
        tile_into_storage(x);
        gpu::mark_texture_cpu_dirty(t);
        gpu::run_frame_sync([&](Frame& f) { gpu::tex_ensure_current(t, f); });
        gpu::run_on_render_thread([&] { u1 = gpu::tex_stats().uploads; });
        CHECK_EQ(u1 - u0, 1ull);
        CHECK(read_back(*r.dev, t, x.L, got));
        CHECK(first_diff(got, x.lin) < 0);

        // The GPU writes (marked as written): new CPU data without a mark is not uploaded, the GPU content stays.
        std::vector<uint8_t> gpu_content = x.lin;
        gpu::run_on_render_thread([&] { gpu::tex_mark_gpu_written(t); });
        fill_random(x.lin, 13);
        tile_into_storage(x);
        gpu::run_frame_sync([&](Frame& f) { gpu::tex_ensure_current(t, f); });
        gpu::run_on_render_thread([&] { u2 = gpu::tex_stats().uploads; });
        CHECK_EQ(u2 - u1, 0ull);
        CHECK(read_back(*r.dev, t, x.L, got));
        CHECK(first_diff(got, gpu_content) < 0);
        std::printf("    uploads: first %llu, after CPU write %llu, after GPU write %llu\n", static_cast<unsigned long long>(u0),
                    static_cast<unsigned long long>(u1), static_cast<unsigned long long>(u2));
    }
    teardown(r);
}

// ---- 10: download of a render target after a clear, untiled back to the clear colour ---------------------------------------------
NXTEST(download_render_target_after_clear) {
    Rig r;
    if (!bring_up(r)) {
        CHECK(false);
        return;
    }
    {
        Tex x;
        CHECK(make_tex(x, info(NVN_TEXTURE_TARGET_2D, 64, 64, 1, 1, NVN_FORMAT_RGBA8)));
        Texture* t = x.t.get();
        const float rgba[4] = {64.0f / 255.0f, 128.0f / 255.0f, 200.0f / 255.0f, 1.0f};
        bool downloaded = false;
        gpu::run_frame_sync([&](Frame& f) {
            gpu::tex_transition(t, f, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            VkClearColorValue c = {};
            std::memcpy(c.float32, rgba, sizeof rgba);
            const VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vkCmdClearColorImage(f.cb, gpu::tex_image(t), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &c, 1, &range);
            gpu::tex_transition(t, f, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
            gpu::tex_mark_gpu_written(t);
        });
        downloaded = gpu::download_texture(t);
        CHECK(downloaded);
        if (downloaded) {
            std::vector<uint8_t> lin(static_cast<size_t>(x.L.layout.linear_size), 0);
            tegra::untile(x.L.desc, x.L.layout, x.mem.data(), lin.data());
            const uint8_t want[4] = {64, 128, 200, 255};
            size_t bad = 0;
            for (size_t i = 0; i + 4 <= static_cast<size_t>(64 * 64 * 4); i += 4)
                if (std::memcmp(&lin[i], want, 4) != 0) ++bad;
            CHECK_MSG(bad == 0, (std::to_string(bad) + " texels differ from the clear colour").c_str());
            std::printf("    downloaded: %s\n", bad == 0 ? "every texel is the clear colour" : "DIFFERS");
        }
    }
    teardown(r);
}

// ---- 11: a format the device cannot make: null, counted once --------------------------------------------------------------------
NXTEST(failure_no_format) {
    Rig r;
    if (!bring_up(r)) {
        CHECK(false);
        return;
    }
    {
        Tex x;
        CHECK(make_tex(x, info(NVN_TEXTURE_TARGET_2D, 16, 16, 1, 1, NVN_FORMAT_RGBA8)));
        static FormatInfo bad;
        bad = *format_info(NVN_FORMAT_RGBA8);
        bad.vk = VK_FORMAT_UNDEFINED;
        bad.vk_fallback = VK_FORMAT_UNDEFINED;
        x.t->fmt = &bad;
        Texture* t = x.t.get();
        gpu::run_on_render_thread([&] {
            const uint64_t f0 = gpu::tex_stats().failed;
            const uint64_t c0 = gpu::tex_stats().images;
            CHECK(gpu::tex_gpu(t) == nullptr);
            CHECK(gpu::tex_gpu(t) == nullptr);
            ViewRequest q;
            CHECK(gpu::tex_sampled_view(t, q) == VK_NULL_HANDLE);
            CHECK_EQ(gpu::tex_stats().failed - f0, 1ull);
            CHECK_EQ(gpu::tex_stats().images - c0, 0ull);
        });
        gpu::run_frame_sync([&](Frame& f) { gpu::tex_ensure_current(t, f); });
    }
    teardown(r);
}

// ---- 12: dummy views and the dummy sampler exist and are stable -------------------------------------------------------------------
NXTEST(dummy_views_and_sampler) {
    Rig r;
    if (!bring_up(r)) {
        CHECK(false);
        return;
    }
    gpu::run_on_render_thread([&] {
        const VkImageViewType types[] = {VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_VIEW_TYPE_2D_ARRAY, VK_IMAGE_VIEW_TYPE_CUBE, VK_IMAGE_VIEW_TYPE_CUBE_ARRAY,
                                         VK_IMAGE_VIEW_TYPE_3D};
        for (VkImageViewType ty : types) {
            const VkImageView v = gpu::dummy_view(ty, false);
            CHECK(v != VK_NULL_HANDLE);
            CHECK(gpu::dummy_view(ty, false) == v);
            for (int component : {2, 3}) {
                const VkImageView integer = gpu::dummy_view(ty, false, component);
                CHECK(integer != VK_NULL_HANDLE);
                CHECK(integer != v);
                CHECK(gpu::dummy_view(ty, false, component) == integer);
            }
        }
        CHECK(gpu::dummy_view(VK_IMAGE_VIEW_TYPE_2D, true) != VK_NULL_HANDLE);
        CHECK(gpu::dummy_sampler() != VK_NULL_HANDLE);
        CHECK(gpu::dummy_sampler() == gpu::dummy_sampler());
    });
    teardown(r);
}

// ---- 13: a 3D image: layout barriers cover every slice, no validation warnings ------------------------------------------------
NXTEST(transition_3d_texture_no_warnings) {
    Rig r;
    if (!bring_up(r)) {
        CHECK(false);
        return;
    }
    {
        Tex x;
        CHECK(make_tex(x, info(NVN_TEXTURE_TARGET_3D, 8, 8, 4, 3, NVN_FORMAT_RGBA8)));
        fill_random(x.lin, 21);
        tile_into_storage(x);
        Texture* t = x.t.get();
        VkImageLayout after_upload = VK_IMAGE_LAYOUT_UNDEFINED, after_src = VK_IMAGE_LAYOUT_UNDEFINED, after_back = VK_IMAGE_LAYOUT_UNDEFINED;
        gpu::run_frame_sync([&](Frame& f) {
            gpu::tex_ensure_current(t, f);
            after_upload = gpu::tex_layout(t);
            gpu::tex_transition(t, f, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            gpu::tex_transition(t, f, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            after_src = gpu::tex_layout(t);
            gpu::tex_transition(t, f, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            after_back = gpu::tex_layout(t);
        });
        CHECK_EQ(after_upload, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        CHECK_EQ(after_src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        CHECK_EQ(after_back, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        const ValidationStats v = r.dev->validation_stats();
        std::printf("    3D 8x8x4 RGBA8, 3 levels: validation %llu errors, %llu warnings after the transitions\n",
                    static_cast<unsigned long long>(v.errors), static_cast<unsigned long long>(v.warnings));
        CHECK_EQ(v.errors, 0ull);
        CHECK_EQ(v.warnings, 0ull);
    }
    teardown(r);
}

// ---- 14: raw-bit aliases of 32-bit integer and float formats -------------------------------------------------------------------
NXTEST(sampled_view_float_alias_of_uint_texture) {
    Rig r;
    if (!bring_up(r)) {
        CHECK(false);
        return;
    }
    {
        Tex u, fl, rgba;
        CHECK(make_tex(u, info(NVN_TEXTURE_TARGET_2D, 16, 16, 1, 1, NVN_FORMAT_R32UI)));
        CHECK(make_tex(fl, info(NVN_TEXTURE_TARGET_2D, 16, 16, 1, 1, NVN_FORMAT_R32F)));
        CHECK(make_tex(rgba, info(NVN_TEXTURE_TARGET_2D, 16, 16, 1, 1, NVN_FORMAT_RGBA8)));
        Texture* tu = u.t.get();
        Texture* tf = fl.t.get();
        Texture* tr = rgba.t.get();
        bool explicit_float_ok = false, explicit_uint_ok = false, incompatible_rejected = false;
        gpu::run_on_render_thread([&] {
            ViewRequest q;
            q.component = 1;   // float shader over the uint texture: R32_SFLOAT alias
            const VkImageView vfloat = gpu::tex_sampled_view(tu, q);
            q.component = 3;   // uint shader: the image's own R32_UINT
            const VkImageView vuint = gpu::tex_sampled_view(tu, q);
            q.component = 0;   // unknown: the image's own format
            const VkImageView vown = gpu::tex_sampled_view(tu, q);
            CHECK(vfloat != VK_NULL_HANDLE);
            CHECK(vuint != VK_NULL_HANDLE);
            CHECK(vown != VK_NULL_HANDLE);
            CHECK(vfloat != vuint);
            q.component = 1;
            CHECK(gpu::tex_sampled_view(tu, q) == vfloat);
            // The reverse: a float texture read by a uint shader gets the R32_UINT alias.
            q.component = 3;
            const VkImageView fuint = gpu::tex_sampled_view(tf, q);
            q.component = 0;
            const VkImageView fown = gpu::tex_sampled_view(tf, q);
            CHECK(fuint != VK_NULL_HANDLE);
            CHECK(fown != VK_NULL_HANDLE);
            CHECK(fuint != fown);
            // Explicit views must also agree with the shader's sampled type.
            q.format = VK_FORMAT_R32_UINT;
            q.component = 1;
            explicit_float_ok = gpu::tex_sampled_view(tf, q) == fown;
            q.format = VK_FORMAT_R32_SFLOAT;
            q.component = 3;
            explicit_uint_ok = gpu::tex_sampled_view(tu, q) == vuint;
            // No raw-bit alias is implemented for this class: never return a float view to UINT.
            q.format = VK_FORMAT_UNDEFINED;
            incompatible_rejected = gpu::tex_sampled_view(tr, q) == VK_NULL_HANDLE;
            // Colour attachments of the uint texture render through the float alias; RGBA8 is unchanged.
            CHECK_EQ(gpu::tex_attachment_format(tu, VK_FORMAT_UNDEFINED), VK_FORMAT_R32_SFLOAT);
            CHECK(gpu::tex_attachment_view(tu, 0, 0, 1, VK_FORMAT_UNDEFINED) != VK_NULL_HANDLE);
            CHECK_EQ(gpu::tex_attachment_format(tr, VK_FORMAT_UNDEFINED), VK_FORMAT_R8G8B8A8_UNORM);
        });
        CHECK(explicit_float_ok);
        CHECK(explicit_uint_ok);
        CHECK(incompatible_rejected);
    }
    teardown(r);
}

// ---- 15: sampled layout by format: colour vs depth and stencil ----------------------------------------------------------------
NXTEST(sampled_layout_by_format) {
    Rig r;
    if (!bring_up(r)) {
        CHECK(false);
        return;
    }
    {
        Tex rgba, d32, d24s8;
        CHECK(make_tex(rgba, info(NVN_TEXTURE_TARGET_2D, 16, 16, 1, 1, NVN_FORMAT_RGBA8)));
        CHECK(make_tex(d32, info(NVN_TEXTURE_TARGET_2D, 32, 32, 1, 1, NVN_FORMAT_DEPTH32F)));
        CHECK(make_tex(d24s8, info(NVN_TEXTURE_TARGET_2D, 32, 32, 1, 1, NVN_FORMAT_DEPTH24_STENCIL8)));
        Texture* tr = rgba.t.get();
        Texture* td = d32.t.get();
        Texture* ts = d24s8.t.get();
        gpu::run_on_render_thread([&] {
            CHECK_EQ(gpu::tex_sampled_layout(tr), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            CHECK_EQ(gpu::tex_sampled_layout(td), VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
            CHECK_EQ(gpu::tex_sampled_layout(ts), VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
        });
        VkImageLayout after = VK_IMAGE_LAYOUT_UNDEFINED;
        gpu::run_frame_sync([&](Frame& f) {
            gpu::tex_transition(td, f, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
            after = gpu::tex_layout(td);
        });
        CHECK_EQ(after, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
        CHECK_EQ(after, gpu::tex_sampled_layout(td));
    }
    teardown(r);
}

// ---- 16: dummy storage views: types, formats, cache, cube as 2D array ----------------------------------------------------------
NXTEST(dummy_storage_view_types_and_cache) {
    Rig r;
    if (!bring_up(r)) {
        CHECK(false);
        return;
    }
    gpu::run_on_render_thread([&] {
        const VkImageViewType types[] = {VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_VIEW_TYPE_2D_ARRAY, VK_IMAGE_VIEW_TYPE_3D, VK_IMAGE_VIEW_TYPE_1D};
        const VkFormat formats[] = {VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R32_UINT, VK_FORMAT_R32_SFLOAT};
        std::vector<VkImageView> seen;
        for (VkImageViewType ty : types)
            for (VkFormat fm : formats) {
                const VkImageView v = gpu::dummy_storage_view(ty, fm);
                CHECK(v != VK_NULL_HANDLE);
                CHECK(gpu::dummy_storage_view(ty, fm) == v);
                seen.push_back(v);
            }
        // Each (type, format) pair is its own view.
        const std::set<VkImageView> distinct(seen.begin(), seen.end());
        CHECK_EQ(distinct.size(), seen.size());
        CHECK_EQ(distinct.size(), 12u);
        // Cube requests use the 2D array dummy of the same format.
        const VkImageView arr_u = gpu::dummy_storage_view(VK_IMAGE_VIEW_TYPE_2D_ARRAY, VK_FORMAT_R32_UINT);
        CHECK(gpu::dummy_storage_view(VK_IMAGE_VIEW_TYPE_CUBE, VK_FORMAT_R32_UINT) == arr_u);
        const VkImageView arr_c = gpu::dummy_storage_view(VK_IMAGE_VIEW_TYPE_2D_ARRAY, VK_FORMAT_R8G8B8A8_UNORM);
        CHECK(gpu::dummy_storage_view(VK_IMAGE_VIEW_TYPE_CUBE_ARRAY, VK_FORMAT_R8G8B8A8_UNORM) == arr_c);
        // UNDEFINED format means RGBA8 UNORM.
        CHECK(gpu::dummy_storage_view(VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_UNDEFINED) == gpu::dummy_storage_view(VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM));
    });
    teardown(r);
}

// ---- 17: tex_has_storage: every uncompressed colour image has the storage usage ------------------------------------------------
NXTEST(has_storage_for_colour_images) {
    Rig r;
    if (!bring_up(r)) {
        CHECK(false);
        return;
    }
    {
        Tex img_on, img_off;
        CHECK(make_tex(img_on, info(NVN_TEXTURE_TARGET_2D, 16, 16, 1, 1, NVN_FORMAT_RGBA8, NVN_TEXTURE_FLAGS_IMAGE)));
        CHECK(make_tex(img_off, info(NVN_TEXTURE_TARGET_2D, 16, 16, 1, 1, NVN_FORMAT_RGBA8)));
        Texture* ton = img_on.t.get();
        Texture* toff = img_off.t.get();
        gpu::run_on_render_thread([&] {
            CHECK(gpu::tex_has_storage(ton));
            // the IMAGE flag is only a hint (the game does not set it on the fog volume a vertex shader writes): every uncompressed
            // colour image keeps the storage usage
            CHECK(gpu::tex_has_storage(toff));
        });
    }
    teardown(r);
}

// ---- 18: ASTC with a disk cache entry of RGBA8 or BC5: the image is made in the entry's format ----------------------------------

namespace fs = std::filesystem;

namespace {

namespace be = nxrt::nvn::be;

void put32(std::vector<uint8_t>& v, uint32_t x) {
    for (int i = 0; i < 4; ++i) v.push_back(static_cast<uint8_t>(x >> (8 * i)));
}
void put64(std::vector<uint8_t>& v, uint64_t x) {
    for (int i = 0; i < 8; ++i) v.push_back(static_cast<uint8_t>(x >> (8 * i)));
}
uint64_t get64(const uint8_t* p) {
    uint64_t v = 0;
    for (int i = 7; i >= 0; --i) v = (v << 8) | p[i];
    return v;
}

// A new cache folder for one case, set as the cache folder (the env var wins over the config; no_cache() undoes it).
fs::path new_cache_dir(const char* tag) {
    const fs::path dir = fs::temp_directory_path() /
                         (std::string("nxrt_texgpu_") + tag + "_" +
                          std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::error_code ec;
    fs::create_directories(dir, ec);
#ifdef _WIN32
    _putenv_s("NXRT_NVN_BC7_CACHE", dir.string().c_str());
#else
    setenv("NXRT_NVN_BC7_CACHE", dir.string().c_str(), 1);
#endif
    return dir;
}

// Level table of a tight cache entry: RGBA8 texels (4 bytes each) or 4x4 blocks (16 bytes each); all layers of a level back to back.
std::vector<be::PreparedLevel> tight_table(const TexLayout& L, bool rgba8) {
    std::vector<be::PreparedLevel> v;
    uint64_t off = 0;
    for (const tegra::LevelLayout& lv : L.layout.levels) {
        be::PreparedLevel p{};
        p.width = lv.width;
        p.height = lv.height;
        p.depth = lv.depth;
        const uint64_t per_slice = rgba8 ? static_cast<uint64_t>(lv.width) * lv.height * 4
                                         : static_cast<uint64_t>((lv.width + 3) / 4) * ((lv.height + 3) / 4) * 16;
        p.offset = off;
        p.size = per_slice * lv.depth * L.layers;
        off += p.size;
        v.push_back(p);
    }
    return v;
}

// The RGBA8 image of a 2D texture (one layer, one slice): texel (x, y) of level i is (x, y, i, 255).
std::vector<uint8_t> rgba8_pattern(const TexLayout& L) {
    const std::vector<be::PreparedLevel> t = tight_table(L, true);
    std::vector<uint8_t> v(static_cast<size_t>(t.back().offset + t.back().size));
    for (size_t i = 0; i < t.size(); ++i)
        for (uint32_t y = 0; y < t[i].height; ++y)
            for (uint32_t x = 0; x < t[i].width; ++x) {
                uint8_t* px = v.data() + t[i].offset + (static_cast<uint64_t>(y) * t[i].width + x) * 4;
                px[0] = static_cast<uint8_t>(x);
                px[1] = static_cast<uint8_t>(y);
                px[2] = static_cast<uint8_t>(i);
                px[3] = 255;
            }
    return v;
}

// Overwrites a cache file with an entry in the layout cache_write uses: magic, version 1, key, VkFormat, level and layer counts,
// the level table, then the data.
void write_entry(const fs::path& file, uint64_t key, VkFormat format, const std::vector<be::PreparedLevel>& level, uint32_t layers,
                 const std::vector<uint8_t>& data) {
    std::vector<uint8_t> head;
    const uint8_t magic[4] = {'N', 'X', 'B', '7'};
    head.insert(head.end(), magic, magic + 4);
    put32(head, 1);
    put64(head, key);
    put32(head, static_cast<uint32_t>(format));
    put32(head, static_cast<uint32_t>(level.size()));
    put32(head, layers);
    for (const be::PreparedLevel& l : level) {
        put32(head, l.width);
        put32(head, l.height);
        put32(head, l.depth);
        put64(head, l.offset);
        put64(head, l.size);
    }
    std::ofstream f(file, std::ios::binary | std::ios::trunc);
    f.write(reinterpret_cast<const char*>(head.data()), static_cast<std::streamsize>(head.size()));
    f.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
}

// The one .bc7 file of a folder and its key (read from the header). False when the folder does not hold exactly one file.
bool single_entry(const fs::path& dir, fs::path& file, uint64_t& key) {
    std::vector<fs::path> files;
    std::error_code ec;
    for (const auto& e : fs::recursive_directory_iterator(dir, ec))
        if (e.is_regular_file(ec) && e.path().extension() == ".bc7") files.push_back(e.path());
    if (files.size() != 1) return false;
    file = files[0];
    std::ifstream f(file, std::ios::binary);
    uint8_t head[16];
    if (!f.read(reinterpret_cast<char*>(head), sizeof head)) return false;
    key = get64(head + 8);
    return true;
}

// Copies every level of the image into a host buffer at the offsets of `table` (tight texel rows). As read_back, the image is moved
// to TRANSFER_SRC and back to the layout it had.
bool read_back_tight(Device& dev, Texture* t, const std::vector<be::PreparedLevel>& table, uint32_t layers, std::vector<uint8_t>& out) {
    const uint64_t size = table.back().offset + table.back().size;
    out.assign(static_cast<size_t>(size), 0);
    gfx::Buffer rb;
    gpu::finish();
    gpu::run_frame_sync([&](Frame& f) {
        if (dev.create_buffer(size, VK_BUFFER_USAGE_TRANSFER_DST_BIT, MemoryUse::Readback, &rb, "test readback") != VK_SUCCESS) return;
        const VkImageLayout prev = gpu::tex_layout(t);
        gpu::tex_transition(t, f, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        std::vector<VkBufferImageCopy> regions;
        for (uint32_t l = 0; l < table.size(); ++l) {
            VkBufferImageCopy r = {};
            r.bufferOffset = table[l].offset;
            r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, l, 0, layers};
            r.imageExtent = {table[l].width, table[l].height, table[l].depth};
            regions.push_back(r);
        }
        vkCmdCopyImageToBuffer(f.cb, gpu::tex_image(t), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb.buffer, static_cast<uint32_t>(regions.size()),
                               regions.data());
        if (prev != VK_IMAGE_LAYOUT_UNDEFINED) gpu::tex_transition(t, f, prev);
    });
    if (!rb) return false;
    dev.invalidate_buffer(rb);
    std::memcpy(out.data(), rb.mapped, static_cast<size_t>(size));
    dev.destroy_buffer(rb);
    return true;
}

// One ASTC 4x4 UNORM texture (40x32, 3 levels, constant-colour void-extent blocks) whose cache folder holds an entry of `entry` format
// (RGBA8 or BC5). prepare_texture writes the BC7 entry first; the hand-made entry replaces it; the upload must make the image in the
// entry's format. For RGBA8 the image is read back and must equal the entry's pattern. For BC5 the format and the upload are checked
// (validation is checked at teardown).
void cache_entry_case(const char* what, VkFormat entry) {
    Rig r;
    if (!bring_up(r)) {
        CHECK(false);
        return;
    }
    if (r.dev->features().astc_ldr) {
        nxtest::skip("this GPU has ASTC: the cache entries are not used");
    } else if (!r.dev->features().bc) {
        nxtest::skip("textureCompressionBC is not available on this GPU");
    } else {
        std::printf("    %s\n", what);
        const bool rgba8 = entry == VK_FORMAT_R8G8B8A8_UNORM;
        const fs::path dir = new_cache_dir(rgba8 ? "rgba8" : "bc5");
        Tex x;
        if (make_tex(x, info(NVN_TEXTURE_TARGET_2D, 40, 32, 1, 3, NVN_FORMAT_RGBA_ASTC_4x4))) {
            for (size_t l = 0; l < x.L.layout.levels.size(); ++l) {
                const tegra::LevelLayout& lv = x.L.layout.levels[l];
                std::mt19937 rng(static_cast<uint32_t>(7 + l));
                for (uint32_t y = 0; y < lv.blocks_y; ++y)
                    for (uint32_t bx = 0; bx < lv.blocks_x; ++bx) {
                        uint8_t* blk = x.lin.data() + lv.linear_offset + y * lv.linear_row_stride + bx * 16;
                        blk[0] = 0xFC;
                        blk[1] = 0xFD;
                        std::memset(blk + 2, 0xFF, 6);
                        uint16_t c[4];
                        for (uint16_t& v : c) v = static_cast<uint16_t>(rng());
                        std::memcpy(blk + 8, c, 8);
                    }
            }
            tile_into_storage(x);
            Texture* t = x.t.get();

            be::PreparedTexture prep;
            CHECK_MSG(be::prepare_texture(*t, be::TexCaps(), prep), prep.error);
            fs::path file;
            uint64_t key = 0;
            if (!single_entry(dir, file, key)) {
                CHECK_MSG(false, "expected one BC7 cache file after the first prepare");
            } else {
                const std::vector<be::PreparedLevel> table = tight_table(x.L, rgba8);
                std::vector<uint8_t> data;
                if (rgba8) {
                    data = rgba8_pattern(x.L);
                } else {
                    data.assign(static_cast<size_t>(table.back().offset + table.back().size), 0);
                    fill_random(data, 901);
                }
                write_entry(file, key, entry, table, x.L.layers, data);
                CHECK_EQ(be::cache_entry_format(*t), entry);

                uint64_t uploads0 = 0, uploads1 = 0;
                VkFormat vk = VK_FORMAT_UNDEFINED;
                gpu::run_on_render_thread([&] { uploads0 = gpu::tex_stats().uploads; });
                gpu::run_frame_sync([&](Frame& f) {
                    gpu::tex_ensure_current(t, f);
                    vk = gpu::tex_vk_format(t);
                });
                gpu::run_on_render_thread([&] { uploads1 = gpu::tex_stats().uploads; });
                CHECK_EQ(uploads1 - uploads0, 1ull);
                CHECK_EQ(vk, entry);
                std::printf("    image format %d (entry %d)\n", static_cast<int>(vk), static_cast<int>(entry));
                if (rgba8) {
                    std::vector<uint8_t> got;
                    CHECK_MSG(read_back_tight(*r.dev, t, table, x.L.layers, got), "RGBA8 readback failed");
                    CHECK_MSG(got == data, "RGBA8 image differs from the entry");
                }
            }
            std::error_code ec;
            fs::remove_all(dir, ec);
        }
        no_cache();
    }
    teardown(r);
}

}  // namespace

NXTEST(astc_with_rgba8_and_bc5_cache_entries) {
    cache_entry_case("RGBA8 cache entry: the image is R8G8B8A8_UNORM and reads back as the entry", VK_FORMAT_R8G8B8A8_UNORM);
    cache_entry_case("BC5 cache entry: the image is BC5_UNORM and the upload completes", VK_FORMAT_BC5_UNORM_BLOCK);
}

// ---- shutdown with a texture still alive: no pointer to a freed image stays behind --------------------------------------------------
// Regression for the validation error "vkCmdPipelineBarrier2: pImageMemoryBarriers[0].image is VK_NULL_HANDLE" (and the crashes behind it)
// in gfx_nvn_scene_state: a texture the game (or a test) never finalizes stays in the registry when the back end shuts down, and
// gpu::tex_shutdown frees every image. The texture kept its pointer to the freed image; the next texture made over the same memory with
// the same shape found it as an alias and used freed memory.
NXTEST(shutdown_detaches_live_textures_from_freed_images) {
    const TextureBuilderInfo b = info(NVN_TEXTURE_TARGET_2D, 16, 16, 1, 1, NVN_FORMAT_RGBA8);
    Tex a;
    {
        Rig r;
        if (!bring_up(r)) {
            CHECK(false);
            return;
        }
        REQUIRE(make_tex(a, b));
        fill_random(a.lin, 7);
        tile_into_storage(a);
        be::texture_registry_add(a.t.get());
        gpu::run_frame_sync([&](Frame& f) { gpu::tex_ensure_current(a.t.get(), f); });
        CHECK(a.t->gpu != nullptr);
        teardown(r);   // a is still alive and registered
        CHECK(a.t->gpu == nullptr);
    }
    {
        Rig r;
        if (!bring_up(r)) {
            CHECK(false);
            return;
        }
        Tex c;
        REQUIRE(make_tex(c, b));
        c.t->mem = a.mem.data();   // the same memory and shape as a: the registry offers a as an alias
        c.lin = a.lin;
        be::texture_registry_add(c.t.get());
        gpu::run_frame_sync([&](Frame& f) { gpu::tex_ensure_current(c.t.get(), f); });
        std::vector<uint8_t> got;
        CHECK(read_back(*r.dev, c.t.get(), c.L, got));
        CHECK_MSG(first_diff(got, a.lin) < 0, "the new texture holds the content of the storage");
        be::texture_registry_remove(c.t.get());
        c.t = Ref<Texture>();
        teardown(r);
    }
    be::texture_registry_remove(a.t.get());
}

// ---- background preparation (S21, src/gfx/nvn/nvn_texprep.cpp) -------------------------------------------------------------
// A bound texture is prepared on a worker; the render thread uses the result when the storage is unchanged and prepares the texture itself when the storage
// changed under the job (content hash) or the CPU reported a write (generation). Either way the image holds exactly what the storage holds at the first use.
NXTEST(texprep_background_upload) {
    Rig r;
    if (!bring_up(r)) {
        CHECK(false);
        return;
    }
    if (!r.dev->features().bc) {
        nxtest::skip("textureCompressionBC is not available on this GPU");
        teardown(r);
        return;
    }
    namespace tp = nxrt::nvn::be::texprep;
    {
        const TextureBuilderInfo b = info(NVN_TEXTURE_TARGET_2D, 256, 256, 1, 5, NVN_FORMAT_BPTC_UNORM);
        auto upload_and_compare = [&](Tex& x, const char* what) {
            Texture* t = x.t.get();
            gpu::run_frame_sync([&](Frame& f) { gpu::tex_ensure_current(t, f); });
            std::vector<uint8_t> got;
            const bool read = read_back(*r.dev, t, x.L, got);
            CHECK_MSG(read, what);
            const long diff = read ? first_diff(got, x.lin) : 0;
            CHECK_MSG(diff < 0, (std::string(what) + ": first differing byte " + std::to_string(diff)).c_str());
        };
        // 1. bound, prepared in the background, used as prepared
        Tex a;
        CHECK(make_tex(a, b));
        fill_random(a.lin, 11);
        tile_into_storage(a);
        const tp::Stats s0 = tp::stats();
        gpu::texture_bound(a.t.get());
        tp::wait_idle_for_test();
        upload_and_compare(a, "bound, prepared in the background");
        const tp::Stats s1 = tp::stats();
        CHECK_EQ(s1.hits - s0.hits, 1ull);
        // 2. the storage changes after the job without any notification: the content hash catches it
        Tex c;
        CHECK(make_tex(c, b));
        fill_random(c.lin, 12);
        tile_into_storage(c);
        gpu::texture_bound(c.t.get());
        tp::wait_idle_for_test();
        fill_random(c.lin, 13);
        tile_into_storage(c);
        upload_and_compare(c, "storage changed after the job, no notification");
        const tp::Stats s2 = tp::stats();
        CHECK_EQ(s2.hits - s1.hits, 0ull);
        CHECK(s2.stale > s1.stale);
        // 3. the CPU reports a write after the job: the generation catches it
        Tex d;
        CHECK(make_tex(d, b));
        fill_random(d.lin, 14);
        tile_into_storage(d);
        gpu::texture_bound(d.t.get());
        tp::wait_idle_for_test();
        fill_random(d.lin, 15);
        tile_into_storage(d);
        gpu::mark_texture_cpu_dirty(d.t.get());
        upload_and_compare(d, "write reported after the job");
        const tp::Stats s3 = tp::stats();
        CHECK_EQ(s3.hits - s2.hits, 0ull);
        // 4. a rewrite after the first upload is prepared in the background again once the texture is bound
        fill_random(a.lin, 16);
        tile_into_storage(a);
        gpu::mark_texture_cpu_dirty(a.t.get());
        gpu::texture_bound(a.t.get());
        tp::wait_idle_for_test();
        upload_and_compare(a, "rewritten, bound again");
        const tp::Stats s4 = tp::stats();
        CHECK_EQ(s4.hits - s3.hits, 1ull);
        // 5. many textures at once, each used exactly as the storage holds it
        std::vector<Tex> many(24);
        for (size_t i = 0; i < many.size(); ++i) {
            CHECK(make_tex(many[i], b));
            fill_random(many[i].lin, 100 + static_cast<uint32_t>(i));
            tile_into_storage(many[i]);
            gpu::texture_bound(many[i].t.get());
        }
        for (size_t i = 0; i < many.size(); ++i) upload_and_compare(many[i], "burst of 24 textures");
        // 6. a big texture comes with an upload buffer that the job already filled
        Tex big;
        CHECK(make_tex(big, info(NVN_TEXTURE_TARGET_2D, 1024, 1024, 1, 5, NVN_FORMAT_BPTC_UNORM)));
        fill_random(big.lin, 200);
        tile_into_storage(big);
        const tp::Stats s6 = tp::stats();
        gpu::texture_bound(big.t.get());
        tp::wait_idle_for_test();
        upload_and_compare(big, "big texture, upload buffer filled by the job");
        CHECK_EQ(tp::stats().hits - s6.hits, 1ull);
    }
    teardown(r);
}

// A background job may create the image of a sampled-only block-compressed texture on its worker thread; the render thread
// adopts it, the rollback switch keeps the image on the render thread, and an unused image is destroyed with its entry.
NXTEST(texprep_async_image_create_adopt_and_rollback) {
    Rig r;
    if (!bring_up(r)) {
        CHECK(false);
        return;
    }
    if (!r.dev->features().bc) {
        nxtest::skip("textureCompressionBC is not available on this GPU");
        teardown(r);
        return;
    }
    namespace tp = nxrt::nvn::be::texprep;
    if (!tp::enabled()) {
        nxtest::skip("background texture preparation is off");
        teardown(r);
        return;
    }
    config_set("nvn", "async_vk_image", "1");
    const TextureBuilderInfo b = info(NVN_TEXTURE_TARGET_2D, 256, 256, 1, 5, NVN_FORMAT_BPTC_UNORM);
    auto upload_and_compare = [&](Tex& x, const char* what) {
        Texture* t = x.t.get();
        gpu::run_frame_sync([&](Frame& f) { gpu::tex_ensure_current(t, f); });
        std::vector<uint8_t> got;
        const bool read = read_back(*r.dev, t, x.L, got);
        CHECK_MSG(read, what);
        const long diff = read ? first_diff(got, x.lin) : 0;
        CHECK_MSG(diff < 0, (std::string(what) + ": first differing byte " + std::to_string(diff)).c_str());
    };
    // 1. The worker creates the image and the render thread adopts it.
    const uint64_t c0 = gpu::async_images_created(), t0 = gpu::async_images_taken();
    Tex a;
    CHECK(make_tex(a, b));
    fill_random(a.lin, 41);
    tile_into_storage(a);
    gpu::texture_bound(a.t.get());
    tp::wait_idle_for_test();
    CHECK_EQ(gpu::async_images_created() - c0, 1ull);
    upload_and_compare(a, "worker image adopted and uploaded");
    CHECK_EQ(gpu::async_images_taken() - t0, 1ull);
    // 2. The rollback switch keeps the image on the render thread.
    config_set("nvn", "async_vk_image", "0");
    const uint64_t c1 = gpu::async_images_created(), t1 = gpu::async_images_taken();
    Tex btex;
    CHECK(make_tex(btex, b));
    fill_random(btex.lin, 42);
    tile_into_storage(btex);
    gpu::texture_bound(btex.t.get());
    tp::wait_idle_for_test();
    CHECK_EQ(gpu::async_images_created() - c1, 0ull);
    upload_and_compare(btex, "rollback creates the image on the render thread");
    CHECK_EQ(gpu::async_images_taken() - t1, 0ull);
    config_set("nvn", "async_vk_image", "1");
    // 3. Only sampled-only block-compressed textures qualify.
    Tex probe;
    CHECK(make_tex(probe, b));
    gfx::Image bad;
    CHECK(!gpu::async_image_create(probe.t.get(), VK_FORMAT_R8G8B8A8_UNORM, &bad));
    CHECK(!bad);
    probe.t->is_display = true;
    CHECK(!gpu::async_image_create(probe.t.get(), VK_FORMAT_BC7_UNORM_BLOCK, &bad));
    CHECK(!bad);
    probe.t->is_display = false;
    // 4. An image that is never adopted is destroyed when its prepared entry is consumed.
    const uint64_t alloc_before = r.dev->memory_stats().allocations;
    const uint64_t c2 = gpu::async_images_created();
    Tex unused;
    CHECK(make_tex(unused, b));
    fill_random(unused.lin, 43);
    tile_into_storage(unused);
    gpu::texture_bound(unused.t.get());
    tp::wait_idle_for_test();
    CHECK_EQ(gpu::async_images_created() - c2, 1ull);
    CHECK(r.dev->memory_stats().allocations > alloc_before);
    nxrt::nvn::be::PreparedTexture discarded;
    CHECK(tp::take(unused.t.get(), discarded));
    CHECK_EQ(r.dev->memory_stats().allocations, alloc_before);
    teardown(r);
}

// Command-list texture binding notes only CPU-dirty textures to background preparation. A clean bound texture must not
// receive a prep notification (no kWanted flag), while a dirty one still does.
NXTEST(texprep_note_bound_skips_clean_textures) {
    Rig r;
    if (!bring_up(r)) {
        CHECK(false);
        return;
    }
    namespace tp = nxrt::nvn::be::texprep;
    if (!tp::enabled()) {
        teardown(r);
        nxtest::skip("background texture preparation is off");
        return;
    }
    be::TexturePool pool;
    pool.count = 2;
    pool.entries.resize(2);
    Ref<Texture> clean(new Texture()), dirty(new Texture());
    clean->cpu_dirty.store(false);
    dirty->cpu_dirty.store(true);
    clean->prep_flags.store(0);
    dirty->prep_flags.store(0);
    pool.entries[0].used = true;
    pool.entries[0].tex = Ref<Texture>::share(clean.get());
    pool.entries[1].used = true;
    pool.entries[1].tex = Ref<Texture>::share(dirty.get());
    const uint64_t handles[2] = {be::make_texture_handle(0, 0), be::make_texture_handle(1, 0)};
    be::textures_note_bound(&pool, handles, 2);
    CHECK_EQ(clean->prep_flags.load() & 4u, 0u);
    CHECK((dirty->prep_flags.load() & 4u) != 0u);
    be::textures_note_bound(&pool, handles, 2);
    CHECK_EQ(clean->prep_flags.load() & 4u, 0u);
    tp::wait_idle_for_test();
    teardown(r);
}

// ---- sparse texture helpers used by the background preparation (nvn_texture_registry.cpp) ----------------------------------------------
// gather copies the mapped tiles (unmapped bytes are zero), direct hands out a pointer when the range is one piece of one physical pool, and
// the hash follows both the bytes and where they sit.
NXTEST(sparse_texture_segments) {
    using nxrt::nvn::be::MemoryPool;
    using nxrt::nvn::be::texture_gather_virtual;
    using nxrt::nvn::be::texture_hash_virtual;
    using nxrt::nvn::be::texture_virtual_direct;
    std::vector<uint8_t> phys_a(1 << 20), phys_b(1 << 20);
    fill_random(phys_a, 21);
    fill_random(phys_b, 22);
    Ref<MemoryPool> pa(new MemoryPool()), pb(new MemoryPool()), vp(new MemoryPool());
    pa->base = phys_a.data();
    pa->size = phys_a.size();
    pb->base = phys_b.data();
    pb->size = phys_b.size();
    vp->is_virtual = true;
    vp->size = 8u << 20;
    Texture t;
    t.vpool = vp;
    t.voffset = 256 * 1024;
    t.storage_size = 512 * 1024;
    auto map = [&](uint64_t voff, uint64_t size, Ref<MemoryPool> phys, int64_t poff) {
        MemoryPool::VirtualMap m;
        m.voff = voff;
        m.size = size;
        m.phys = phys;
        m.poff = poff;
        vp->vmaps.push_back(m);
    };
    std::vector<uint8_t> got;
    Ref<MemoryPool> keep;
    uint64_t h0 = 0, h1 = 0, h2 = 0;
    // nothing mapped: all zeros, no direct pointer
    CHECK(texture_gather_virtual(t, got));
    CHECK_EQ(got.size(), static_cast<size_t>(512 * 1024));
    CHECK(std::all_of(got.begin(), got.end(), [](uint8_t b) { return b == 0; }));
    CHECK(texture_virtual_direct(t, keep) == nullptr);
    CHECK(texture_hash_virtual(t, h0));
    // the whole range from one pool: direct points into it, gather equals it
    map(0, 4u << 20, pa, 4096);
    const uint8_t* d = texture_virtual_direct(t, keep);
    CHECK(d != nullptr);
    CHECK(d == phys_a.data() + 4096 + 256 * 1024);
    CHECK(texture_gather_virtual(t, got));
    CHECK(std::memcmp(got.data(), d, got.size()) == 0);
    CHECK(texture_hash_virtual(t, h1));
    CHECK(h1 != h0);
    // a byte changes: the hash moves
    phys_a[4096 + 256 * 1024 + 1000] ^= 0x5a;
    CHECK(texture_hash_virtual(t, h2));
    CHECK(h2 != h1);
    // two pieces: no direct pointer, gather stitches them, the hash differs from the one-piece mapping
    vp->vmaps.clear();
    map(0, 256 * 1024 + 128 * 1024, pa, 0);
    map(256 * 1024 + 128 * 1024, 4u << 20, pb, 0);
    CHECK(texture_virtual_direct(t, keep) == nullptr);
    CHECK(texture_gather_virtual(t, got));
    CHECK(std::memcmp(got.data(), phys_a.data() + 256 * 1024, 128 * 1024) == 0);
    CHECK(std::memcmp(got.data() + 128 * 1024, phys_b.data(), 384 * 1024) == 0);
    uint64_t h3 = 0;
    CHECK(texture_hash_virtual(t, h3));
    CHECK(h3 != h2);
    CHECK(h3 != h1);
    // a texture that is not sparse has no virtual hash
    Texture plain;
    uint64_t hp = 0;
    CHECK(!texture_hash_virtual(plain, hp));
}

// Regression guards for #55 and #56: attachment scaling must never bloat intermediate 1080p-family targets past output
// height (e.g. 1536x864 -> 4608x2592 at 4K or 3072x1728 at 1440p) and must downscale 3840x2160 targets even at 1080p.
NXTEST(attachment_scale_xc2_targets) {
    constexpr int T2D = NVN_TEXTURE_TARGET_2D;
    auto near_f = [](float got, float want) { return std::fabs(got - want) < 1e-4f; };
    // 4K Native: scene=3.0, out=2.0, out_h=2160
    CHECK(near_f(gpu::compute_attachment_scale(1280, 720, T2D, 0, false, 1, 1, 3.0f, 2.0f, 1920, 0, true, 2160), 3.0f));
    CHECK(near_f(gpu::compute_attachment_scale(1920, 1080, T2D, 0, false, 1, 1, 3.0f, 2.0f, 1920, 0, true, 2160), 2.0f));
    CHECK(near_f(gpu::compute_attachment_scale(1536, 864, T2D, 0, false, 1, 1, 3.0f, 2.0f, 1920, 0, true, 2160), 2.0f));
    CHECK(near_f(gpu::compute_attachment_scale(960, 540, T2D, 0, false, 1, 1, 3.0f, 2.0f, 1920, 0, true, 2160), 2.0f));
    CHECK(near_f(gpu::compute_attachment_scale(3840, 2160, T2D, 0, false, 1, 1, 3.0f, 2.0f, 1920, 0, true, 2160), 1.0f));
    // 1440p Native: scene=2.0, out=4/3, out_h=1440
    const float o1440 = 4.0f / 3.0f;
    CHECK(near_f(gpu::compute_attachment_scale(1280, 720, T2D, 0, false, 1, 1, 2.0f, o1440, 1920, 0, true, 1440), 2.0f));
    CHECK(near_f(gpu::compute_attachment_scale(1536, 864, T2D, 0, false, 1, 1, 2.0f, o1440, 1920, 0, true, 1440), o1440));
    CHECK(near_f(gpu::compute_attachment_scale(960, 540, T2D, 0, false, 1, 1, 2.0f, o1440, 1920, 0, true, 1440), o1440));
    // At 1440p the 4K-side set carries the game's UI; left whole (1.0x) instead of 2/3 so the menu,
    // party plates and highlight keep their size. See attachment_scale_1440p_quality_output_set for the clamp.
    CHECK(near_f(gpu::compute_attachment_scale(3840, 2160, T2D, 0, false, 1, 1, 2.0f, o1440, 1920, 0, true, 1440), 1.0f));
    // 1080p Quality: scene=1.0, out=1.0, out_h=1080 -> 3840x2160 targets still downscale to 0.5x (1920x1080)
    CHECK(near_f(gpu::compute_attachment_scale(3840, 2160, T2D, 0, false, 1, 1, 1.0f, 1.0f, 1920, 0, true, 1080), 0.5f));
    CHECK(near_f(gpu::compute_attachment_scale(1280, 720, T2D, 0, false, 1, 1, 1.0f, 1.0f, 1920, 0, true, 1080), 1.0f));
    // 4K Ultra Performance: scene=1.0, out=2.0 -> 960x540 stays <= scene (1.0x)
    CHECK(near_f(gpu::compute_attachment_scale(960, 540, T2D, 0, false, 1, 1, 1.0f, 2.0f, 1920, 0, true, 2160), 1.0f));
    // Power-of-two LUT targets (both square 256x256 and rectangular 512x256 toon ramps, issue #115) stay at 1x.
    CHECK(near_f(gpu::compute_attachment_scale(256, 256, T2D, 0, false, 1, 1, o1440, o1440, 1920, 0, true, 1440), 1.0f));
    CHECK(near_f(gpu::compute_attachment_scale(512, 256, T2D, 0, false, 1, 1, o1440, o1440, 1920, 0, true, 1440), 1.0f));
}

// In the quality_set output-height arm, a 4K-side target that would be downscaled while the output
// is scaled up is left whole (`sc < 1 && out > 1 => sc = 1`). The 4K set carries the game's UI at 1440p; at
// 1080p (out = 1) and 2160p (sc = 1) the condition cannot fire, so both are inert.
NXTEST(attachment_scale_1440p_quality_output_set) {
    constexpr int T2D = NVN_TEXTURE_TARGET_2D;
    auto near_f = [](float got, float want) { return std::fabs(got - want) < 1e-4f; };
    const float o1440 = 4.0f / 3.0f;
    // 1440p: sc = 1440/2160 = 2/3 (< 1) and out = 4/3 (> 1) -> clamped to 1.0 (left at its own size).
    CHECK(near_f(gpu::compute_attachment_scale(3840, 2160, T2D, 0, false, 1, 1, 2.0f, o1440, 1920, 0, true, 1440), 1.0f));
    // 1080p: out = 1.0, the clamp predicate's `out > 1` is false -> the set still resolves to the output height (0.5x).
    CHECK(near_f(gpu::compute_attachment_scale(3840, 2160, T2D, 0, false, 1, 1, 1.0f, 1.0f, 1920, 0, true, 1080), 0.5f));
    // 2160p: sc = 2160/2160 = 1.0, `sc < 1` is false -> unchanged (1.0x).
    CHECK(near_f(gpu::compute_attachment_scale(3840, 2160, T2D, 0, false, 1, 1, 3.0f, 2.0f, 1920, 0, true, 2160), 1.0f));
    // Not locked by [upscale] render_quality: the else arm already leaves the 4K set whole at 1440p, the clamp does not apply.
    CHECK(near_f(gpu::compute_attachment_scale(3840, 2160, T2D, 0, false, 1, 1, o1440, o1440, 1920, 0, false, 0), 1.0f));
    // A target at exactly the 1440p output height (2560x1440) enters this arm (h > 1080) and resolves to 1.0x.
    CHECK(near_f(gpu::compute_attachment_scale(2560, 1440, T2D, 0, false, 1, 1, o1440, o1440, 1920, 0, true, 1440), 1.0f));
}


// A fixed scene of the exact size stays at 1x even when the plain rules would scale it; the upscaler's output of the same size does
// not; a non-matching scene still scales; and the present/window target is raised to cover the guest base when presentation crops.
NXTEST(attachment_scale_role_classification) {
    constexpr int T2D = NVN_TEXTURE_TARGET_2D;
    auto near_f = [](float got, float want) { return std::fabs(got - want) < 1e-4f; };
    const int FIXW = 1920, FIXH = 1080;
    // At 4K the plain rules scale a 1920x1080 target to the output (2x); a fixed scene of that size must stay 1x.
    CHECK(near_f(gpu::compute_attachment_scale(1920, 1080, T2D, 0, false, 1, 1, 1.0f, 2.0f, 1920, 0, true, 2160), 2.0f));
    CHECK(near_f(gpu::compute_attachment_scale_roles(1920, 1080, T2D, 0, false, 1, 1, 1.0f, 2.0f, 1920, 0, true, 2160,
                                                     FIXW, FIXH, /*recon*/ false, /*display*/ false, 0, 0, false), 1.0f));
    // The upscaler's output is never a scene target: same size, still 2x.
    CHECK(near_f(gpu::compute_attachment_scale_roles(1920, 1080, T2D, 0, false, 1, 1, 1.0f, 2.0f, 1920, 0, true, 2160,
                                                     FIXW, FIXH, /*recon*/ true, /*display*/ false, 0, 0, false), 2.0f));
    // A fixed scene only exempts its exact size: a 3840x2160 post target at a 1080p lock still shrinks to 0.5x.
    CHECK(near_f(gpu::compute_attachment_scale_roles(3840, 2160, T2D, 0, false, 1, 1, 1.0f, 1.0f, 1920, 0, true, 1080,
                                                     FIXW, FIXH, false, false, 0, 0, false), 0.5f));
    // Present/window target below the guest base is raised to cover the crop (0.5 -> 1.0), but only when the crop is on and it is display.
    CHECK(near_f(gpu::compute_attachment_scale_roles(960, 540, T2D, 0, false, 1, 1, 0.5f, 0.5f, 1920, 0, false, 0,
                                                     0, 0, false, /*display*/ true, 1920, 1080, /*crop*/ true), 1.0f));
    CHECK(near_f(gpu::compute_attachment_scale_roles(960, 540, T2D, 0, false, 1, 1, 0.5f, 0.5f, 1920, 0, false, 0,
                                                     0, 0, false, true, 1920, 1080, /*crop*/ false), 0.5f));
    CHECK(near_f(gpu::compute_attachment_scale_roles(960, 540, T2D, 0, false, 1, 1, 0.5f, 0.5f, 1920, 0, false, 0,
                                                     0, 0, false, /*display*/ false, 1920, 1080, true), 0.5f));
    // A window texture larger than the base is left alone (never scaled above 1x by the crop).
    CHECK(near_f(gpu::compute_attachment_scale_roles(1920, 1080, T2D, 0, false, 1, 1, 1.0f, 1.0f, 1920, 0, false, 0,
                                                     0, 0, false, true, 1280, 720, true), 1.0f));
}

// A verified fixed-scene title (XC3) may opt in to host rendering its 1920x1080 scene and its half/quarter targets at another
// size, larger or smaller. The stock path (host = 1) stays exactly as before; the opt-in scales those targets uniformly,
// leaves reconstruction output, display/UI and unrelated targets on their own rules, draws tall display targets at the output
// height, and still raises a cropped display target to cover the guest base. Other titles publish no fixed scene and are unchanged.
NXTEST(attachment_scale_fixed_scene_host_scale) {
    constexpr int T2D = NVN_TEXTURE_TARGET_2D;
    auto near_f = [](float got, float want) { return std::fabs(got - want) < 1e-4f; };
    CHECK(near_f(nxrt::fixed_scene_host_scale(1440, 1.0, 1080), 4.0f / 3.0f));
    CHECK(near_f(nxrt::fixed_scene_host_scale(2160, 1.0, 1080), 2.0f));
    CHECK(near_f(nxrt::fixed_scene_host_scale(1080, 1.0, 1080), 1.0f));
    CHECK(near_f(nxrt::fixed_scene_host_scale(1440, 0.5, 720), 1.0f));   // built at the size asked for
    CHECK(near_f(nxrt::fixed_scene_host_scale(1440, 0.5, 1080), 2.0f / 3.0f));   // live switch down from a 1080-line scene
    CHECK(near_f(nxrt::fixed_scene_host_scale(1440, 1.0 / 3.0, 1080), 4.0f / 9.0f));
    CHECK(near_f(nxrt::fixed_scene_host_scale(720, 1.0 / 3.0, 1080), 0.25f));    // lower bound
    CHECK(near_f(nxrt::fixed_scene_host_scale_for(false, 1440, 0.5, 1080), 1.0f));
    CHECK(near_f(nxrt::fixed_scene_host_scale(0, 1.0, 1080), 1.0f));
    CHECK(near_f(nxrt::fixed_scene_host_scale(1440, 0.0, 1080), 1.0f));
    CHECK(near_f(nxrt::fixed_scene_host_scale(1440, 1.0, 0), 1.0f));
    CHECK(near_f(nxrt::fixed_scene_host_scale(1440, std::numeric_limits<double>::quiet_NaN(), 1080), 1.0f));
    CHECK(near_f(nxrt::fixed_scene_host_scale(20000, 1.0, 1080), 4.0f));   // bounded
    // The generic attachment rule accepts a downscale too, not only the fixed-scene helper.
    CHECK(near_f(gpu::compute_attachment_scale(1920, 1080, T2D, 0, false, 1, 1, 2.0f / 3.0f, 2.0f / 3.0f, 1920, 0, false, 0),
                 2.0f / 3.0f));
    CHECK(near_f(gpu::compute_attachment_scale(960, 540, T2D, 0, false, 1, 1, 2.0f / 3.0f, 2.0f / 3.0f, 1920, 0, false, 0),
                 2.0f / 3.0f));
    auto roles = [&](int w, int h, bool recon, bool display, float host, int base_w = 0, int base_h = 0, bool crop = false,
                     float out = 4.0f / 3.0f, int qh = 1440, int fw = 1920, int fh = 1080, int flags = 0, bool compressed = false) {
        return gpu::compute_attachment_scale_roles(w, h, T2D, flags, compressed, 1, 1, 1.0f, out, 1920, 0, true, qh, fw, fh,
                                                   recon, display, base_w, base_h, crop, host);
    };
    // Disabled: the 1920x1080-capped scene and every role keep the stock result.
    CHECK(near_f(roles(1920, 1080, false, false, 1.0f), 1.0f));
    CHECK(near_f(roles(1920, 1080, false, true, 1.0f), 1.0f));
    CHECK(near_f(roles(960, 540, false, false, 1.0f), 1.0f));
    CHECK(near_f(roles(480, 270, false, false, 1.0f), 1.0f));
    CHECK(near_f(roles(3840, 2160, false, true, 1.0f), 1.0f));
    CHECK(near_f(roles(1920, 1080, true, false, 1.0f), 4.0f / 3.0f));   // reconstruction output still resolves to the output

    // 1440p native: scene and its half/quarter (including row-aligned) targets; unrelated and rejected targets stay at 1x.
    const float host1440 = 4.0f / 3.0f;
    CHECK(near_f(roles(1920, 1080, false, false, host1440), host1440));
    CHECK(near_f(roles(960, 540, false, false, host1440), host1440));
    CHECK(near_f(roles(960, 544, false, false, host1440), host1440));    // rows aligned up
    CHECK(near_f(roles(480, 270, false, false, host1440), host1440));
    CHECK(near_f(roles(480, 272, false, false, host1440), host1440));
    CHECK(near_f(roles(1280, 720, false, false, host1440), 1.0f));
    CHECK(near_f(roles(640, 360, false, false, host1440), 1.0f));        // not a half/quarter scene target
    CHECK(near_f(roles(320, 180, false, false, host1440), 1.0f));
    CHECK(near_f(roles(240, 135, false, false, host1440), 1.0f));
    CHECK(near_f(roles(960, 540, false, false, host1440, 0, 0, false, 4.0f / 3.0f, 1440, 1920, 1080, 0, true), 1.0f));
    CHECK(near_f(roles(960, 540, false, false, host1440, 0, 0, false, 4.0f / 3.0f, 1440, 1920, 1080, NVN_TEXTURE_FLAGS_LINEAR), 1.0f));
    CHECK(near_f(roles(960, 544, false, false, host1440), host1440));
    // Display/UI: an exact-size display target resolves to the output, the 4K-side window target is drawn at 1440p, and the
    // crop raise still wins when presentation needs to cover a wider/taller base.
    CHECK(near_f(roles(1920, 1080, false, true, host1440), host1440));
    CHECK(near_f(roles(3840, 2160, false, true, host1440), 2.0f / 3.0f));
    CHECK(near_f(roles(3840, 2160, false, true, host1440, 3440, 1440, true), 3440.0f / 3840.0f));
    CHECK(near_f(roles(3840, 2160, false, true, host1440, 1280, 720, true), 2.0f / 3.0f));
    CHECK(near_f(roles(960, 540, false, true, host1440, 1920, 1080, true), 1.0f));   // display never takes the scene scale

    // 4K Quality asks for a 2560x1440 rendered scene from the 1920x1080 guest scene; reconstruction and display targets
    // resolve to the 4K output rather than taking the 4/3 scene factor.
    const float host4kq = nxrt::fixed_scene_host_scale(2160, 2.0 / 3.0, 1080);
    CHECK(near_f(host4kq, 4.0f / 3.0f));
    CHECK(near_f(roles(1920, 1080, false, false, host4kq, 0, 0, false, 2.0f, 2160), host4kq));
    CHECK(near_f(roles(960, 540, false, false, host4kq, 0, 0, false, 2.0f, 2160), host4kq));
    CHECK(near_f(roles(1920, 1080, true, false, host4kq, 0, 0, false, 2.0f, 2160), 2.0f));
    CHECK(near_f(roles(1920, 1080, false, true, host4kq, 0, 0, false, 2.0f, 2160), 2.0f));
    CHECK(near_f(roles(3840, 2160, false, true, host4kq, 0, 0, false, 2.0f, 2160), 1.0f));
    // 4K native: host 2x on the scene, reconstruction and display targets (the window texture already is 4K).
    CHECK(near_f(roles(1920, 1080, false, false, 2.0f, 0, 0, false, 2.0f, 2160), 2.0f));
    CHECK(near_f(roles(960, 540, false, false, 2.0f, 0, 0, false, 2.0f, 2160), 2.0f));
    CHECK(near_f(roles(1920, 1080, true, false, 2.0f, 0, 0, false, 2.0f, 2160), 2.0f));
    CHECK(near_f(roles(1920, 1080, false, true, 2.0f, 0, 0, false, 2.0f, 2160), 2.0f));
    // Live switches down: the scene and its half/quarter targets shrink together; reconstruction output stays on the
    // output rule, display/UI is unchanged, and unrelated/guarded targets stay at 1x.
    const float host2of3 = 2.0f / 3.0f;
    CHECK(near_f(roles(1920, 1080, false, false, host2of3), host2of3));
    CHECK(near_f(roles(960, 540, false, false, host2of3), host2of3));
    CHECK(near_f(roles(960, 544, false, false, host2of3), host2of3));
    CHECK(near_f(roles(480, 270, false, false, host2of3), host2of3));
    CHECK(near_f(roles(1280, 720, false, false, host2of3), 1.0f));
    CHECK(near_f(roles(640, 360, false, false, host2of3), 1.0f));
    CHECK(near_f(roles(960, 540, false, false, host2of3, 0, 0, false, 4.0f / 3.0f, 1440, 1920, 1080, 0, true), 1.0f));
    CHECK(near_f(roles(960, 540, false, false, host2of3, 0, 0, false, 4.0f / 3.0f, 1440, 1920, 1080, NVN_TEXTURE_FLAGS_LINEAR), 1.0f));
    CHECK(near_f(roles(1920, 1080, true, false, host2of3), 4.0f / 3.0f));   // reconstruction output keeps its output scale
    CHECK(near_f(roles(1920, 1080, false, true, host2of3), 4.0f / 3.0f));   // display/UI never takes the scene factor
    CHECK(near_f(roles(3840, 2160, false, true, host2of3), 2.0f / 3.0f));
    const float host4of9 = 4.0f / 9.0f;   // 1440p at 1/3 share from a 1920x1080 guest scene
    CHECK(near_f(roles(1920, 1080, false, false, host4of9), host4of9));
    CHECK(near_f(roles(960, 540, false, false, host4of9), host4of9));
    CHECK(near_f(roles(480, 270, false, false, host4of9), host4of9));
    CHECK(near_f(roles(1920, 1080, true, false, host4of9), 4.0f / 3.0f));
    CHECK(near_f(roles(1920, 1080, false, true, host4of9), 4.0f / 3.0f));
    // The factor is bounded in the role rule as in the helper.
    CHECK(near_f(roles(1920, 1080, false, false, 0.1f), 0.25f));
    // Invalid fixed host values fall back to the stock path.
    CHECK(near_f(roles(1920, 1080, false, false, std::numeric_limits<float>::quiet_NaN()), 1.0f));
    CHECK(near_f(roles(1920, 1080, false, false, 0.0f), 1.0f));
    CHECK(near_f(roles(1920, 1080, false, false, -0.5f), 1.0f));

    // No fixed scene (XB2, XB1, XBX, or an unknown build): a host hint changes nothing.
    for (const float host : {1.0f, 0.5f, 2.0f}) {
        CHECK(near_f(roles(1280, 720, false, false, host, 0, 0, false, 4.0f / 3.0f, 1440, 0, 0), 1.0f));
        CHECK(near_f(roles(3840, 2160, false, true, host, 0, 0, false, 4.0f / 3.0f, 1440, 0, 0), 1.0f));
        CHECK(near_f(roles(960, 540, false, false, host, 0, 0, false, 4.0f / 3.0f, 1440, 0, 0), 1.0f));
    }
}

NXTEST(scale_viewport_info_for_overlay) {
    nxrt::nvn::GameViewportInfo gvi;
    gvi.render_w = 1280; gvi.render_h = 720;
    gvi.base_w = 3840; gvi.base_h = 2160;
    // 4K Native: 1280x720 * 3.0 = 3840x2160 against 3840x2160 (100%, not 33%)
    auto v4k = nxrt::nvn::scale_viewport_info(gvi, 3.0f, 2.0f, 2160);
    CHECK_EQ(v4k.render_w, 3840u);
    CHECK_EQ(v4k.render_h, 2160u);
    CHECK_EQ(v4k.base_w, 3840u);
    CHECK_EQ(v4k.base_h, 2160u);
    // 1440p Quality: the 4K base set is left whole (3840x2160) instead of downscaled to 2/3;
    // the 1280x720 overlay render target still scales by 4/3.
    auto v1440 = nxrt::nvn::scale_viewport_info(gvi, 4.0f / 3.0f, 4.0f / 3.0f, 1440);
    CHECK_EQ(v1440.render_w, 1707u);
    CHECK_EQ(v1440.render_h, 960u);
    CHECK_EQ(v1440.base_w, 3840u);
    CHECK_EQ(v1440.base_h, 2160u);
    // Console mode (no scaling): unchanged
    auto vcon = nxrt::nvn::scale_viewport_info(gvi, 1.0f, 1.0f, 0);
    CHECK_EQ(vcon.render_w, 1280u);
    CHECK_EQ(vcon.base_w, 3840u);
}

// Regression guard for #53: HUD-less copy format must track present's UNORM (SDR) vs sRGB (HDR) view selection.
NXTEST(hudless_copy_format_matches_hdr_and_sdr) {
    CHECK_EQ(gpu::hudless_copy_format(VK_FORMAT_R8G8B8A8_UNORM, false), VK_FORMAT_R8G8B8A8_UNORM);
    CHECK_EQ(gpu::hudless_copy_format(VK_FORMAT_R8G8B8A8_SRGB, false), VK_FORMAT_R8G8B8A8_UNORM);
    CHECK_EQ(gpu::hudless_copy_format(VK_FORMAT_B8G8R8A8_SRGB, false), VK_FORMAT_B8G8R8A8_UNORM);
    CHECK_EQ(gpu::hudless_copy_format(VK_FORMAT_R8G8B8A8_UNORM, true), VK_FORMAT_R8G8B8A8_SRGB);
    CHECK_EQ(gpu::hudless_copy_format(VK_FORMAT_B8G8R8A8_UNORM, true), VK_FORMAT_B8G8R8A8_SRGB);
    CHECK_EQ(gpu::hudless_copy_format(VK_FORMAT_R16G16B16A16_SFLOAT, true), VK_FORMAT_R16G16B16A16_SFLOAT);
}

// Who gets the copy of the window texture before the UI: HDR every frame, frame generation after its DLSS evaluation.
NXTEST(hudless_copy_rules) {
    Rig r;
    if (!bring_up(r)) {
        CHECK(false);
        return;
    }
    {
        Tex x, bad;
        CHECK(make_tex(x, info(NVN_TEXTURE_TARGET_2D, 64, 32, 1, 1, NVN_FORMAT_RGBA8, NVN_TEXTURE_FLAGS_DISPLAY)));
        CHECK(make_tex(bad, info(NVN_TEXTURE_TARGET_2D, 64, 32, 1, 1, NVN_FORMAT_RGBA8, NVN_TEXTURE_FLAGS_DISPLAY)));   // no GPU image
        Texture* t = x.t.get();
        Tex other;
        CHECK(make_tex(other, info(NVN_TEXTURE_TARGET_2D, 64, 32, 1, 1, NVN_FORMAT_RGBA8)));
        nxrt::nvn::be::Window w;
        w.textures.push_back(x.t);
        w.textures.push_back(bad.t);
        gpu::run_frame_sync([&](Frame& f) {
            gpu::tex_ensure_current(t, f);
            gpu::tex_transition(t, f, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
            gpu::hudless_end_present(&w, false);   // learns the window's textures

            // nobody asks: no copy
            CHECK(!gpu::hudless_candidate(t, true));
            // HDR asks every frame: the first blended draw into a window texture is copied, once
            gpu::hudless_want_every_frame(true);
            CHECK(!gpu::hudless_candidate(t, false));
            CHECK(!gpu::hudless_candidate(other.t.get(), true));
            CHECK(gpu::hudless_candidate(t, true));
            const uint64_t n0 = gpu::hudless_capture_count();
            gpu::hudless_capture(f, t);
            CHECK_EQ(gpu::hudless_capture_count(), n0 + 1);
            CHECK(!gpu::hudless_candidate(t, true));
            // frame generation's first ask drops that copy: its own comes from the next blended draw; a second ask keeps it
            gpu::hudless_want_this_frame();
            CHECK(gpu::hudless_candidate(t, true));
            gpu::hudless_capture(f, t);
            CHECK_EQ(gpu::hudless_capture_count(), n0 + 2);
            gpu::hudless_want_this_frame();
            CHECK(!gpu::hudless_candidate(t, true));
            CHECK(gpu::hudless_view(t, f, false) != VK_NULL_HANDLE);
            CHECK(gpu::hudless_view(other.t.get(), f, false) == VK_NULL_HANDLE);
            gpu::hudless_end_present(&w, false);

            // with frame generation's ask alone (HDR off), a frame gets a copy only after the ask
            gpu::hudless_want_every_frame(false);
            CHECK(!gpu::hudless_candidate(t, true));
            gpu::hudless_want_this_frame();
            CHECK(gpu::hudless_candidate(t, true));
            gpu::hudless_end_present(&w, false);

            // a failed copy blocks the rest of the frame, and the next ask tries again
            gpu::hudless_want_every_frame(true);
            CHECK(gpu::hudless_candidate(bad.t.get(), true));
            gpu::hudless_capture(f, bad.t.get());
            CHECK(gpu::hudless_failed_this_frame());
            CHECK(!gpu::hudless_candidate(t, true));
            gpu::hudless_want_this_frame();
            CHECK(!gpu::hudless_failed_this_frame());
            CHECK(gpu::hudless_candidate(t, true));
            gpu::hudless_end_present(&w, false);
            CHECK(!gpu::hudless_failed_this_frame());
            gpu::hudless_want_every_frame(false);
        });
        gpu::finish();
        gpu::run_on_render_thread([] { gpu::hudless_shutdown(); });
    }
    teardown(r);
}

// The live render-quality state over a fixed scene switches the rendered extent both ways, including 1440p at 1/3 share,
// and publishes one coherent snapshot for the overlay. Bypass and live quality clear each other's flags.
NXTEST(render_quality_live_switches_fixed_scene_up_and_down) {
    FixedSceneQualityFixture fx("[am]\nresolution = 2560x1440\n[upscale]\nrender_quality = native\n", 1920, 1080, true);
    CHECK(nxrt::nvn::render_quality_live_supported());
    int w = 0, h = 0;
    CHECK(nxrt::nvn::rendered_scene_size(&w, &h));
    CHECK_EQ(w, 2560);
    CHECK_EQ(h, 1440);
    uint64_t epoch = nxrt::nvn::render_quality_applied_epoch();
    auto live = [&](const char* key, int want_w, int want_h) {
        CHECK(nxrt::nvn::set_render_quality_live(0, key));
        gpu::apply_pending_render_quality();
        ++epoch;
        CHECK_EQ(nxrt::nvn::render_quality_applied_epoch(), epoch);
        CHECK(nxrt::nvn::rendered_scene_size(&w, &h));
        CHECK_EQ(w, want_w);
        CHECK_EQ(h, want_h);
        CHECK(std::fabs(gpu::render_scale_live() - 1.0f) < 1e-4f);   // the fixed guest scene keeps its 1x NVN scene scale
        CHECK(std::fabs(gpu::output_scale_live() - 4.0f / 3.0f) < 1e-4f);
    };
    live("performance", 1280, 720);
    live("ultra_performance", 853, 480);   // 1440p * 1/3 from the 1920x1080 guest scene
    live("quality", 1707, 960);            // 1920 * 8/9, 1080 * 8/9
    live("native", 2560, 1440);

    // Bypass keeps the fixed guest scene at 1x; the next live preset returns to the scaled path.
    CHECK(nxrt::nvn::set_render_quality_bypass_live());
    gpu::apply_pending_render_quality();
    ++epoch;
    CHECK_EQ(nxrt::nvn::render_quality_applied_epoch(), epoch);
    CHECK(gpu::render_quality_bypass_live());
    CHECK_EQ(gpu::quality_output_height_live(), 0u);
    CHECK(nxrt::nvn::rendered_scene_size(&w, &h));
    CHECK_EQ(w, 1920);
    CHECK_EQ(h, 1080);
    live("performance", 1280, 720);
    CHECK(!gpu::render_quality_bypass_live());
    CHECK_EQ(gpu::quality_output_height_live(), 1440u);

    // The overlay reads the same coherent extent instead of the start-up viewport size.
    nxrt::nvn::GameViewportInfo gvi;
    gvi.render_w = 1920;
    gvi.render_h = 1080;
    gvi.base_w = 2560;
    gvi.base_h = 1440;
    const nxrt::nvn::SceneDisplayExtent shown = nxrt::nvn::display_scene_extent(gvi, 2560, 1440);
    CHECK_EQ(shown.width, 1280u);
    CHECK_EQ(shown.height, 720u);
}

// The fixed-scene live downscale is gated by the verified host opt-in. Off keeps the guest size at 1x, and a title without
// a fixed scene reports no rendered fixed extent and keeps the shared live scaling path.
NXTEST(render_quality_live_fixed_scene_gate_and_other_titles) {
    int w = 0, h = 0;
    {
        FixedSceneQualityFixture fx("[am]\nresolution = 2560x1440\n[upscale]\nrender_quality = native\n", 1920, 1080, false);
        CHECK(nxrt::nvn::render_quality_live_supported());
        CHECK(nxrt::nvn::rendered_scene_size(&w, &h));
        CHECK_EQ(w, 1920);
        CHECK_EQ(h, 1080);
        CHECK(nxrt::nvn::set_render_quality_live(0, "performance"));
        gpu::apply_pending_render_quality();
        CHECK(nxrt::nvn::rendered_scene_size(&w, &h));
        CHECK_EQ(w, 1920);   // opt-in off: the guest scene is not host-resized
        CHECK_EQ(h, 1080);
        nxrt::nvn::GameViewportInfo gvi;
        gvi.render_w = 1920;
        gvi.render_h = 1080;
        gvi.base_w = 2560;
        gvi.base_h = 1440;
        CHECK_EQ(nxrt::nvn::display_scene_extent(gvi, 2560, 1440).width, 1920u);
    }
    {
        FixedSceneQualityFixture fx("[am]\nresolution = 2560x1440\n[upscale]\nrender_quality = native\n", 1920, 1080, true, false);
        CHECK(nxrt::nvn::render_quality_live_supported());
        CHECK(!nxrt::nvn::rendered_scene_size(&w, &h));
        CHECK(nxrt::nvn::set_render_quality_live(0, "performance"));
        gpu::apply_pending_render_quality();
        CHECK(!nxrt::nvn::rendered_scene_size(&w, &h));
        nxrt::nvn::GameViewportInfo gvi;
        gvi.render_w = 1280;
        gvi.render_h = 720;
        gvi.base_w = 3840;
        gvi.base_h = 2160;
        const nxrt::nvn::SceneDisplayExtent shown = nxrt::nvn::display_scene_extent(gvi, 800, 450);
        CHECK_EQ(shown.width, 1280u);
        CHECK_EQ(shown.height, 720u);
    }
    {
        // Without a viewport render size the overlay falls back to the base/game extent.
        nxrt::nvn::GameViewportInfo gvi;
        gvi.base_w = 1920;
        gvi.base_h = 1080;
        const nxrt::nvn::SceneDisplayExtent shown = nxrt::nvn::display_scene_extent(gvi, 800, 450);
        CHECK_EQ(shown.width, 1920u);
        CHECK_EQ(shown.height, 1080u);
    }
}

// Pending requests are last-wins, can be cancelled without disturbing the active state, and teardown/reset clears both
// the queue and the active snapshot so re-initialization reads the configuration again.
NXTEST(render_quality_live_pending_cancel_reset_and_reinit) {
    FixedSceneQualityFixture fx("[am]\nresolution = 2560x1440\n[upscale]\nrender_quality = native\n", 1920, 1080, true);
    CHECK(nxrt::nvn::render_quality_live_supported());
    int w = 0, h = 0;
    CHECK(nxrt::nvn::rendered_scene_size(&w, &h));
    CHECK_EQ(w, 2560);
    CHECK_EQ(h, 1440);
    CHECK_EQ(nxrt::nvn::render_quality_applied_epoch(), 0u);

    // Two requests before the frame boundary: the last one applies exactly once.
    CHECK(nxrt::nvn::set_render_quality_live(0, "performance"));
    CHECK(nxrt::nvn::set_render_quality_live(0, "quality"));
    CHECK_EQ(nxrt::nvn::render_quality_applied_epoch(), 0u);
    gpu::apply_pending_render_quality();
    CHECK_EQ(nxrt::nvn::render_quality_applied_epoch(), 1u);
    CHECK(nxrt::nvn::rendered_scene_size(&w, &h));
    CHECK_EQ(w, 1707);
    CHECK_EQ(h, 960);

    // Cancelling the queued request keeps the active extent and epoch.
    CHECK(nxrt::nvn::set_render_quality_live(0, "performance"));
    nxrt::nvn::cancel_render_quality_live();
    gpu::apply_pending_render_quality();
    CHECK_EQ(nxrt::nvn::render_quality_applied_epoch(), 1u);
    CHECK(nxrt::nvn::rendered_scene_size(&w, &h));
    CHECK_EQ(w, 1707);
    CHECK_EQ(h, 960);

    // A new request after cancellation still applies.
    CHECK(nxrt::nvn::set_render_quality_live(0, "performance"));
    gpu::apply_pending_render_quality();
    CHECK_EQ(nxrt::nvn::render_quality_applied_epoch(), 2u);
    CHECK(nxrt::nvn::rendered_scene_size(&w, &h));
    CHECK_EQ(w, 1280);
    CHECK_EQ(h, 720);

    // Reset cancels a queued request, clears the active snapshot and resets the epoch.
    CHECK(nxrt::nvn::set_render_quality_live(0, "ultra_performance"));
    nxrt::nvn::reset_render_quality_live();
    gpu::apply_pending_render_quality();
    CHECK_EQ(nxrt::nvn::render_quality_applied_epoch(), 0u);
    CHECK(!nxrt::nvn::rendered_scene_size(&w, &h));

    // Re-initialization reads the current configuration and starts with a fresh live state.
    nxrt::config_load_string("[am]\nresolution = 2560x1440\n[upscale]\nrender_quality = quality\n");
    CHECK(nxrt::nvn::render_quality_live_supported());
    CHECK(nxrt::nvn::rendered_scene_size(&w, &h));
    CHECK_EQ(w, 1707);
    CHECK_EQ(h, 960);
    CHECK_EQ(nxrt::nvn::render_quality_applied_epoch(), 0u);
    CHECK(nxrt::nvn::set_render_quality_live(0, "native"));
    gpu::apply_pending_render_quality();
    CHECK_EQ(nxrt::nvn::render_quality_applied_epoch(), 1u);
    CHECK(nxrt::nvn::rendered_scene_size(&w, &h));
    CHECK_EQ(w, 2560);
    CHECK_EQ(h, 1440);
}

// The derived fixed-scene fallback (used for scene-target exemption when a fixed title published no dimensions) is not
// reported as the HUD/rendered fixed extent; overlay readout falls back to the viewport values.
NXTEST(render_quality_live_unpublished_fixed_scene_keeps_fallback_without_readout) {
    FixedSceneQualityFixture fx("[am]\nresolution = 2560x1440\n[upscale]\nrender_quality = native\n", 0, 0, true);
    CHECK(nxrt::nvn::render_quality_live_supported());
    int w = 0, h = 0;
    CHECK(!nxrt::nvn::rendered_scene_size(&w, &h));
    CHECK(std::fabs(gpu::render_scale_live() - 1.0f) < 1e-4f);
    CHECK(std::fabs(gpu::output_scale_live() - 4.0f / 3.0f) < 1e-4f);
    CHECK_EQ(gpu::quality_output_height_live(), 1440u);
    CHECK(nxrt::nvn::set_render_quality_live(0, "performance"));
    gpu::apply_pending_render_quality();
    CHECK(!nxrt::nvn::rendered_scene_size(&w, &h));
    nxrt::nvn::GameViewportInfo gvi;
    gvi.render_w = 1920;
    gvi.render_h = 1080;
    gvi.base_w = 2560;
    gvi.base_h = 1440;
    const nxrt::nvn::SceneDisplayExtent shown = nxrt::nvn::display_scene_extent(gvi, 2560, 1440);
    CHECK_EQ(shown.width, 1920u);
    CHECK_EQ(shown.height, 1080u);
}

// Non-1920 start-up scenes keep exact full, half and quarter fixed-scene families in both up and down live hosts.
NXTEST(attachment_scale_non_1920_fixed_scene_families) {
    constexpr int T2D = NVN_TEXTURE_TARGET_2D;
    auto near_f = [](float got, float want) { return std::fabs(got - want) < 1e-4f; };
    auto roles = [&](int w, int h, float host, int fw, int fh) {
        return gpu::compute_attachment_scale_roles(w, h, T2D, 0, false, 1, 1, 1.0f, 4.0f / 3.0f, 1920, 0, true, 1440,
                                                   fw, fh, false, false, 0, 0, false, host);
    };
    const float up1708 = 1.5f;   // 1440p native from the 1708x960 Quality start-up scene
    CHECK(near_f(roles(1708, 960, up1708, 1708, 960), up1708));
    CHECK(near_f(roles(854, 480, up1708, 1708, 960), up1708));
    CHECK(near_f(roles(427, 240, up1708, 1708, 960), up1708));
    const float down1708 = 0.75f;   // 1440p Performance from the 1708x960 Quality start-up scene
    CHECK(near_f(roles(1708, 960, down1708, 1708, 960), down1708));
    CHECK(near_f(roles(854, 480, down1708, 1708, 960), down1708));
    CHECK(near_f(roles(427, 240, down1708, 1708, 960), down1708));
    CHECK(near_f(roles(856, 480, up1708, 1708, 960), 1.0f));   // guessed aligned widths are not matched

    const float up1484 = 1440.0f / 836.0f;
    CHECK(near_f(roles(1484, 836, up1484, 1484, 836), up1484));
    CHECK(near_f(roles(742, 418, up1484, 1484, 836), up1484));
    CHECK(near_f(roles(371, 209, up1484, 1484, 836), up1484));
    const float down1484 = 720.0f / 836.0f;
    CHECK(near_f(roles(1484, 836, down1484, 1484, 836), down1484));
    CHECK(near_f(roles(742, 418, down1484, 1484, 836), down1484));
    CHECK(near_f(roles(371, 209, down1484, 1484, 836), down1484));
    CHECK(near_f(roles(744, 418, up1484, 1484, 836), 1.0f));   // guessed aligned widths are not matched
}

NXTEST(render_quality_live_non_1920_starter_extents) {
    {
        FixedSceneQualityFixture fx("[am]\nresolution = 2560x1440\n[upscale]\nrender_quality = quality\n", 1708, 960, true);
        CHECK(nxrt::nvn::render_quality_live_supported());
        int w = 0, h = 0;
        CHECK(nxrt::nvn::rendered_scene_size(&w, &h));
        CHECK_EQ(w, 1708);
        CHECK_EQ(h, 960);
        CHECK(nxrt::nvn::set_render_quality_live(0, "native"));
        gpu::apply_pending_render_quality();
        CHECK(nxrt::nvn::rendered_scene_size(&w, &h));
        CHECK_EQ(w, 2562);
        CHECK_EQ(h, 1440);
        CHECK(nxrt::nvn::set_render_quality_live(0, "performance"));
        gpu::apply_pending_render_quality();
        CHECK(nxrt::nvn::rendered_scene_size(&w, &h));
        CHECK_EQ(w, 1281);
        CHECK_EQ(h, 720);
        CHECK(nxrt::nvn::set_render_quality_live(0, "quality"));
        gpu::apply_pending_render_quality();
        CHECK(nxrt::nvn::rendered_scene_size(&w, &h));
        CHECK_EQ(w, 1708);
        CHECK_EQ(h, 960);
    }
    {
        FixedSceneQualityFixture fx("[am]\nresolution = 2560x1440\n[upscale]\nrender_quality = balanced\n", 1484, 836, true);
        CHECK(nxrt::nvn::render_quality_live_supported());
        int w = 0, h = 0;
        CHECK(nxrt::nvn::rendered_scene_size(&w, &h));
        CHECK_EQ(w, 1484);
        CHECK_EQ(h, 836);
        CHECK(nxrt::nvn::set_render_quality_live(0, "native"));
        gpu::apply_pending_render_quality();
        CHECK(nxrt::nvn::rendered_scene_size(&w, &h));
        CHECK_EQ(w, 2556);
        CHECK_EQ(h, 1440);
        CHECK(nxrt::nvn::set_render_quality_live(0, "performance"));
        gpu::apply_pending_render_quality();
        CHECK(nxrt::nvn::rendered_scene_size(&w, &h));
        CHECK_EQ(w, 1278);
        CHECK_EQ(h, 720);
        CHECK(nxrt::nvn::set_render_quality_live(0, "balanced"));
        gpu::apply_pending_render_quality();
        CHECK(nxrt::nvn::rendered_scene_size(&w, &h));
        CHECK_EQ(w, 1484);
        CHECK_EQ(h, 836);
    }
}

// Synthetic GPU validation for the fixed-scene host opt-in: the scene, half and quarter targets get host-scaled VkImages,
// unrelated, CPU-readable and display targets keep their guest size, live preset changes remake the existing scene image up
// and down through the public render-quality calls, and shutdown resets the live state before a fresh back end reads another
// configuration.
NXTEST(fixed_scene_host_scale_gpu_extents_and_rescale) {
    auto near_f = [](float got, float want) { return std::fabs(got - want) < 1e-4f; };
    {
        Rig r;
        if (!bring_up(r)) {
            CHECK(false);
            return;
        }
        FixedSceneQualityFixture fx("[am]\nresolution = 2560x1440\n[upscale]\nrender_quality = native\n", 1920, 1080, true);
        CHECK(nxrt::nvn::render_quality_live_supported());
        {
            Tex scene, alias, half, quarter, unrelated, display, cpu_readable;
            CHECK(make_tex(scene, info(NVN_TEXTURE_TARGET_2D, 1920, 1080, 1, 1, NVN_FORMAT_RGBA8)));
            CHECK(make_tex(alias, info(NVN_TEXTURE_TARGET_2D, 1920, 1080, 1, 1, NVN_FORMAT_RGBA8)));
            alias.t->mem = scene.mem.data();
            be::texture_registry_add(scene.t.get());
            be::texture_registry_add(alias.t.get());
            CHECK(make_tex(half, info(NVN_TEXTURE_TARGET_2D, 960, 540, 1, 1, NVN_FORMAT_RGBA8)));
            CHECK(make_tex(quarter, info(NVN_TEXTURE_TARGET_2D, 480, 270, 1, 1, NVN_FORMAT_RGBA8)));
            CHECK(make_tex(unrelated, info(NVN_TEXTURE_TARGET_2D, 640, 360, 1, 1, NVN_FORMAT_RGBA8)));
            CHECK(make_tex(display, info(NVN_TEXTURE_TARGET_2D, 960, 540, 1, 1, NVN_FORMAT_RGBA8, NVN_TEXTURE_FLAGS_DISPLAY)));
            CHECK(make_tex(cpu_readable, info(NVN_TEXTURE_TARGET_2D, 960, 540, 1, 1, NVN_FORMAT_RGBA8)));
            std::vector<uint8_t> readable_mem(cpu_readable.mem.size(), 0);
            nxrt::nvn::be::MemoryPool readable_pool;
            readable_pool.base = readable_mem.data();
            readable_pool.size = readable_mem.size();
            readable_pool.gpu_base = reinterpret_cast<uint64_t>(readable_mem.data());
            readable_pool.flags = NVN_MEMORY_POOL_FLAGS_CPU_CACHED;
            nxrt::nvn::be::pool_register(&readable_pool);
            cpu_readable.t->mem = readable_mem.data();
            gpu::run_frame_sync([&](Frame& f) {
                auto check_attached = [&](Tex& x, float want_scale, uint32_t want_w, uint32_t want_h) {
                    Texture* t = x.t.get();
                    auto* g = gpu::tex_gpu_attachment(t);
                    CHECK(g != nullptr);
                    if (!g) return;
                    CHECK(near_f(gpu::tex_scale(t), want_scale));
                    const VkExtent3D e = gpu::tex_image_extent(t, 0);
                    CHECK_EQ(e.width, want_w);
                    CHECK_EQ(e.height, want_h);
                };
                check_attached(scene, 4.0f / 3.0f, 2560, 1440);
                check_attached(half, 4.0f / 3.0f, 1280, 720);
                check_attached(quarter, 4.0f / 3.0f, 640, 360);
                check_attached(unrelated, 1.0f, 640, 360);
                check_attached(display, 1.0f, 960, 540);
                check_attached(cpu_readable, 1.0f, 960, 540);   // the game reads its texels: never host-scaled
                auto* alias_gpu = gpu::tex_gpu_attachment(alias.t.get());
                CHECK(alias_gpu == gpu::tex_gpu_attachment(scene.t.get()));   // same storage shares the scaled image

                auto live = [&](const char* key, float want_scale, int want_w, int want_h) {
                    CHECK(nxrt::nvn::set_render_quality_live(0, key));
                    gpu::apply_pending_render_quality();
                    int w = 0, h = 0;
                    CHECK(nxrt::nvn::rendered_scene_size(&w, &h));
                    CHECK_EQ(w, want_w);
                    CHECK_EQ(h, want_h);
                    CHECK(near_f(gpu::tex_scale_wanted(scene.t.get()), want_scale));
                    CHECK(near_f(gpu::tex_scale_wanted(half.t.get()), want_scale));
                    CHECK(near_f(gpu::tex_scale_wanted(quarter.t.get()), want_scale));
                    CHECK(near_f(gpu::tex_scale_wanted(unrelated.t.get()), 1.0f));
                    CHECK(near_f(gpu::tex_scale_wanted(display.t.get()), 1.0f));
                    CHECK(near_f(gpu::tex_scale_wanted(cpu_readable.t.get()), 1.0f));
                };
                live("performance", 2.0f / 3.0f, 1280, 720);
                Texture* scene_t = scene.t.get();
                CHECK(gpu::tex_rescale(scene_t, f, 2.0f / 3.0f, "fixed scene live down test", false));
                CHECK(near_f(gpu::tex_scale(scene_t), 2.0f / 3.0f));
                VkExtent3D e = gpu::tex_image_extent(scene_t, 0);
                CHECK_EQ(e.width, 1280u);
                CHECK_EQ(e.height, 720u);
                CHECK(near_f(gpu::tex_scale(alias.t.get()), 2.0f / 3.0f));
                e = gpu::tex_image_extent(alias.t.get(), 0);
                CHECK_EQ(e.width, 1280u);
                CHECK_EQ(e.height, 720u);
                auto* half_g = gpu::tex_gpu_attachment(half.t.get());
                CHECK(half_g != nullptr);
                if (half_g) {
                    CHECK(gpu::tex_rescale(half.t.get(), f, 2.0f / 3.0f, "fixed scene half live down test", false));
                    e = gpu::tex_image_extent(half.t.get(), 0);
                    CHECK_EQ(e.width, 640u);
                    CHECK_EQ(e.height, 360u);
                }

                live("ultra_performance", 4.0f / 9.0f, 853, 480);
                CHECK(gpu::tex_rescale(scene_t, f, 4.0f / 9.0f, "fixed scene ultra live test", false));
                e = gpu::tex_image_extent(scene_t, 0);
                CHECK_EQ(e.width, 853u);
                CHECK_EQ(e.height, 480u);

                live("native", 4.0f / 3.0f, 2560, 1440);
                CHECK(gpu::tex_rescale(scene_t, f, 4.0f / 3.0f, "fixed scene live up test", false));
                e = gpu::tex_image_extent(scene_t, 0);
                CHECK_EQ(e.width, 2560u);
                CHECK_EQ(e.height, 1440u);
            });
            be::texture_registry_remove(scene.t.get());
            be::texture_registry_remove(alias.t.get());
            nxrt::nvn::be::pool_unregister(&readable_pool);
        }
        teardown(r);
        int w = 0, h = 0;
        CHECK(!nxrt::nvn::rendered_scene_size(&w, &h));   // back-end shutdown clears the live snapshot
    }
    {
        Rig r;
        if (!bring_up(r)) {
            CHECK(false);
            return;
        }
        FixedSceneQualityFixture fx("[am]\nresolution = 2560x1440\n[upscale]\nrender_quality = native\n", 1920, 1080, false);
        CHECK(nxrt::nvn::render_quality_live_supported());
        Tex scene;
        CHECK(make_tex(scene, info(NVN_TEXTURE_TARGET_2D, 1920, 1080, 1, 1, NVN_FORMAT_RGBA8)));
        gpu::run_frame_sync([&](Frame& f) {
            auto* g = gpu::tex_gpu_attachment(scene.t.get());
            CHECK(g != nullptr);
            if (g) {
                CHECK(near_f(gpu::tex_scale(scene.t.get()), 1.0f));
                const VkExtent3D e = gpu::tex_image_extent(scene.t.get(), 0);
                CHECK_EQ(e.width, 1920u);
                CHECK_EQ(e.height, 1080u);
            }
            CHECK(nxrt::nvn::set_render_quality_live(0, "performance"));
            gpu::apply_pending_render_quality();
            CHECK(near_f(gpu::tex_scale_wanted(scene.t.get()), 1.0f));
            int w = 0, h = 0;
            CHECK(nxrt::nvn::rendered_scene_size(&w, &h));
            CHECK_EQ(w, 1920);
            CHECK_EQ(h, 1080);
            CHECK(!gpu::tex_rescale(scene.t.get(), f, 1.0f, "fixed scene host disabled test", false));
        });
        teardown(r);
    }
}

// ---- device_lost: stop recording/capturing and drain defer_destroy closures (#81, #41) -----------------------------------------------
NXTEST(device_lost_drains_deferred_and_stops_recording) {
    // Validation is disabled here because simulating note_device_lost() on a live VkDevice queries vkGetDeviceFaultInfoEXT,
    // which the validation layer rejects (VUID-vkGetDeviceFaultInfoEXT-device-07336) when the hardware device is not truly lost.
    no_cache();
    DeviceDesc dd;
    dd.validation = 0;
    dd.headless = 1;
    std::string err;
    std::unique_ptr<Device> dev = Device::create(dd, &err);
    if (!dev) {
        CHECK_MSG(false, err);
        return;
    }
    const uint64_t baseline_allocs = dev->memory_stats().allocations;
    REQUIRE(gpu::init_for_test(*dev, nullptr));
    {
        dev->note_device_lost(VK_ERROR_DEVICE_LOST, "unit test simulated device loss");
        CHECK(dev->device_lost());

        int destroyed = 0;
        gpu::defer_destroy([&] { ++destroyed; });

        int recorded = 0;
        const uint64_t s1 = gpu::run_frame_sync([&](Frame&) { ++recorded; });
        CHECK_EQ(recorded, 0);
        CHECK_EQ(destroyed, 1);
        // A lost device permits teardown, not successful execution of skipped work.
        CHECK(s1 != 0);
        CHECK(!gpu::serial_done(s1));
        CHECK(!gpu::wait_serial(s1, 1000000ull));

        const uint64_t s2 = gpu::submit({});
        CHECK(s2 > s1);
        CHECK(!gpu::serial_done(s2));
        CHECK(!gpu::wait_serial(s2, 1000000ull));
        CHECK(gpu::mirror_capture_take() == nullptr);
    }
    gpu::finish();
    gpu::run_on_render_thread([] { gpu::tex_shutdown(); });
    gpu::shutdown_for_test();
    CHECK_EQ(dev->memory_stats().allocations, baseline_allocs);
    dev.reset();
}
