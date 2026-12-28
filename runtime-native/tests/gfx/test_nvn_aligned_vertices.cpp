// SPDX-License-Identifier: GPL-3.0-or-later
// Misaligned vertex streams are drawn from aligned copies with validation active, using synthetic SPIR-V
// (no retail shader cache). Covers address+2, a 34-byte stride, attribute-offset-only misalignment, a final
// attribute that reaches past stride, content update across frames, and validation/import health.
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
#include "nxrt/nvn_backend.h"
#include "stage_a_gap_spirv.inc"
#include "test_framework.h"
NXTEST_GROUP(gfx_nvn_aligned_vertices)

using namespace nvnapp;
namespace fs = std::filesystem;
namespace gpu = nxrt::nvn::be::gpu;

namespace {

constexpr int kW = 64, kH = 48;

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
        // The aligned copy reads host pool bytes; run without pool capture so the source stays host-readable.
        nxrt::config_set("nvn", "mirror_capture", "0");
        nxrt::config_set("nvn", "pool_mirror", "off");
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        dir = fs::temp_directory_path() / ("nxrt_aligned_vertices_" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(stamp));
        std::error_code ec;
        fs::create_directories(dir, ec);
        tri_vs = make_block(21, 0, kSpvGapTriVs, sizeof(kSpvGapTriVs) / 4);
        tri_fs = make_block(22, 1, kSpvGapTriFs, sizeof(kSpvGapTriFs) / 4);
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
}

NVNvertexAttribState attrib(App& app, ptrdiff_t offset) {
    NVNvertexAttribState a;
    app.api.nvnVertexAttribStateSetDefaults(&a);
    app.api.nvnVertexAttribStateSetFormat(&a, NVN_FORMAT_RGB32F, offset);
    app.api.nvnVertexAttribStateSetStreamIndex(&a, 0);
    return a;
}
NVNvertexStreamState stream(App& app, ptrdiff_t stride) {
    NVNvertexStreamState s;
    app.api.nvnVertexStreamStateSetDefaults(&s);
    app.api.nvnVertexStreamStateSetStride(&s, stride);
    return s;
}
void bind_pos(App& app, NVNcommandBuffer* c, const App::Buf& b, ptrdiff_t attr_off, ptrdiff_t stride) {
    NVNvertexAttribState a = attrib(app, attr_off);
    NVNvertexStreamState s = stream(app, stride);
    app.api.nvnCommandBufferBindVertexAttribState(c, 1, &a);
    app.api.nvnCommandBufferBindVertexStreamState(c, 1, &s);
    app.api.nvnCommandBufferBindVertexBuffer(c, 0, b.address, b.size);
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

NXTEST(misaligned_streams_render_and_validate) {
    Fixture& fx = fixture();
    REQUIRE(fx.ok);
    App app;
    App::Opts o;
    o.width = kW;
    o.height = kH;
    o.private_pool_memory = true;
    REQUIRE(app.init(o));
    const auto st0 = nxrt::nvn::backend_stats();
    uint64_t copies0 = 0, aligned_refusals0 = 0;
    gpu::replay_vertex_align_stats(&copies0, &aligned_refusals0);

    App::ShaderBlob vs = fx.blob(fx.tri_vs), fsh = fx.blob(fx.tri_fs);
    auto prog = app.make_program({&vs, &fsh});
    REQUIRE(prog != nullptr);
    const float left[] = {-1, -1, 0, 0, -1, 0, 0, 1, 0, -1, -1, 0, 0, 1, 0, -1, 1, 0};
    const float right[] = {0, -1, 0, 1, -1, 0, 1, 1, 0, 0, -1, 0, 1, 1, 0, 0, 1, 0};
    const App::Buf aligned = app.make_buffer(sizeof right, right);
    App::Buf odd = app.make_buffer(sizeof left + 2);
    odd.address += 2;
    odd.ptr += 2;
    odd.size -= 2;
    std::memcpy(odd.ptr, left, sizeof left);
    std::vector<uint8_t> px;
    auto record_three = [&](NVNcommandBuffer* c, const App::Buf& a, const App::Buf& al, const App::Buf& b) {
        app.api.nvnCommandBufferBindProgram(c, prog.get(), NVN_SHADER_STAGE_VERTEX_BIT | NVN_SHADER_STAGE_FRAGMENT_BIT);
        for (const App::Buf* bp : {&a, &al, &b}) {
            bind_pos(app, c, *bp, 0, 12);
            app.api.nvnCommandBufferDrawArrays(c, NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 6);
        }
    };
    REQUIRE(frame(app, [&](NVNcommandBuffer* c) { record_three(c, odd, aligned, odd); }, &px));
    CHECK_EQ(magenta_count(px), size_t(kW) * kH);
    std::memcpy(odd.ptr, right, sizeof right);
    REQUIRE(frame(app, [&](NVNcommandBuffer* c) { record_three(c, odd, aligned, odd); }, &px));
    CHECK_EQ(magenta_count(px), size_t(32) * kH);
    CHECK(px[(static_cast<size_t>(kH / 2) * kW + 8) * 4 + 0] == 0);
    CHECK(px[(static_cast<size_t>(kH / 2) * kW + 8) * 4 + 1] == 0);
    CHECK(px[(static_cast<size_t>(kH / 2) * kW + 56) * 4 + 0] == 255);
    CHECK(px[(static_cast<size_t>(kH / 2) * kW + 56) * 4 + 1] == 0);

    // 34-byte stride: every record is misaligned for a 4-byte component.
    App::Buf packed = app.make_buffer(6 * 34);
    for (int i = 0; i < 6; ++i) std::memcpy(packed.ptr + i * 34, left + i * 3, 12);
    REQUIRE(frame(app, [&](NVNcommandBuffer* c) {
        app.api.nvnCommandBufferBindProgram(c, prog.get(), NVN_SHADER_STAGE_VERTEX_BIT | NVN_SHADER_STAGE_FRAGMENT_BIT);
        bind_pos(app, c, packed, 0, 34);
        app.api.nvnCommandBufferDrawArrays(c, NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 6);
    }, &px));
    CHECK_EQ(magenta_count(px), size_t(32) * kH);

    // Attribute-offset-only: the base and stride are aligned; only the attribute offset 2 is not.
    App::Buf offb = app.make_buffer(6 * 16);
    std::memset(offb.ptr, 0, offb.size);
    for (int i = 0; i < 6; ++i) std::memcpy(offb.ptr + i * 16 + 2, left + i * 3, 12);
    REQUIRE(frame(app, [&](NVNcommandBuffer* c) {
        app.api.nvnCommandBufferBindProgram(c, prog.get(), NVN_SHADER_STAGE_VERTEX_BIT | NVN_SHADER_STAGE_FRAGMENT_BIT);
        bind_pos(app, c, offb, 2, 16);
        app.api.nvnCommandBufferDrawArrays(c, NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 6);
    }, &px));
    CHECK_EQ(magenta_count(px), size_t(32) * kH);

    // Final attribute past stride: stride 8 is shorter than the 12-byte RGB32F attribute. The copy must read the
    // last record's tail (bytes 16..27) and produce the same image as the aligned reference triangle.
    App::Buf ref_tri = app.make_buffer(sizeof(float) * 9, nullptr);
    const float tri[9] = {-1, -1, 0, 0, -1, 0, 0, 1, 0};
    std::memcpy(ref_tri.ptr, tri, sizeof tri);
    std::vector<uint8_t> ref_px;
    REQUIRE(frame(app, [&](NVNcommandBuffer* c) {
        app.api.nvnCommandBufferBindProgram(c, prog.get(), NVN_SHADER_STAGE_VERTEX_BIT | NVN_SHADER_STAGE_FRAGMENT_BIT);
        bind_pos(app, c, ref_tri, 0, 12);
        app.api.nvnCommandBufferDrawArrays(c, NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3);
    }, &ref_px));
    App::Buf short_stride = app.make_buffer(34);
    short_stride.address += 2;
    short_stride.ptr += 2;
    short_stride.size -= 2;
    std::memset(short_stride.ptr, 0, short_stride.size);
    const float x0 = -1, y0 = -1, x1 = 0, y1 = -1, x2 = 0, y2 = 1, z = 0;
    std::memcpy(short_stride.ptr + 0, &x0, 4);
    std::memcpy(short_stride.ptr + 4, &y0, 4);
    std::memcpy(short_stride.ptr + 8, &x1, 4);
    std::memcpy(short_stride.ptr + 12, &y1, 4);
    std::memcpy(short_stride.ptr + 16, &x2, 4);
    std::memcpy(short_stride.ptr + 20, &y2, 4);
    std::memcpy(short_stride.ptr + 24, &z, 4);
    REQUIRE(frame(app, [&](NVNcommandBuffer* c) {
        app.api.nvnCommandBufferBindProgram(c, prog.get(), NVN_SHADER_STAGE_VERTEX_BIT | NVN_SHADER_STAGE_FRAGMENT_BIT);
        bind_pos(app, c, short_stride, 0, 8);
        app.api.nvnCommandBufferDrawArrays(c, NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3);
    }, &px));
    const size_t ref_m = magenta_count(ref_px), got_m = magenta_count(px);
    std::printf("    final attribute past stride: magenta %zu (aligned reference %zu)\n", got_m, ref_m);
    CHECK(ref_m > 0);
    CHECK_EQ(got_m, ref_m);
    bool same = px.size() == ref_px.size();
    for (size_t i = 0; same && i < px.size(); ++i) same = px[i] == ref_px[i];
    CHECK(same);

    uint64_t copies = 0, aligned_refusals = 0;
    gpu::replay_vertex_align_stats(&copies, &aligned_refusals);
    const auto st1 = nxrt::nvn::backend_stats();
    const auto v = app.validation();
    std::printf("    aligned copies +%llu (refusals +%llu), draws %llu, imports %llu, unresolved %llu, validation %llu errors, %llu warnings %s\n",
                static_cast<unsigned long long>(copies - copies0), static_cast<unsigned long long>(aligned_refusals - aligned_refusals0),
                static_cast<unsigned long long>(st1.draws - st0.draws), static_cast<unsigned long long>(gpu::pool_imports()),
                static_cast<unsigned long long>(st1.unresolved_addresses), static_cast<unsigned long long>(v.errors),
                static_cast<unsigned long long>(v.warnings), v.first_error.c_str());
    CHECK(copies > copies0);
    CHECK_EQ(aligned_refusals, aligned_refusals0);   // this test's supported forms must use the copy
    CHECK(gpu::pool_imports() > 0);
    CHECK_EQ(st1.unresolved_addresses, 0ull);
    CHECK_EQ(st1.unsupported_ops, 0ull);
    CHECK_EQ(st1.draws - st0.draws, 10ull);          // 3 + 3 + 1 + 1 + 1 + 1
    CHECK_EQ(v.errors, 0ull);
    CHECK_EQ(v.warnings, 0ull);
    app.shutdown();
}
