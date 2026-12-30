// SPDX-License-Identifier: GPL-3.0-or-later
// Prebuild paths beyond the pipeline libraries and the prewarm: unattached-output fragment variants, stream-out
// pipelines guessed from a recorded template, and parts of key-file-covered programs when that is enabled. Synthetic
// shader cache and key file only; no game data.
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include "nvn_app.h"
#include "nvn_gpu.h"
#include "nvn_gpu_internal.h"
#include "nvn_keyfile.h"
#include "nvn_pipeline.h"
#include "nvn_shaders.h"
#include "nxrt/config.h"
#include "shaderint_spirv.inc"
#include "gpl_prebuild_spirv.inc"
NXTEST_GROUP(gfx_nvn_pipeline_prebuild)

using namespace nvnapp;
namespace fs = std::filesystem;
namespace be = nxrt::nvn::be;
namespace gpu = nxrt::nvn::be::gpu;
using namespace std::chrono_literals;

namespace {

struct TempDir {
    fs::path path;
    TempDir() {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = fs::temp_directory_path() / ("nxrt_gfx_prebuild_" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(stamp));
        std::error_code ec;
        fs::create_directories(path, ec);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

struct ConfigStr {
    std::string section, key, old;
    ConfigStr(const char* s, const char* k, const char* v) : section(s), key(k), old(nxrt::config_get_str(s, k, "")) { nxrt::config_set(s, k, v); }
    ~ConfigStr() { nxrt::config_set(section.c_str(), key.c_str(), old.c_str()); }
};

struct BoolConfig {
    std::string key;
    bool old;
    BoolConfig(const char* k, bool v, bool def = true) : key(k), old(nxrt::config_get_bool("nvn", k, def)) {
        nxrt::config_set("nvn", k, v ? "1" : "0");
    }
    ~BoolConfig() { nxrt::config_set("nvn", key.c_str(), old ? "1" : "0"); }
};

struct PrewarmConfig {
    std::string keys, cache;
    PrewarmConfig(const fs::path& k, const fs::path& c)
        : keys(nxrt::config_get_str("nvn", "pipeline_keys", "pipeline_keys.bin")),
          cache(nxrt::config_get_str("nvn", "pipeline_cache", "pipeline_cache.bin")) {
        const std::string ks = k.string(), cs = c.string();
        nxrt::config_set("nvn", "pipeline_keys", ks.c_str());
        nxrt::config_set("nvn", "pipeline_cache", cs.c_str());
        nxrt::config_set("nvn", "prewarm", "1");
    }
    ~PrewarmConfig() {
        nxrt::config_set("nvn", "pipeline_keys", keys.c_str());
        nxrt::config_set("nvn", "pipeline_cache", cache.c_str());
        nxrt::config_set("nvn", "prewarm", "1");
    }
};

void put32(std::vector<uint8_t>& v, size_t off, uint32_t x) { std::memcpy(v.data() + off, &x, 4); }
void put16(std::vector<uint8_t>& v, size_t off, uint16_t x) { std::memcpy(v.data() + off, &x, 2); }

template <size_t N>
std::vector<uint32_t> spv(const uint32_t (&a)[N]) {
    return std::vector<uint32_t>(a, a + N);
}

struct Block {
    std::vector<uint8_t> code, control;
    std::vector<uint32_t> spirv;
    std::string resources, hash;
};

Block make_block(uint8_t seed, int stage, std::vector<uint32_t> spirv, std::string resources, uint8_t push_words = 0, uint8_t ssbos = 0) {
    Block b;
    b.code.resize(0x100);
    for (size_t i = 0; i < b.code.size(); ++i) b.code[i] = static_cast<uint8_t>(seed * 31 + i * 7);
    b.control.assign(0xe0, 0);
    put32(b.control, 0, be::kShaderControlMagic);
    put32(b.control, 4, 201);
    put32(b.control, 8, 20);
    put32(b.control, 0x38, 0x100);
    put32(b.control, 0x44, 0x100);
    put16(b.control, 0x56, static_cast<uint16_t>(stage));
    if (stage == 5) {
        for (int i = 0; i < 3; ++i) put32(b.control, 0x58 + 4 * i, 1);
        b.control[0xa9] = push_words;
        b.control[0xb2] = ssbos;
        put16(b.control, 0xba, static_cast<uint16_t>(0x10 + 4 * push_words + 0x10 * ssbos));
    }
    b.spirv = std::move(spirv);
    b.resources = std::move(resources);
    b.hash = be::shader_hash(b.code.data(), static_cast<uint32_t>(b.code.size()));
    return b;
}

struct Synth {
    fs::path dir;
    Block vs, fs1, fs2, fsm1, fsm2, vsx1, vsx2, vsxi, gs;
    bool ok = false;
    Synth() {
        dir = fs::temp_directory_path() / ("nxrt_prebuild_synth_" + std::to_string(GetCurrentProcessId()));
        std::error_code ec;
        fs::remove_all(dir, ec);
        fs::create_directories(dir, ec);
        vs = make_block(1, 0, spv(kSpvFullscreenVs), "");
        fs1 = make_block(2, 1, spv(kSpvPushFs), "cb24=s0b111");
        fs2 = make_block(6, 1, spv(kSpvPushFs), "cb24=s0b111");
        fsm1 = make_block(8, 1, spv(kSpvMultiOutFs1), "");
        fsm2 = make_block(9, 1, spv(kSpvMultiOutFs2), "");
        vsx1 = make_block(11, 0, spv(kSpvXfbVs1), "");
        vsx2 = make_block(12, 0, spv(kSpvXfbVs2), "");
        vsxi = make_block(13, 0, spv(kSpvXfbVsInput), "");
        gs = make_block(14, 2, spv(kSpvXfbGs), "");
        std::string tsv = "hash\tstage\tstatus\tresources\n";
        for (Block* b : {&vs, &fs1, &fs2, &fsm1, &fsm2, &vsx1, &vsx2, &vsxi, &gs}) {
            std::ofstream(dir / (b->hash + ".spv"), std::ios::binary)
                .write(reinterpret_cast<const char*>(b->spirv.data()), static_cast<std::streamsize>(b->spirv.size() * 4));
            tsv += b->hash + "\t-\tok\t" + b->resources + "\n";
        }
        std::ofstream(dir / "results.tsv", std::ios::binary) << tsv;
        const std::string d = dir.generic_string();
        _putenv_s("NXRT_NVN_SHADER_CACHE", d.c_str());
        nxrt::config_set("nvn", "shader_cache", d.c_str());
        nxrt::config_set("nvn", "shader_order", "");
        nxrt::config_set("nvn", "shader_pack", "false");
        nxrt::config_set("nvn", "ondemand", "0");
        ok = be::shader_cache().is_open() && be::shader_cache().dir() == d;
    }
    ~Synth() {
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
};

Synth& synth() {
    static Synth s;
    return s;
}

const be::ShaderInfo* stub(const Block& b) { return be::shader_cache().load_stub(b.hash); }

gpu::GraphicsKey make_key(const be::ShaderInfo* vs, const be::ShaderInfo* fs, uint32_t count = 1, bool attach1 = false) {
    gpu::GraphicsKey k{};
    k.stage[0] = vs;
    k.stage[1] = fs;
    k.color_count = count;
    k.color_format[0] = VK_FORMAT_R8G8B8A8_UNORM;
    k.write_mask[0] = 0xF;
    if (attach1) {
        k.color_format[1] = VK_FORMAT_R8G8B8A8_UNORM;
        k.write_mask[1] = 0xF;
    }
    k.samples = 1;
    k.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    return k;
}

gpu::GraphicsKey make_xfb_key(const be::ShaderInfo* vs, const be::ShaderInfo* gs) {
    gpu::GraphicsKey k{};
    k.stage[0] = vs;
    k.stage[2] = gs;
    k.color_format[0] = VK_FORMAT_R8G8B8A8_UNORM;
    k.color_count = 1;
    k.write_mask[0] = 0xF;
    k.samples = 1;
    k.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    k.xfb = 1;
    return k;
}

void write_header(std::ofstream& f) {
    const char magic[8] = {'N', 'X', 'P', 'K', 'E', 'Y', 'S', '2'};
    const uint32_t size = static_cast<uint32_t>(gpu::keyfile::kRestBytes), pad = 0;
    f.write(magic, 8);
    f.write(reinterpret_cast<const char*>(&size), 4);
    f.write(reinterpret_cast<const char*>(&pad), 4);
}

bool write_key_file(const fs::path& p, const std::vector<gpu::GraphicsKey>& keys) {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    if (!f) return false;
    write_header(f);
    for (const gpu::GraphicsKey& key : keys) {
        gpu::keyfile::KeyRecord rec{};
        if (!gpu::keyfile::record_of(key, &rec)) return false;
        f.write(reinterpret_cast<const char*>(&rec), sizeof rec);
    }
    return static_cast<bool>(f);
}

std::uintmax_t file_bytes(const fs::path& p, bool* exists = nullptr) {
    std::error_code ec;
    const bool e = fs::exists(p, ec);
    if (exists) *exists = e;
    const std::uintmax_t n = e ? fs::file_size(p, ec) : 0;
    return ec ? 0 : n;
}

gpu::PrewarmStats since(const gpu::PrewarmStats& from) {
    gpu::PrewarmStats d = gpu::prewarm_stats();
    d.recorded -= from.recorded;
    d.loaded -= from.loaded;
    d.queued -= from.queued;
    d.built -= from.built;
    d.taken -= from.taken;
    d.waited -= from.waited;
    d.claimed -= from.claimed;
    d.failed -= from.failed;
    d.missing -= from.missing;
    d.wait_ms -= from.wait_ms;
    d.compute_recorded -= from.compute_recorded;
    d.compute_queued -= from.compute_queued;
    d.compute_built -= from.compute_built;
    d.compute_taken -= from.compute_taken;
    d.compute_waited -= from.compute_waited;
    d.compute_claimed -= from.compute_claimed;
    d.compute_failed -= from.compute_failed;
    d.compute_missing -= from.compute_missing;
    d.compute_wait_ms -= from.compute_wait_ms;
    d.xfb_queued -= from.xfb_queued;
    d.xfb_built -= from.xfb_built;
    d.xfb_failed -= from.xfb_failed;
    d.xfb_missing -= from.xfb_missing;
    d.xfb_claimed -= from.xfb_claimed;
    d.xfb_taken -= from.xfb_taken;
    d.xfb_recorded -= from.xfb_recorded;
    d.xfb_skipped -= from.xfb_skipped;
    d.xfb_aborted -= from.xfb_aborted;
    d.xfb_unused -= from.xfb_unused;
    return d;
}

gpu::GplStats gpl_since(const gpu::GplStats& from) {
    gpu::GplStats d = gpu::gpl_stats();
    d.jobs -= from.jobs;
    d.jobs_dropped -= from.jobs_dropped;
    d.jobs_run -= from.jobs_run;
    d.parts_ahead -= from.parts_ahead;
    d.parts_at_draw -= from.parts_at_draw;
    d.parts_waited -= from.parts_waited;
    d.parts_hit -= from.parts_hit;
    d.prog_set -= from.prog_set;
    d.prog_covered -= from.prog_covered;
    d.prog_new -= from.prog_new;
    d.prog_bound -= from.prog_bound;
    d.prog_bound_new -= from.prog_bound_new;
    d.prog_bound_covered -= from.prog_bound_covered;
    d.covered_parts_queued -= from.covered_parts_queued;
    d.variants_learned -= from.variants_learned;
    d.variants_queued -= from.variants_queued;
    d.variants_used -= from.variants_used;
    d.variants_skipped -= from.variants_skipped;
    d.variants_failed -= from.variants_failed;
    return d;
}

void wait_until_settled(const gpu::PrewarmStats& from, std::chrono::milliseconds limit = 6000ms) {
    const auto t0 = std::chrono::steady_clock::now();
    for (;;) {
        const gpu::PrewarmStats now = since(from);
        if (now.built + now.missing + now.failed >= now.queued) return;
        if (std::chrono::steady_clock::now() - t0 > limit) return;
        std::this_thread::sleep_for(10ms);
    }
}

bool wait_for_gpl_idle(std::chrono::milliseconds limit = 6000ms) {
    const auto t0 = std::chrono::steady_clock::now();
    for (;;) {
        if (gpu::gpl_stats().jobs_pending == 0) return true;
        if (std::chrono::steady_clock::now() - t0 > limit) return false;
        std::this_thread::sleep_for(10ms);
    }
}

}  // namespace

// The plain pruned fragment variant is the only one that teaches or builds an attachment-subset variant:
// private outputs, dual-source blending, the integer-output variant, uint samplers, the SDR tone-map bit
// and full attachment masks are excluded.
NXTEST(fragment_subset_eligibility_matches_variant_flags) {
    be::ShaderInfo fs, fs_high;
    fs.stage = be::ShaderStage::Fragment;
    fs.refl.outputs = {{0, 0, be::ScalarType::Float, 4, 1}, {1, 0, be::ScalarType::Float, 4, 1}};
    fs_high.stage = be::ShaderStage::Fragment;
    fs_high.refl.outputs = {{31, 0, be::ScalarType::Float, 4, 1}, {32, 0, be::ScalarType::Float, 4, 1}};

    gpu::GraphicsKey k{};
    k.stage[1] = &fs;
    k.color_count = 1;
    k.color_format[0] = VK_FORMAT_R8G8B8A8_UNORM;
    uint32_t outputs = 0, attached = 0;
    CHECK(gpu::key_fragment_prune_subset(k, &outputs, &attached));
    CHECK_EQ(outputs, 3u);
    CHECK_EQ(attached, 1u);
    CHECK(gpu::fragment_output_mask(&fs, &outputs));
    CHECK_EQ(outputs, 3u);

    { gpu::GraphicsKey t = k; t.no_out = 1; CHECK(!gpu::key_fragment_prune_subset(t, &outputs, &attached)); }
    { gpu::GraphicsKey t = k; t.dual_src = 1; CHECK(!gpu::key_fragment_prune_subset(t, &outputs, &attached)); }
    { gpu::GraphicsKey t = k; t.color_count = 0; CHECK(!gpu::key_fragment_prune_subset(t, &outputs, &attached)); }
    { gpu::GraphicsKey t = k; t.uint_samplers = 1; CHECK(!gpu::key_fragment_prune_subset(t, &outputs, &attached)); }
    { gpu::GraphicsKey t = k; t.sdr_tone_map = 1; CHECK(!gpu::key_fragment_prune_subset(t, &outputs, &attached)); }
    { gpu::GraphicsKey t = k; t.color_format[0] = VK_FORMAT_R8G8B8A8_UINT; t.logic_op_enable = 1; CHECK(!gpu::key_fragment_prune_subset(t, &outputs, &attached)); }
    { gpu::GraphicsKey t = k; t.color_format[0] = VK_FORMAT_R8G8B8A8_UINT; CHECK(gpu::key_fragment_prune_subset(t, &outputs, &attached)); }
    { gpu::GraphicsKey t = k; t.color_count = 2; t.color_format[1] = VK_FORMAT_R8G8B8A8_UNORM; CHECK(!gpu::key_fragment_prune_subset(t, &outputs, &attached)); }
    { gpu::GraphicsKey t = k; t.color_format[0] = VK_FORMAT_UNDEFINED; CHECK(gpu::key_fragment_prune_subset(t, &outputs, &attached)); CHECK_EQ(attached, 0u); }
    { gpu::GraphicsKey t = k; t.color_count = 2; t.color_format[0] = VK_FORMAT_UNDEFINED; t.color_format[1] = VK_FORMAT_R8G8B8A8_UNORM;
      CHECK(gpu::key_fragment_prune_subset(t, &outputs, &attached)); CHECK_EQ(attached, 2u); }
    { gpu::GraphicsKey t = k; t.stage[1] = &fs_high; CHECK(!gpu::fragment_output_mask(&fs_high, &outputs));
      CHECK(!gpu::key_fragment_prune_subset(t, &outputs, &attached)); }
    { gpu::GraphicsKey t = k; CHECK(gpu::key_fragment_prune_subset(t, &outputs, nullptr)); CHECK_EQ(outputs, 3u); }
}

// Learning a subset at a draw makes it available to a later program with the same fragment outputs. That program's variant
// part is built ahead and used at its draw; repeated queueing of the same program/subset pair adds no second job.
NXTEST(synthetic_output_subset_variants_learn_dedupe_and_are_used) {
    Synth& s = synth();
    if (!s.ok) { nxtest::skip("synthetic shader cache could not be opened"); return; }
    TempDir td;
    const fs::path keys = td.path / "pipeline_keys.bin", cache = td.path / "pipeline_cache.bin";
    PrewarmConfig pcfg(keys, cache);
    ConfigStr prewarm_off("nvn", "prewarm", "0");
    const be::ShaderInfo* vs = stub(s.vs);
    const be::ShaderInfo* fsm1 = stub(s.fsm1);
    const be::ShaderInfo* fsm2 = stub(s.fsm2);
    REQUIRE(vs != nullptr && fsm1 != nullptr && fsm2 != nullptr);
    const be::ShaderInfo* p1[6] = {vs, fsm1, nullptr, nullptr, nullptr, nullptr};
    const be::ShaderInfo* p2[6] = {vs, fsm2, nullptr, nullptr, nullptr, nullptr};
    App::Opts o;
    o.width = 64;
    o.height = 48;
    App app;
    REQUIRE(app.init(o));
    if (!gpu::gpl_active()) { nxtest::skip("pipeline libraries are not available on this GPU or driver"); app.shutdown(); return; }
    const gpu::ProgLayout* pl = gpu::prog_layout(p1);
    REQUIRE(pl != nullptr && pl->layout != VK_NULL_HANDLE);

    // The two-output shader: both outputs attached first (no subset), then only output 0 (learns 0x1 -> 0x3).
    gpu::prewarm_program_shaders(p1);
    CHECK(wait_for_gpl_idle());
    const gpu::GraphicsKey full = make_key(vs, fsm1, 2, true);
    const VkPipeline pfull = gpu::graphics_pipeline(full, *pl);
    CHECK(pfull != VK_NULL_HANDLE);
    const gpu::GraphicsKey subset = make_key(vs, fsm1, 1, false);
    const VkPipeline psubset = gpu::graphics_pipeline(subset, *pl);
    CHECK(psubset != VK_NULL_HANDLE);
    wait_for_gpl_idle();
    gpu::GplStats g = gpu::gpl_stats();
    std::printf("    learned %llu, queued %llu, used %llu, skipped %llu\n",
                static_cast<unsigned long long>(g.variants_learned), static_cast<unsigned long long>(g.variants_queued),
                static_cast<unsigned long long>(g.variants_used), static_cast<unsigned long long>(g.variants_skipped));
    CHECK(g.variants_learned >= 1ull);
    CHECK(g.variants_queued >= 1ull);

    // The same variant draw again does not learn or queue the pair twice.
    const uint64_t queued_before = g.variants_queued;
    const uint64_t learned_before = g.variants_learned;
    const gpu::GraphicsKey subset2 = make_key(vs, fsm1, 1, false);
    CHECK(gpu::graphics_pipeline(subset2, *pl) != VK_NULL_HANDLE);
    g = gpu::gpl_stats();
    CHECK_EQ(g.variants_learned, learned_before);
    CHECK_EQ(g.variants_queued, queued_before);

    // A second program with the same outputs gets the learned subset queued at SetShaders.
    const gpu::GplStats before_prog2 = gpu::gpl_stats();
    gpu::prewarm_program_shaders(p2);
    const gpu::GplStats after_prog2 = gpl_since(before_prog2);
    std::printf("    second program: jobs %llu, variants queued %llu, skipped %llu\n", static_cast<unsigned long long>(after_prog2.jobs),
                static_cast<unsigned long long>(after_prog2.variants_queued), static_cast<unsigned long long>(after_prog2.variants_skipped));
    CHECK(after_prog2.variants_queued >= 1ull);
    // Binding the same program again queues no duplicate subset job.
    const gpu::GplStats before_bound = gpu::gpl_stats();
    gpu::program_bound(p2);
    const gpu::GplStats after_bound = gpl_since(before_bound);
    CHECK_EQ(after_bound.variants_queued, 0ull);
    CHECK(after_bound.variants_skipped >= 1ull);
    CHECK(wait_for_gpl_idle());

    const gpu::ProgLayout* pl2 = gpu::prog_layout(p2);
    REQUIRE(pl2 != nullptr && pl2->layout != VK_NULL_HANDLE);
    const gpu::GraphicsKey sub2 = make_key(vs, fsm2, 1, false);
    const uint64_t used_before = gpu::gpl_stats().variants_used;
    const VkPipeline p2sub = gpu::graphics_pipeline(sub2, *pl2);
    CHECK(p2sub != VK_NULL_HANDLE);
    CHECK(gpu::gpl_stats().variants_used > used_before);
    const gpu::GraphicsKey sub2_full = make_key(vs, fsm2, 2, true);
    CHECK(gpu::graphics_pipeline(sub2_full, *pl2) != VK_NULL_HANDLE);
    const auto v = app.validation();
    CHECK_EQ(v.errors, 0ull);
    CHECK_EQ(v.warnings, 0ull);
    app.shutdown();
}

NXTEST(output_subset_control_off_preserves_fallback) {
    Synth& s = synth();
    if (!s.ok) { nxtest::skip("synthetic shader cache could not be opened"); return; }
    TempDir td;
    const fs::path keys = td.path / "pipeline_keys.bin", cache = td.path / "pipeline_cache.bin";
    PrewarmConfig pcfg(keys, cache);
    ConfigStr prewarm_off("nvn", "prewarm", "0");
    BoolConfig subset_off("gpl_output_subsets", false);
    const be::ShaderInfo* vs = stub(s.vs);
    const be::ShaderInfo* fsm1 = stub(s.fsm1);
    REQUIRE(vs != nullptr && fsm1 != nullptr);
    const be::ShaderInfo* p1[6] = {vs, fsm1, nullptr, nullptr, nullptr, nullptr};
    App::Opts o;
    o.width = 64;
    o.height = 48;
    App app;
    REQUIRE(app.init(o));
    if (!gpu::gpl_active()) { nxtest::skip("pipeline libraries are not available on this GPU or driver"); app.shutdown(); return; }
    const gpu::ProgLayout* pl = gpu::prog_layout(p1);
    REQUIRE(pl != nullptr && pl->layout != VK_NULL_HANDLE);
    gpu::prewarm_program_shaders(p1);
    const gpu::GraphicsKey subset = make_key(vs, fsm1, 1, false);
    CHECK(gpu::graphics_pipeline(subset, *pl) != VK_NULL_HANDLE);
    const gpu::GplStats g = gpu::gpl_stats();
    CHECK_EQ(g.variants_learned, 0ull);
    CHECK_EQ(g.variants_queued, 0ull);
    CHECK_EQ(g.variants_used, 0ull);
    CHECK_EQ(app.validation().errors, 0ull);
    CHECK_EQ(app.validation().warnings, 0ull);
    app.shutdown();

    // [nvn] gpl_cold = false also disables speculative subset learning and queueing.
    TempDir td2;
    const fs::path keys2 = td2.path / "pipeline_keys.bin", cache2 = td2.path / "pipeline_cache.bin";
    PrewarmConfig pcfg2(keys2, cache2);
    ConfigStr prewarm_off2("nvn", "prewarm", "0");
    ConfigStr cold_off("nvn", "gpl_cold", "0");
    App app2;
    REQUIRE(app2.init(o));
    if (!gpu::gpl_active()) { app2.shutdown(); return; }
    const gpu::ProgLayout* pl2 = gpu::prog_layout(p1);
    REQUIRE(pl2 != nullptr && pl2->layout != VK_NULL_HANDLE);
    gpu::prewarm_program_shaders(p1);
    CHECK(gpu::graphics_pipeline(subset, *pl2) != VK_NULL_HANDLE);
    const gpu::GplStats g2 = gpu::gpl_stats();
    CHECK_EQ(g2.variants_learned, 0ull);
    CHECK_EQ(g2.variants_queued, 0ull);
    CHECK_EQ(g2.variants_used, 0ull);
    CHECK_EQ(app2.validation().errors, 0ull);
    CHECK_EQ(app2.validation().warnings, 0ull);
    app2.shutdown();
}

NXTEST(stream_out_guess_records_only_on_acceptance_and_repairs_tail) {
    Synth& s = synth();
    if (!s.ok) { nxtest::skip("synthetic shader cache could not be opened"); return; }
    TempDir td;
    const fs::path keys = td.path / "pipeline_keys.bin", cache = td.path / "pipeline_cache.bin";
    PrewarmConfig pcfg(keys, cache);
    const be::ShaderInfo* vs1 = stub(s.vsx1);
    const be::ShaderInfo* vs2 = stub(s.vsx2);
    const be::ShaderInfo* gs = stub(s.gs);
    REQUIRE(vs1 != nullptr && vs2 != nullptr && gs != nullptr);
    CHECK(vs1->stage == be::ShaderStage::Vertex && vs2->stage == be::ShaderStage::Vertex && gs->stage == be::ShaderStage::Geometry);
    const gpu::GraphicsKey recorded = make_xfb_key(vs1, gs);
    REQUIRE(write_key_file(keys, {recorded}));
    {
        std::ofstream f(keys, std::ios::binary | std::ios::app);
        const char tail[7] = {'b', 'a', 'd', 't', 'a', 'i', 'l'};
        f.write(tail, sizeof tail);
    }
    const std::uintmax_t one_record = 16 + sizeof(gpu::keyfile::KeyRecord);
    CHECK_EQ(file_bytes(keys), one_record + 7);

    App::Opts o;
    o.width = 64;
    o.height = 48;
    App app;
    REQUIRE(app.init(o));
    const gpu::PrewarmStats before = gpu::prewarm_stats();
    gpu::prewarm_init();
    CHECK_EQ(file_bytes(keys), one_record);                  // the partial tail is dropped on load
    wait_until_settled(before);
    const gpu::PrewarmStats d0 = since(before);
    std::printf("    recorded xfb: loaded %llu, queued %llu, built %llu, failed %llu, missing %llu\n",
                static_cast<unsigned long long>(d0.loaded), static_cast<unsigned long long>(d0.queued),
                static_cast<unsigned long long>(d0.built), static_cast<unsigned long long>(d0.failed),
                static_cast<unsigned long long>(d0.missing));
    CHECK(d0.loaded >= 1ull);
    CHECK(d0.built >= 1ull);
    CHECK_EQ(d0.failed, 0ull);

    const be::ShaderInfo* st6[6] = {vs2, nullptr, gs, nullptr, nullptr, nullptr};
    const gpu::PrewarmStats before_set = gpu::prewarm_stats();
    gpu::prewarm_program_shaders(st6);
    const gpu::PrewarmStats d1 = since(before_set);
    std::printf("    program set: xfb queued %llu, built %llu, skipped %llu, file %llu bytes\n",
                static_cast<unsigned long long>(d1.xfb_queued), static_cast<unsigned long long>(d1.xfb_built),
                static_cast<unsigned long long>(d1.xfb_skipped), static_cast<unsigned long long>(file_bytes(keys)));
    CHECK_EQ(d1.xfb_queued, 1ull);
    CHECK_EQ(file_bytes(keys), one_record);                  // no guess is written before a draw takes it
    wait_until_settled(before_set);
    const gpu::PrewarmStats d2 = since(before_set);
    CHECK_EQ(d2.xfb_built, 1ull);
    CHECK_EQ(d2.xfb_recorded, 0ull);
    CHECK_EQ(file_bytes(keys), one_record);

    // A second SetShaders for the same program does not queue the pair again.
    const gpu::PrewarmStats before_again = gpu::prewarm_stats();
    gpu::prewarm_program_shaders(st6);
    const gpu::PrewarmStats d_again = since(before_again);
    CHECK_EQ(d_again.xfb_queued, 0ull);
    CHECK(d_again.xfb_skipped >= 1ull);

    const gpu::ProgLayout* pl = gpu::prog_layout(st6);
    REQUIRE(pl != nullptr && pl->layout != VK_NULL_HANDLE);
    const gpu::GraphicsKey guessed = make_xfb_key(vs2, gs);
    const gpu::PrewarmStats before_take = gpu::prewarm_stats();
    const VkPipeline p = gpu::graphics_pipeline(guessed, *pl);
    CHECK(p != VK_NULL_HANDLE);
    const gpu::PrewarmStats d3 = since(before_take);
    std::printf("    draw take: taken %llu, xfb taken %llu, recorded %llu, file %llu bytes\n",
                static_cast<unsigned long long>(d3.taken), static_cast<unsigned long long>(d3.xfb_taken),
                static_cast<unsigned long long>(d3.recorded), static_cast<unsigned long long>(file_bytes(keys)));
    CHECK_EQ(d3.xfb_taken, 1ull);
    CHECK_EQ(d3.xfb_recorded, 1ull);
    CHECK_EQ(file_bytes(keys), one_record + sizeof(gpu::keyfile::KeyRecord));
    // The appended record is the exact guessed key: no fragment hash or fragment-only field and the original rest bytes.
    gpu::keyfile::KeyRecord want{};
    REQUIRE(gpu::keyfile::record_of(guessed, &want));
    gpu::keyfile::normalise_xfb(want);
    std::ifstream in(keys, std::ios::binary);
    in.seekg(static_cast<std::streamoff>(one_record), std::ios::beg);
    gpu::keyfile::KeyRecord got{};
    in.read(reinterpret_cast<char*>(&got), sizeof got);
    CHECK_EQ(std::memcmp(&got, &want, sizeof want), 0);
    CHECK_EQ(app.validation().errors, 0ull);
    CHECK_EQ(app.validation().warnings, 0ull);
    app.shutdown();
}

NXTEST(stream_out_guess_control_off_and_unsupported_layout_are_skipped) {
    Synth& s = synth();
    if (!s.ok) { nxtest::skip("synthetic shader cache could not be opened"); return; }
    const be::ShaderInfo* vs1 = stub(s.vsx1);
    const be::ShaderInfo* vs2 = stub(s.vsx2);
    const be::ShaderInfo* vsi = stub(s.vsxi);
    const be::ShaderInfo* gs = stub(s.gs);
    REQUIRE(vs1 != nullptr && vs2 != nullptr && vsi != nullptr && gs != nullptr);
    const gpu::GraphicsKey recorded = make_xfb_key(vs1, gs);
    App::Opts o;
    o.width = 64;
    o.height = 48;

    {
        TempDir td;
        const fs::path keys = td.path / "pipeline_keys.bin", cache = td.path / "pipeline_cache.bin";
        PrewarmConfig pcfg(keys, cache);
        BoolConfig guess_off("prewarm_xfb_guesses", false);
        REQUIRE(write_key_file(keys, {recorded}));
        const std::uintmax_t bytes = file_bytes(keys);
        App app;
        REQUIRE(app.init(o));
        const gpu::PrewarmStats before = gpu::prewarm_stats();
        gpu::prewarm_init();
        wait_until_settled(before);
        const gpu::PrewarmStats d0 = since(before);
        CHECK(d0.loaded >= 1ull);
        CHECK(d0.built >= 1ull);                             // recorded keys keep their ordinary prewarm
        const be::ShaderInfo* st6[6] = {vs2, nullptr, gs, nullptr, nullptr, nullptr};
        const gpu::PrewarmStats before_set = gpu::prewarm_stats();
        gpu::prewarm_program_shaders(st6);
        const gpu::PrewarmStats d1 = since(before_set);
        CHECK_EQ(d1.xfb_queued, 0ull);
        CHECK_EQ(d1.xfb_skipped, 0ull);
        CHECK_EQ(file_bytes(keys), bytes);
        app.shutdown();
    }
    {
        TempDir td;
        const fs::path keys = td.path / "pipeline_keys.bin", cache = td.path / "pipeline_cache.bin";
        PrewarmConfig pcfg(keys, cache);
        REQUIRE(write_key_file(keys, {recorded}));
        App app;
        REQUIRE(app.init(o));
        const gpu::PrewarmStats before = gpu::prewarm_stats();
        gpu::prewarm_init();
        wait_until_settled(before);
        // The recorded template has an empty vertex-input layout; a vertex shader that reads Location 0 is not safe to guess.
        const be::ShaderInfo* st6[6] = {vsi, nullptr, gs, nullptr, nullptr, nullptr};
        const gpu::PrewarmStats before_set = gpu::prewarm_stats();
        gpu::prewarm_program_shaders(st6);
        const gpu::PrewarmStats d1 = since(before_set);
        std::printf("    unsupported layout: xfb queued %llu, skipped %llu\n", static_cast<unsigned long long>(d1.xfb_queued),
                    static_cast<unsigned long long>(d1.xfb_skipped));
        CHECK_EQ(d1.xfb_queued, 0ull);
        CHECK(d1.xfb_skipped >= 1ull);
        app.shutdown();
    }
}

NXTEST(stream_out_guesses_are_bounded_and_cleared_between_sessions) {
    Synth& s = synth();
    if (!s.ok) { nxtest::skip("synthetic shader cache could not be opened"); return; }
    const be::ShaderInfo* vs1 = stub(s.vsx1);
    const be::ShaderInfo* vs2 = stub(s.vsx2);
    const be::ShaderInfo* gs = stub(s.gs);
    REQUIRE(vs1 != nullptr && vs2 != nullptr && gs != nullptr);
    const gpu::GraphicsKey recorded = make_xfb_key(vs1, gs);
    const be::ShaderInfo* st6[6] = {vs2, nullptr, gs, nullptr, nullptr, nullptr};
    App::Opts o;
    o.width = 64;
    o.height = 48;
    TempDir td;
    const fs::path keys = td.path / "pipeline_keys.bin", cache = td.path / "pipeline_cache.bin";
    PrewarmConfig pcfg(keys, cache);
    REQUIRE(write_key_file(keys, {recorded}));
    {
        ConfigStr zero_max("nvn", "prewarm_xfb_max", "0");
        App app;
        REQUIRE(app.init(o));
        const gpu::PrewarmStats before = gpu::prewarm_stats();
        gpu::prewarm_init();
        wait_until_settled(before);
        gpu::prewarm_program_shaders(st6);
        const gpu::PrewarmStats d = since(before);
        std::printf("    max 0: xfb queued %llu, skipped %llu\n", static_cast<unsigned long long>(d.xfb_queued),
                    static_cast<unsigned long long>(d.xfb_skipped));
        CHECK_EQ(d.xfb_queued, 0ull);
        CHECK(d.xfb_skipped >= 1ull);
        app.shutdown();
    }
    {
        TempDir td2;
        const fs::path empty_keys = td2.path / "pipeline_keys.bin", empty_cache = td2.path / "pipeline_cache.bin";
        PrewarmConfig pcfg2(empty_keys, empty_cache);
        App app;
        REQUIRE(app.init(o));
        const gpu::PrewarmStats before = gpu::prewarm_stats();
        gpu::prewarm_init();
        wait_until_settled(before);
        gpu::prewarm_program_shaders(st6);
        const gpu::PrewarmStats d = since(before);
        std::printf("    new session without a template: xfb queued %llu, skipped %llu\n",
                    static_cast<unsigned long long>(d.xfb_queued), static_cast<unsigned long long>(d.xfb_skipped));
        CHECK_EQ(d.xfb_queued, 0ull);
        app.shutdown();
    }
}

// A draw caller can take a guessed stream-out pipeline before the worker starts (claim), wait for a build in progress and
// take it, or take a finished one; only the take path records the guessed key in the file.
NXTEST(stream_out_guess_caller_takeover_paths) {
    Synth& s = synth();
    if (!s.ok) { nxtest::skip("synthetic shader cache could not be opened"); return; }
    const be::ShaderInfo* vs1 = stub(s.vsx1);
    const be::ShaderInfo* vs2 = stub(s.vsx2);
    const be::ShaderInfo* gs = stub(s.gs);
    REQUIRE(vs1 != nullptr && vs2 != nullptr && gs != nullptr);
    TempDir td;
    const fs::path keys = td.path / "pipeline_keys.bin", cache = td.path / "pipeline_cache.bin";
    PrewarmConfig pcfg(keys, cache);
    REQUIRE(write_key_file(keys, {make_xfb_key(vs1, gs)}));
    const std::uintmax_t one_record = 16 + sizeof(gpu::keyfile::KeyRecord);
    App::Opts o;
    o.width = 64;
    o.height = 48;
    App app;
    REQUIRE(app.init(o));
    const gpu::PrewarmStats before = gpu::prewarm_stats();
    gpu::prewarm_init();
    wait_until_settled(before);
    const be::ShaderInfo* st6[6] = {vs2, nullptr, gs, nullptr, nullptr, nullptr};
    gpu::prewarm_program_shaders(st6);
    const gpu::GraphicsKey guessed = make_xfb_key(vs2, gs);
    const gpu::PrewarmStats before_take = gpu::prewarm_stats();
    VkPipeline out = VK_NULL_HANDLE;
    const bool taken = gpu::prewarm_take(guessed, &out, std::function<bool()>(), nullptr);
    const gpu::PrewarmStats d = since(before_take);
    std::printf("    caller takeover: %s, xfb taken %llu, claimed %llu, recorded %llu\n", taken ? "taken" : "claimed",
                static_cast<unsigned long long>(d.xfb_taken), static_cast<unsigned long long>(d.xfb_claimed),
                static_cast<unsigned long long>(d.xfb_recorded));
    if (taken) {
        CHECK(out != VK_NULL_HANDLE);
        CHECK_EQ(d.xfb_taken, 1ull);
        CHECK_EQ(d.xfb_recorded, 1ull);
        CHECK_EQ(file_bytes(keys), one_record + sizeof(gpu::keyfile::KeyRecord));
        if (out) vkDestroyPipeline(gpu::vkdev(), out, nullptr);
    } else {
        CHECK_EQ(out, VK_NULL_HANDLE);
        CHECK_EQ(d.xfb_claimed, 1ull);
        CHECK_EQ(d.xfb_recorded, 0ull);
        CHECK_EQ(file_bytes(keys), one_record);
    }
    CHECK_EQ(app.validation().errors, 0ull);
    CHECK_EQ(app.validation().warnings, 0ull);
    app.shutdown();
}

NXTEST(covered_program_parts_are_off_by_default_and_bounded_when_on) {
    Synth& s = synth();
    if (!s.ok) { nxtest::skip("synthetic shader cache could not be opened"); return; }
    const be::ShaderInfo* vs = stub(s.vs);
    const be::ShaderInfo* fs1 = stub(s.fs1);
    const be::ShaderInfo* fs2 = stub(s.fs2);
    REQUIRE(vs != nullptr && fs1 != nullptr && fs2 != nullptr);
    const be::ShaderInfo* p1[6] = {vs, fs1, nullptr, nullptr, nullptr, nullptr};
    const be::ShaderInfo* p2[6] = {vs, fs2, nullptr, nullptr, nullptr, nullptr};
    TempDir td;
    const fs::path keys = td.path / "pipeline_keys.bin", cache = td.path / "pipeline_cache.bin";
    PrewarmConfig pcfg(keys, cache);
    REQUIRE(write_key_file(keys, {make_key(vs, fs1), make_key(vs, fs2)}));
    App::Opts o;
    o.width = 64;
    o.height = 48;

    {
        App app;
        REQUIRE(app.init(o));
        const gpu::PrewarmStats before = gpu::prewarm_stats();
        gpu::prewarm_init();
        wait_until_settled(before);
        if (!gpu::gpl_active()) { nxtest::skip("pipeline libraries are not available on this GPU or driver"); app.shutdown(); return; }
        gpu::prewarm_program_shaders(p1);
        gpu::prewarm_program_shaders(p2);
        const gpu::GplStats before_bound = gpu::gpl_stats();
        gpu::program_bound(p1);
        gpu::program_bound(p2);
        const gpu::GplStats d = gpl_since(before_bound);
        std::printf("    covered off: bound %llu, covered %llu, covered queued %llu, jobs %llu\n",
                    static_cast<unsigned long long>(d.prog_bound), static_cast<unsigned long long>(d.prog_bound_covered),
                    static_cast<unsigned long long>(d.covered_parts_queued), static_cast<unsigned long long>(d.jobs));
        CHECK_EQ(d.prog_bound_covered, 2ull);
        CHECK_EQ(d.covered_parts_queued, 0ull);
        CHECK_EQ(d.jobs, 0ull);
        app.shutdown();
    }
    {
        BoolConfig covered_on("gpl_covered_parts", true, false);
        ConfigStr covered_max("nvn", "gpl_covered_parts_max", "1");
        App app;
        REQUIRE(app.init(o));
        const gpu::PrewarmStats before = gpu::prewarm_stats();
        gpu::prewarm_init();
        wait_until_settled(before);
        if (!gpu::gpl_active()) { nxtest::skip("pipeline libraries are not available on this GPU or driver"); app.shutdown(); return; }
        gpu::prewarm_program_shaders(p1);
        gpu::prewarm_program_shaders(p2);
        const gpu::GplStats before_bound = gpu::gpl_stats();
        gpu::program_bound(p1);
        const gpu::GplStats d1 = gpl_since(before_bound);
        gpu::program_bound(p2);
        const gpu::GplStats d2 = gpl_since(before_bound);
        std::printf("    covered on, max 1: first queued %llu jobs, total queued %llu, covered %llu\n",
                    static_cast<unsigned long long>(d1.covered_parts_queued), static_cast<unsigned long long>(d2.covered_parts_queued),
                    static_cast<unsigned long long>(d2.prog_bound_covered));
        CHECK_EQ(d1.covered_parts_queued, 1ull);
        CHECK(d1.jobs >= 1ull);
        CHECK_EQ(d2.covered_parts_queued, 1ull);
        CHECK_EQ(d2.jobs, d1.jobs);
        CHECK_EQ(d2.prog_bound_covered, 2ull);
        app.shutdown();
    }
}
