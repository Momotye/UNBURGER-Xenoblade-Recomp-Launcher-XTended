// SPDX-License-Identifier: GPL-3.0-or-later
// Synthetic unit tests for the Xenoblade X Dual-Instance Native Companion Second Screen:
//   - xcxns2_second_screen_shm.h: magic/version, SeqLock snapshots, bulk payload generation &
//     FNV-1a hashing, SPSC command/result rings, map-category classification, and MenuMap pin math.
//   - xcxns2_second_screen_state.h: NSO0 Build ID verification.
//   - xcxns2_second_screen.h: NXRT_XCX_COMPANION_PID detection.
//   - xcxns2_play_defaults.h: F1 toggle/choice metadata (no obsolete second_screen_skin).
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>

#include "test_framework.h"

#include "xcxns2_play_defaults.h"
#include "xcxns2_second_screen.h"
#include "xcxns2_second_screen_shm.h"
#include "xcxns2_second_screen_state.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

NXTEST_GROUP(xcxns2_second_screen)

namespace {

namespace ss = nxrt::games::xcxns2::second_screen;
namespace fs = std::filesystem;

std::unique_ptr<ss::CompanionSharedMemory> make_shm(uint32_t primary_pid = 4242u) {
    auto shm = std::make_unique<ss::CompanionSharedMemory>();
    ss::shm_init(shm.get(), primary_pid);
    return shm;
}

struct EnvGuard {
    std::string name;
    bool had_prev = false;
    std::string prev;

    explicit EnvGuard(const char* n) : name(n) {
#ifdef _WIN32
        char buf[256]{};
        const DWORD len = GetEnvironmentVariableA(n, buf, sizeof buf);
        if (len > 0 && len < sizeof buf) {
            had_prev = true;
            prev.assign(buf, len);
        }
#else
        if (const char* v = std::getenv(n)) {
            had_prev = true;
            prev = v;
        }
#endif
    }
    ~EnvGuard() { set(had_prev ? prev.c_str() : nullptr); }

    void set(const char* val) const {
#ifdef _WIN32
        SetEnvironmentVariableA(name.c_str(), val);
#else
        if (val) {
            setenv(name.c_str(), val, 1);
        } else {
            unsetenv(name.c_str());
        }
#endif
    }
};

struct TempDir {
    fs::path root;

    TempDir() {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        root = fs::temp_directory_path() /
               ("xcx-second-screen-test-" + std::to_string(static_cast<long long>(stamp)));
        fs::create_directories(root);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(root, ec);
    }

    void write_bytes(const fs::path& rel, const void* data, size_t n) const {
        const fs::path p = root / rel;
        fs::create_directories(p.parent_path());
        std::ofstream f(p, std::ios::binary | std::ios::trunc);
        f.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(n));
    }
};

}  // namespace

NXTEST(shm_init_validation_and_naming) {
    CHECK_EQ(ss::companion_shm_name(12345u), std::string("Local\\XCXCompanionMap_v1_12345"));

    auto shm = std::make_unique<ss::CompanionSharedMemory>();
    CHECK(!ss::shm_valid(nullptr));
    CHECK(!ss::shm_valid(shm.get()));

    ss::shm_init(shm.get(), 9001u);
    CHECK(ss::shm_valid(shm.get()));
    CHECK_EQ(shm->primary_pid, 9001u);
    CHECK_EQ(shm->version, ss::kCompanionShmVersion);

    shm->version = ss::kCompanionShmVersion + 1u;
    CHECK(!ss::shm_valid(shm.get()));
}

NXTEST(seqlock_config_telemetry_and_status_round_trips) {
    auto shm = make_shm();

    ss::CompanionWindowConfig cfg_out{};
    ss::CompanionTelemetry tel_out{};
    ss::CompanionStatus st_out{};
    // Unwritten slots (seq == 0) must return false.
    CHECK(!ss::shm_read_config(shm.get(), &cfg_out));
    CHECK(!ss::shm_read_telemetry(shm.get(), &tel_out));
    CHECK(!ss::shm_read_status(shm.get(), &st_out));

    ss::CompanionWindowConfig cfg{};
    cfg.borderless = 1u;
    cfg.noactivate = 0u;
    cfg.monitor = 2;
    cfg.width = 1600;
    cfg.height = 900;
    cfg.fps_cap = 30;
    cfg.primary_hwnd = 0x12345678ULL;
    ss::shm_write_config(shm.get(), cfg);
    CHECK(ss::shm_read_config(shm.get(), &cfg_out));
    CHECK_EQ(cfg_out.borderless, 1u);
    CHECK_EQ(cfg_out.noactivate, 0u);
    CHECK_EQ(cfg_out.monitor, 2);
    CHECK_EQ(cfg_out.width, 1600);
    CHECK_EQ(cfg_out.height, 900);
    CHECK_EQ(cfg_out.fps_cap, 30);
    CHECK_EQ(cfg_out.primary_hwnd, 0x12345678ULL);

    ss::CompanionTelemetry tel{};
    tel.primary_heartbeat_ms = 5555ULL;
    tel.save_epoch = 3u;
    tel.build_verified = 1u;
    tel.mem_ready = 1u;
    tel.have_player = 1u;
    std::snprintf(tel.level_id, sizeof tel.level_id, "ma0101");
    tel.zone_idx = 5;
    tel.target_map_category = static_cast<int32_t>(ss::MapCategory::Mira);
    tel.player_x = 123.5f;
    tel.player_y = 45.25f;
    tel.player_z = -678.75f;
    tel.player_yaw_deg = 92.0f;
    tel.credits = 150000u;
    tel.miranium = 9800u;
    ss::shm_write_telemetry(shm.get(), tel);
    CHECK(ss::shm_read_telemetry(shm.get(), &tel_out));
    CHECK_EQ(tel_out.primary_heartbeat_ms, 5555ULL);
    CHECK_EQ(tel_out.save_epoch, 3u);
    CHECK_EQ(std::string(tel_out.level_id), std::string("ma0101"));
    CHECK_EQ(tel_out.player_x, 123.5f);
    CHECK_EQ(tel_out.player_z, -678.75f);
    CHECK_EQ(tel_out.credits, 150000u);

    ss::CompanionStatus st{};
    st.companion_heartbeat_ms = 7777ULL;
    st.companion_pid = 888u;
    st.booted = 1u;
    st.map_open = 1u;
    st.active_map_category = static_cast<int32_t>(ss::MapCategory::NewLA);
    st.active_map_mode = 2;
    ss::shm_write_status(shm.get(), st);
    CHECK(ss::shm_read_status(shm.get(), &st_out));
    CHECK_EQ(st_out.companion_pid, 888u);
    CHECK_EQ(st_out.map_open, 1u);
    CHECK_EQ(st_out.active_map_category, static_cast<int32_t>(ss::MapCategory::NewLA));
    CHECK_EQ(st_out.active_map_mode, 2);

    // Odd sequence simulates an in-progress writer; reader must reject it as torn.
    shm->telemetry_seq.store(3u, std::memory_order_release);
    CHECK(!ss::shm_read_telemetry(shm.get(), &tel_out));
}

NXTEST(bulk_payload_generation_and_hash_detection) {
    auto shm = make_shm();
    auto payload = std::make_unique<ss::CompanionBulkPayload>();
    auto out = std::make_unique<ss::CompanionBulkPayload>();
    uint64_t got_gen = 0;

    CHECK(!ss::shm_read_bulk_if_newer(shm.get(), 0ULL, out.get(), &got_gen));

    payload->cf_game_flag[0] = 0xAAu;
    payload->cf_game_flag[ss::kCfGameFlagBytes - 1u] = 0x55u;
    payload->fnet_save[4] = 7u;
    payload->probe_counts[12] = 4u;
    payload->probe_present[12] = 1u;
    const uint64_t h1 = ss::fnv1a64(payload->cf_game_flag, ss::kCfGameFlagBytes);
    payload->content_hash = h1;

    const uint64_t gen1 = ss::shm_write_bulk(shm.get(), *payload);
    CHECK_EQ(gen1, 1ULL);
    CHECK(ss::shm_read_bulk_if_newer(shm.get(), 0ULL, out.get(), &got_gen));
    CHECK_EQ(got_gen, 1ULL);
    CHECK_EQ(out->cf_game_flag[0], 0xAAu);
    CHECK_EQ(out->cf_game_flag[ss::kCfGameFlagBytes - 1u], 0x55u);
    CHECK_EQ(out->fnet_save[4], 7u);
    CHECK_EQ(out->probe_counts[12], 4u);
    CHECK_EQ(out->probe_present[12], 1u);

    // Same generation must not re-read.
    CHECK(!ss::shm_read_bulk_if_newer(shm.get(), gen1, out.get(), &got_gen));

    // Mutate one byte and verify hash & generation advance.
    payload->cf_game_flag[128] = 0x01u;
    const uint64_t h2 = ss::fnv1a64(payload->cf_game_flag, ss::kCfGameFlagBytes);
    CHECK(h2 != h1);
    payload->content_hash = h2;
    const uint64_t gen2 = ss::shm_write_bulk(shm.get(), *payload);
    CHECK_EQ(gen2, 2ULL);
    CHECK(ss::shm_read_bulk_if_newer(shm.get(), gen1, out.get(), &got_gen));
    CHECK_EQ(got_gen, 2ULL);
    CHECK_EQ(out->cf_game_flag[128], 0x01u);
}

NXTEST(command_and_result_rings_fifo_and_bounds) {
    auto shm = make_shm();

    // Reject empty/None command.
    CHECK_EQ(ss::shm_push_command(shm.get(), ss::CompanionCmdType::None, 1u, 0u), 0ULL);

    // Fill command ring to capacity; the next push must fail without overwriting.
    for (size_t i = 0; i < ss::kCompanionRingCap; ++i) {
        const uint64_t seq = ss::shm_push_command(
            shm.get(), ss::CompanionCmdType::SkipTravel, static_cast<uint16_t>(100u + i));
        CHECK_EQ(seq, static_cast<uint64_t>(i + 1u));
    }
    CHECK_EQ(ss::shm_push_command(shm.get(), ss::CompanionCmdType::SkipTravel, 999u), 0ULL);

    // Drain in FIFO order.
    ss::CompanionCmd cmd{};
    for (size_t i = 0; i < ss::kCompanionRingCap; ++i) {
        CHECK(ss::shm_pop_command(shm.get(), &cmd));
        CHECK_EQ(cmd.seq, static_cast<uint64_t>(i + 1u));
        CHECK(cmd.type == ss::CompanionCmdType::SkipTravel);
        CHECK_EQ(cmd.arg0, static_cast<uint16_t>(100u + i));
    }
    CHECK(!ss::shm_pop_command(shm.get(), &cmd));

    // Result ring drops oldest entry on overflow so Primary never blocks.
    for (size_t i = 0; i < ss::kCompanionRingCap + 3u; ++i) {
        ss::shm_push_result(shm.get(), static_cast<uint64_t>(i + 1u),
                            ss::CompanionCmdType::InstallProbe, (i % 2u) == 0u,
                            static_cast<uint32_t>(i), "ok");
    }
    ss::CompanionResult res{};
    for (size_t i = 0; i < ss::kCompanionRingCap; ++i) {
        CHECK(ss::shm_pop_result(shm.get(), &res));
        CHECK_EQ(res.cmd_seq, static_cast<uint64_t>(i + 4u));
        CHECK(res.type == ss::CompanionCmdType::InstallProbe);
    }
    CHECK(!ss::shm_pop_result(shm.get(), &res));
}

NXTEST(classify_map_category_covers_all_areas) {
    constexpr auto kMira = static_cast<int32_t>(ss::MapCategory::Mira);
    constexpr auto kNla = static_cast<int32_t>(ss::MapCategory::NewLA);
    constexpr auto kBarracks = static_cast<int32_t>(ss::MapCategory::Barracks);
    constexpr auto kVolitaris = static_cast<int32_t>(ss::MapCategory::Volitaris);
    constexpr auto kUnknown = static_cast<int32_t>(ss::MapCategory::Unknown);

    CHECK_EQ(ss::classify_map_category("ma0101", 2, 0u), kMira);
    CHECK_EQ(ss::classify_map_category("ma0101", 4, 0u), kMira);
    CHECK_EQ(ss::classify_map_category("ma0101", 5, 0u), kMira);
    CHECK_EQ(ss::classify_map_category("ma0101", 6, 0u), kMira);
    CHECK_EQ(ss::classify_map_category("ma0101", 7, 0u), kMira);
    CHECK_EQ(ss::classify_map_category("ma0101", 0, 0u), kMira);

    CHECK_EQ(ss::classify_map_category("ma0101", 3, 0u), kNla);
    CHECK_EQ(ss::classify_map_category("ma0101", 13, 0u), kNla);
    CHECK_EQ(ss::classify_map_category("ma0101", 14, 0u), kNla);
    CHECK_EQ(ss::classify_map_category("ma0101", 15, 0u), kNla);
    CHECK_EQ(ss::classify_map_category("ma0101", 16, 0u), kNla);

    CHECK_EQ(ss::classify_map_category("ma0301", 0, 0u), kBarracks);
    CHECK_EQ(ss::classify_map_category("ma0101", 10, 0u), kBarracks);

    CHECK_EQ(ss::classify_map_category("ma2101", 0, 0u), kVolitaris);
    CHECK_EQ(ss::classify_map_category("ma2201", 0, 0u), kVolitaris);
    CHECK_EQ(ss::classify_map_category("ma0101", 21, 0u), kVolitaris);
    CHECK_EQ(ss::classify_map_category("ma0101", 24, 0u), kVolitaris);

    CHECK_EQ(ss::classify_map_category("ma9901", 0, 0u), kUnknown);
    CHECK_EQ(ss::classify_map_category(nullptr, -1, 0u), kUnknown);
}

NXTEST(compute_menu_map_pin_coords_affine_and_safety) {
    ss::MenuMapPinCoords c{};
    // Center of world maps directly to center of map span.
    CHECK(ss::compute_menu_map_pin_coords(100.f, -50.f, 1000.f, 800.f, 2000.f, 1600.f,
                                          100.f, -50.f, 1000.f, 800.f, &c));
    CHECK(std::fabs(c.map_x - 500.f) < 1e-4f);
    CHECK(std::fabs(c.map_y - 400.f) < 1e-4f);
    CHECK(std::fabs(c.norm_x - 0.5f) < 1e-4f);
    CHECK(std::fabs(c.norm_y - 0.5f) < 1e-4f);

    // Quarter offset (+500, -400).
    CHECK(ss::compute_menu_map_pin_coords(600.f, -450.f, 1000.f, 800.f, 2000.f, 1600.f,
                                          100.f, -50.f, 1000.f, 800.f, &c));
    CHECK(std::fabs(c.map_x - 750.f) < 1e-4f);
    CHECK(std::fabs(c.map_y - 200.f) < 1e-4f);
    CHECK(std::fabs(c.norm_x - 0.75f) < 1e-4f);
    CHECK(std::fabs(c.norm_y - 0.25f) < 1e-4f);

    // Reject null output, zero spans, and non-finite inputs.
    CHECK(!ss::compute_menu_map_pin_coords(0.f, 0.f, 1000.f, 800.f, 2000.f, 1600.f, 0.f, 0.f, 1.f, 1.f, nullptr));
    CHECK(!ss::compute_menu_map_pin_coords(0.f, 0.f, 1000.f, 800.f, 0.f, 1600.f, 0.f, 0.f, 1.f, 1.f, &c));
    CHECK(!ss::compute_menu_map_pin_coords(NAN, 0.f, 1000.f, 800.f, 2000.f, 1600.f, 0.f, 0.f, 1.f, 1.f, &c));
    CHECK(!ss::compute_menu_map_pin_coords(0.f, INFINITY, 1000.f, 800.f, 2000.f, 1600.f, 0.f, 0.f, 1.f, 1.f, &c));
}

NXTEST(verify_main_build_id_accepts_only_switch2_de_200) {
    TempDir dir;
    CHECK(!ss::verify_main_build_id(nullptr));
    CHECK(!ss::verify_main_build_id(dir.root.string().c_str()));

    std::array<uint8_t, 0x60> header{};
    std::memcpy(header.data(), "NSO0", 4);
    const uint8_t build_id[20] = {
        0xCE, 0xCD, 0x40, 0x49, 0x55, 0x03, 0x5A, 0x51, 0x74, 0x7C,
        0x74, 0x6C, 0xFA, 0x65, 0x2E, 0x10, 0xD3, 0xEB, 0xBB, 0xB2,
    };
    std::memcpy(header.data() + 0x40, build_id, sizeof build_id);
    dir.write_bytes("exefs/main", header.data(), header.size());
    CHECK(ss::verify_main_build_id((dir.root / "exefs").string().c_str()));

    // Mutate one byte of the Build ID -> must reject.
    header[0x40] ^= 0xFFu;
    dir.write_bytes("exefs/main", header.data(), header.size());
    CHECK(!ss::verify_main_build_id((dir.root / "exefs").string().c_str()));
}

NXTEST(companion_pid_env_detection) {
    EnvGuard guard("NXRT_XCX_COMPANION_PID");

    guard.set(nullptr);
    CHECK(!ss::is_companion_process());
    CHECK_EQ(ss::companion_primary_pid(), 0u);

#ifdef _WIN32
    guard.set("invalid");
    CHECK(!ss::is_companion_process());
    CHECK_EQ(ss::companion_primary_pid(), 0u);

    guard.set("0");
    CHECK(!ss::is_companion_process());
    CHECK_EQ(ss::companion_primary_pid(), 0u);

    guard.set("48151");
    CHECK(ss::is_companion_process());
    CHECK_EQ(ss::companion_primary_pid(), 48151u);
#endif
}

NXTEST(play_defaults_expose_companion_second_screen_controls) {
    const auto& defaults = nxrt::games::xcxns2::play_defaults();
    bool saw_toggle = false;
    for (unsigned i = 0; i < defaults.toggle_count; ++i) {
        if (std::string(defaults.toggles[i].id) == "second_screen") {
            saw_toggle = true;
            CHECK(defaults.toggles[i].section && std::string(defaults.toggles[i].section) == "xcx");
            CHECK(defaults.toggles[i].key && std::string(defaults.toggles[i].key) == "second_screen");
            CHECK(defaults.toggles[i].draw_custom != nullptr);
        }
    }
    CHECK(saw_toggle);

    bool saw_mode = false;
    bool saw_monitor = false;
    bool saw_skin = false;
    for (unsigned i = 0; i < defaults.choice_count; ++i) {
        const std::string id(defaults.choices[i].id);
        if (id == "second_screen_mode") saw_mode = true;
        if (id == "second_screen_monitor") saw_monitor = true;
        if (id == "second_screen_skin") saw_skin = true;
    }
    CHECK(saw_mode);
    CHECK(saw_monitor);
    CHECK(!saw_skin);
}
