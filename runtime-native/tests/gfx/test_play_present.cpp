// SPDX-License-Identifier: GPL-3.0-or-later
// Play mode present-mode resolution and the F1 VSync switch (play_present.h, play_config.cpp, play.cpp).
#include <SDL3/SDL.h>

#ifdef _WIN32
#include <windows.h>
#else
#include "nxrt/win_compat.h"
#endif

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>

#include "nxrt/config.h"
#include "nxrt/game.h"
#include "nxrt/hooks.h"
#include "nxrt/platform.h"
#include "nxrt/play.h"
#include "play/play_game.h"
#include "play/play_present.h"
#include "play/play_types.h"
#include "test_framework.h"

NXTEST_GROUP(play_present)

namespace {

namespace play = nxrt::play;
namespace gfx = nxrt::gfx;

constexpr uint64_t kBase = 0x5B00000000ull;
constexpr uint64_t kUpdate = 0x3c81c8;

const play::GamePlay kTestGamePlay = [] {
    play::GamePlay g;
    g.frame_update = kUpdate;
    return g;
}();
const nxrt::game::Info kTestGame = [] {
    nxrt::game::Info i;
    i.id = "play-present-test";
    i.main_base = kBase;
    i.play = &kTestGamePlay;
    return i;
}();
const play::GamePlay kFixedConsoleGamePlay = [] {
    play::GamePlay g;
    g.frame_update = kUpdate;
    g.fixed_render_resolution = true;
    g.fixed_render_resolution_console = true;
    return g;
}();
const nxrt::game::Info kFixedConsoleGame = [] {
    nxrt::game::Info i;
    i.id = "play-fixed-console-test";
    i.main_base = kBase;
    i.play = &kFixedConsoleGamePlay;
    return i;
}();
const play::GamePlay kOwnLimitGamePlay = [] {
    play::GamePlay g;
    g.steps_at_frame_limit = true;
    return g;
}();
const nxrt::game::Info kOwnLimitGame = [] {
    nxrt::game::Info i;
    i.id = "play-own-limit-test";
    i.main_base = kBase;
    i.play = &kOwnLimitGamePlay;
    return i;
}();

play::DisplaySettings display(bool vsync, int fps_cap, bool explicit_choice) {
    play::DisplaySettings d;
    d.vsync = vsync;
    d.fps_cap = fps_cap;
    d.vsync_explicit = explicit_choice;
    return d;
}

play::PresentModeConfig config(const char* mode, bool env = false) {
    play::PresentModeConfig c;
    gfx::PresentMode pm = gfx::PresentMode::Fifo;
    if (mode && *mode && gfx::parse_present_mode(mode, &pm)) {
        c.configured = true;
        c.mode = pm;
        c.env_override = env;
    }
    return c;
}

std::string read_file(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

struct Dir {
    std::filesystem::path path;
    explicit Dir(const char* name) {
        path = std::filesystem::temp_directory_path() / ("nxrt_play_present_" + std::string(name));
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
        std::filesystem::create_directories(path, ec);
    }
    ~Dir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
    std::string controls() const { return (path / "controls.ini").string(); }
    std::string nxrt() const { return (path / "nxrt.ini").string(); }
    void write_controls(const std::string& text) const { std::ofstream(path / "controls.ini", std::ios::trunc) << text; }
    void write_nxrt(const std::string& text) const { std::ofstream(path / "nxrt.ini", std::ios::trunc) << text; }
};

int run_saved(const std::string& dir, const std::string& nxrt_text, const std::string& controls_text, const char* want) {
    const std::filesystem::path p(dir);
    std::filesystem::create_directories(p);
    std::ofstream(p / "controls.ini", std::ios::trunc) << controls_text;
    nxrt::config_clear();
    nxrt::config_load_string(nxrt_text.c_str());
    nxrt::config_set("play", "controls", (p / "controls.ini").string().c_str());
    nxrt::game::set_current(&kTestGame);
    play::load();
    const play::DisplayConfig d = play::display();
    if (gfx::present_mode_name(d.present_mode) != std::string(want)) {
        std::fprintf(stderr, "saved present_mode=%s want=%s\n", gfx::present_mode_name(d.present_mode), want);
        return 11;
    }
    if (read_file(p / "controls.ini") != controls_text) {
        std::fprintf(stderr, "loading a saved controls.ini rewrote the file\n");
        return 12;
    }
    return 0;
}

int run_toggle(const std::string& dir, const std::string& initial_vsync, const std::string& script, const char* want_mode,
               const char* want_vsync, int frames) {
    const std::filesystem::path p(dir);
    std::filesystem::create_directories(p);
    if (!std::filesystem::exists(p / "controls.ini")) {
        const std::string controls = "[meta]\ndefaults_rev = 3\n[display]\nvsync = " + initial_vsync + "\n";
        std::ofstream(p / "controls.ini", std::ios::trunc) << controls;
    }
    nxrt::config_clear();
    nxrt::config_load_string("[gfx]\npresent_mode = fifo\n");
    nxrt::config_set("play", "controls", (p / "controls.ini").string().c_str());
    nxrt::config_set("play", "selftest", script.c_str());
    nxrt::config_set("play", "game_base", "0x5B00000000");
    _putenv_s("SDL_VIDEO_DRIVER", "offscreen");
    SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "offscreen");
    if (!nxrt::platform::init()) return 20;
    nxrt::game::set_current(&kTestGame);
    play::load();
    play::StartOptions o;
    o.overlay = false;
    o.window = false;
    if (!play::start(o)) {
        nxrt::platform::shutdown();
        return 21;
    }
    for (int i = 0; i < frames; ++i) {
        ::Ctx c{};
        nx_hook_entry(&c, kBase + kUpdate);
    }
    const play::DisplayConfig d = play::display();
    bool ok = std::string(gfx::present_mode_name(d.present_mode)) == want_mode;
    if (!ok) std::fprintf(stderr, "live present_mode=%s want=%s\n", gfx::present_mode_name(d.present_mode), want_mode);
    const std::string text = read_file(p / "controls.ini");
    const std::string want_vs = std::string("vsync = ") + want_vsync + "\n";
    if (text.find(want_vs) == std::string::npos || text.find("vsync_explicit = 1") == std::string::npos) {
        std::fprintf(stderr, "saved controls.ini lacks %s + vsync_explicit = 1:\n%s\n", want_vs.c_str(), text.c_str());
        ok = false;
    }
    play::stop();
    nxrt::platform::shutdown();
    return ok ? 0 : 22;
}

int run_file_toggle(const std::string& dir, const char* script, const char* want_mode, const char* want_vsync, int frames) {
    const std::filesystem::path p(dir);
    const std::filesystem::path nxrt_path = p / "nxrt.ini", controls_path = p / "controls.ini";
    const std::string nxrt_before = read_file(nxrt_path);
    nxrt::config_clear();
    if (!nxrt::config_load_file(nxrt_path.string().c_str())) return 30;
    nxrt::config_set("play", "controls", controls_path.string().c_str());
    nxrt::config_set("play", "selftest", script);
    nxrt::config_set("play", "game_base", "0x5B00000000");
    _putenv_s("SDL_VIDEO_DRIVER", "offscreen");
    SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "offscreen");
    if (!nxrt::platform::init()) return 20;
    nxrt::game::set_current(&kTestGame);
    play::load();
    if (read_file(nxrt_path) != nxrt_before) return 31;   // loading settings does not rewrite nxrt.ini
    play::StartOptions o;
    o.overlay = false;
    o.window = false;
    if (!play::start(o)) {
        nxrt::platform::shutdown();
        return 21;
    }
    for (int i = 0; i < frames; ++i) {
        ::Ctx c{};
        nx_hook_entry(&c, kBase + kUpdate);
    }
    const play::DisplayConfig d = play::display();
    bool ok = std::string(gfx::present_mode_name(d.present_mode)) == want_mode;
    const std::string text = read_file(controls_path);
    const std::string want_vs = std::string("vsync = ") + want_vsync + "\n";
    if (text.find(want_vs) == std::string::npos || text.find("vsync_explicit = 1") == std::string::npos) ok = false;
    if (read_file(nxrt_path) != nxrt_before) ok = false;   // a saved F1 VSync change does not rewrite the launcher key
    play::stop();
    nxrt::platform::shutdown();
    return ok ? 0 : 22;
}

int run_fixed_console_unrelated_apply(const std::string& dir) {
    const std::filesystem::path p(dir);
    std::filesystem::create_directories(p);
    std::ofstream(p / "controls.ini", std::ios::trunc) << "[meta]\ndefaults_rev = 3\n[display]\nvsync = 1\n";
    nxrt::config_clear();
    nxrt::config_load_string("[gfx]\npresent_mode = fifo\n[upscale]\nrender_quality = console\n");
    nxrt::config_set("play", "controls", (p / "controls.ini").string().c_str());
    nxrt::config_set("play", "selftest", "set:vsync=0,wait:1");
    nxrt::config_set("play", "game_base", "0x5B00000000");
    _putenv_s("SDL_VIDEO_DRIVER", "offscreen");
    SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "offscreen");
    if (!nxrt::platform::init()) return 20;
    nxrt::game::set_current(&kFixedConsoleGame);
    play::load();
    if (play::hydrate_game3d_from_config().res_preset != 5) {
        nxrt::platform::shutdown();
        return 23;
    }
    play::StartOptions o;
    o.overlay = false;
    o.window = false;
    if (!play::start(o)) {
        nxrt::platform::shutdown();
        return 21;
    }
    for (int i = 0; i < 45; ++i) {
        ::Ctx c{};
        nx_hook_entry(&c, kBase + kUpdate);
    }
    const std::string controls = read_file(p / "controls.ini");
    const bool applied = controls.find("vsync = 0\n") != std::string::npos;
    const bool kept = nxrt::config_get_str("upscale", "render_quality", "") == "console" &&
                      play::hydrate_game3d_from_config().res_preset == 5;
    play::stop();
    nxrt::platform::shutdown();
    return applied && kept ? 0 : 24;
}

int run_own_limit(const std::string& dir, const std::string& scenario, const char* want_mode, const char* want_hz) {
    const std::filesystem::path p(dir);
    std::filesystem::create_directories(p);
    std::string controls = "[meta]\ndefaults_rev = 4\n[display]\nvsync = 1\nvsync_explicit = 1\n";
    if (scenario == "auto") controls += "fps_limit = auto\n";
    else if (scenario == "zero") controls += "fps_limit = 0\n";
    else if (scenario == "120") controls += "fps_limit = 120\n";
    else if (scenario == "360") controls += "fps_limit = 360\n";
    else if (scenario == "30") controls += "fps_limit = 30\n";
    else return 2;
    std::ofstream(p / "controls.ini", std::ios::trunc) << controls;
    nxrt::config_clear();
    nxrt::config_load_string("");
    nxrt::config_set("play", "controls", (p / "controls.ini").string().c_str());
    nxrt::game::set_current(&kOwnLimitGame);
    play::load();
    const play::DisplayConfig d = play::display();
    if (gfx::present_mode_name(d.present_mode) != std::string(want_mode)) return 11;
    const double want = std::atof(want_hz);
    if (std::fabs(play::limiter()->target_fps() - want) > 1e-6) return 12;
    if (std::fabs(nxrt::present_interval_hz_override() - want) > 1e-6) return 13;
    return 0;
}

int run_file_load(const std::string& dir, const char* want_mode) {
    const std::filesystem::path p(dir);
    const std::filesystem::path nxrt_path = p / "nxrt.ini", controls_path = p / "controls.ini";
    const std::string nxrt_before = read_file(nxrt_path), controls_before = read_file(controls_path);
    nxrt::config_clear();
    if (!nxrt::config_load_file(nxrt_path.string().c_str())) return 30;
    nxrt::config_set("play", "controls", controls_path.string().c_str());
    nxrt::game::set_current(&kTestGame);
    play::load();
    if (gfx::present_mode_name(play::display().present_mode) != std::string(want_mode)) return 11;
    if (read_file(nxrt_path) != nxrt_before || read_file(controls_path) != controls_before) return 12;
    // An F1 save of another [gfx] key keeps the launcher present_mode value in the file.
    std::string err;
    if (!nxrt::config_write("gfx", "window_width", "1280", &err)) return 13;
    const std::string nxrt_after = read_file(nxrt_path);
    if (nxrt_after.find("present_mode = fifo") == std::string::npos ||
        nxrt_after.find("window_width = 1280") == std::string::npos)
        return 14;
    return 0;
}

std::string exe_path() {
    char exe[MAX_PATH] = {};
    GetModuleFileNameA(nullptr, exe, MAX_PATH);
    return exe;
}

int run_child(const char* name, const std::string& args) {
    std::string cmd = "\"" + exe_path() + "\" --child " + name + " " + args;
    return std::system(cmd.c_str());
}

}  // namespace

// A title whose logic step follows the frame limit keeps the stock 60 fps for auto, 0 and invalid caps. An explicit
// 30..240 rate needs the title's verified high-rate hooks; without them every requested rate falls back to 60.
NXTEST(steps_at_frame_limit_requires_explicit_rate_and_ready_hooks) {
    CHECK(play::resolve_steps_at_frame_limit_hz(-1, false) == 60.0);   // auto
    CHECK(play::resolve_steps_at_frame_limit_hz(0, false) == 60.0);    // legacy unlimited
    CHECK(play::resolve_steps_at_frame_limit_hz(60, false) == 60.0);
    CHECK(play::resolve_steps_at_frame_limit_hz(30, false) == 60.0);
    CHECK(play::resolve_steps_at_frame_limit_hz(120, false) == 60.0);
    CHECK(play::resolve_steps_at_frame_limit_hz(144, false) == 60.0);
    CHECK(play::resolve_steps_at_frame_limit_hz(240, false) == 60.0);
    CHECK(play::resolve_steps_at_frame_limit_hz(29, true) == 60.0);
    CHECK(play::resolve_steps_at_frame_limit_hz(360, true) == 60.0);
    CHECK(play::resolve_steps_at_frame_limit_hz(1000, true) == 60.0);
    CHECK(play::resolve_steps_at_frame_limit_hz(-5, true) == 60.0);
    CHECK(play::resolve_steps_at_frame_limit_hz(30, true) == 30.0);
    CHECK(play::resolve_steps_at_frame_limit_hz(60, true) == 60.0);
    CHECK(play::resolve_steps_at_frame_limit_hz(120, true) == 120.0);
    CHECK(play::resolve_steps_at_frame_limit_hz(144, true) == 144.0);
    CHECK(play::resolve_steps_at_frame_limit_hz(240, true) == 240.0);
}

// The resolution matrix: a saved launcher mode wins until F1 changed VSync; the environment always wins; after an
// explicit F1 choice the on/off state decides with mailbox and fifo_relaxed preserved.
NXTEST(legacy_saved_mode_wins_until_f1_changes_vsync) {
    // Saved launcher modes with a controls.ini whose default vsync is 0.
    CHECK(play::resolve_present_mode(display(false, -1, false), config("fifo")) == gfx::PresentMode::Fifo);
    CHECK(play::resolve_present_mode(display(false, -1, false), config("mailbox")) == gfx::PresentMode::Mailbox);
    CHECK(play::resolve_present_mode(display(false, -1, false), config("fifo_relaxed")) == gfx::PresentMode::FifoRelaxed);
    CHECK(play::resolve_present_mode(display(false, -1, false), config("immediate")) == gfx::PresentMode::Immediate);
    // No launcher key: the old vsync / frame-cap fallback is unchanged.
    CHECK(play::resolve_present_mode(display(false, -1, false), config("")) == gfx::PresentMode::Immediate);
    CHECK(play::resolve_present_mode(display(true, 60, false), config("")) == gfx::PresentMode::Fifo);
    CHECK(play::resolve_present_mode(display(true, 0, false), config("")) == gfx::PresentMode::Mailbox);
}

NXTEST(explicit_f1_vsync_off_and_on) {
    // Explicit off: immediate, except an explicit mailbox selection stays mailbox.
    CHECK(play::resolve_present_mode(display(false, -1, true), config("fifo")) == gfx::PresentMode::Immediate);
    CHECK(play::resolve_present_mode(display(false, -1, true), config("fifo_relaxed")) == gfx::PresentMode::Immediate);
    CHECK(play::resolve_present_mode(display(false, -1, true), config("immediate")) == gfx::PresentMode::Immediate);
    CHECK(play::resolve_present_mode(display(false, -1, true), config("mailbox")) == gfx::PresentMode::Mailbox);
    CHECK(play::resolve_present_mode(display(false, 0, true), config("fifo")) == gfx::PresentMode::Immediate);
    // Explicit on: FIFO, or mailbox with fps_limit = 0; explicit mailbox / fifo_relaxed stay; explicit immediate is overridden.
    CHECK(play::resolve_present_mode(display(true, 60, true), config("fifo")) == gfx::PresentMode::Fifo);
    CHECK(play::resolve_present_mode(display(true, 0, true), config("fifo")) == gfx::PresentMode::Fifo);
    CHECK(play::resolve_present_mode(display(true, 0, true), config("")) == gfx::PresentMode::Mailbox);
    CHECK(play::resolve_present_mode(display(true, 60, true), config("mailbox")) == gfx::PresentMode::Mailbox);
    CHECK(play::resolve_present_mode(display(true, 60, true), config("fifo_relaxed")) == gfx::PresentMode::FifoRelaxed);
    CHECK(play::resolve_present_mode(display(true, 60, true), config("immediate")) == gfx::PresentMode::Fifo);
    CHECK(play::resolve_present_mode(display(true, 0, true), config("immediate")) == gfx::PresentMode::Mailbox);
}

NXTEST(environment_override_wins) {
    CHECK(play::resolve_present_mode(display(false, -1, true), config("immediate", true)) == gfx::PresentMode::Immediate);
    CHECK(play::resolve_present_mode(display(true, 0, true), config("fifo_relaxed", true)) == gfx::PresentMode::FifoRelaxed);
    CHECK(play::resolve_present_mode(display(false, -1, false), config("mailbox", true)) == gfx::PresentMode::Mailbox);
    // An invalid environment value is not a configured mode: the normal fallback applies.
    play::PresentModeConfig invalid;
    invalid.env_override = false;
    CHECK(play::resolve_present_mode(display(true, 60, true), invalid) == gfx::PresentMode::Fifo);
}

NXTEST(saved_configs_load_and_display_without_rewriting) {
    Dir d("saved");
    CHECK_EQ(run_child("play_present_saved", "\"" + d.path.string() + "\" legacy_fifo"), 0);
    CHECK_EQ(run_child("play_present_saved", "\"" + d.path.string() + "\" legacy_mailbox"), 0);
    CHECK_EQ(run_child("play_present_saved", "\"" + d.path.string() + "\" legacy_relaxed"), 0);
    CHECK_EQ(run_child("play_present_saved", "\"" + d.path.string() + "\" explicit_off_fifo"), 0);
    CHECK_EQ(run_child("play_present_saved", "\"" + d.path.string() + "\" explicit_on_mailbox"), 0);
}

NXTEST(f1_vsync_change_saves_and_applies_live_then_survives_restart) {
    Dir d("toggle");
    // The F1 page's Apply path (Host::apply -> apply_pending_settings) runs at the frame boundary, driven by the
    // self-test host which calls the same Host methods as the settings page. Starting from a saved state with
    // vsync = 1 in controls.ini and launcher fifo: switching off saves the explicit choice and changes the mode.
    CHECK_EQ(run_child("play_present_toggle", "\"" + d.path.string() + "\" 1 set:vsync=0,wait:1 immediate 0 45"), 0);
    // Restart: the same directory now starts in Immediate from the saved controls.ini without a rewrite.
    CHECK_EQ(run_child("play_present_saved",
                       "\"" + d.path.string() + "\" explicit_off_fifo"), 0);
    // And switching back on from that saved explicit-off file returns to FIFO and stays explicit.
    CHECK_EQ(run_child("play_present_toggle", "\"" + d.path.string() + "\" 0 set:vsync=1,wait:1 fifo 1 45"), 0);
}

NXTEST_CHILD(play_present_saved) {
    if (argc < 2) return 2;
    const std::string dir = argv[0], which = argv[1];
    if (which == "legacy_fifo") return run_saved(dir, "[gfx]\npresent_mode = fifo\n", "[meta]\ndefaults_rev = 3\n[display]\nvsync = 0\n", "fifo");
    if (which == "legacy_mailbox") return run_saved(dir, "[gfx]\npresent_mode = mailbox\n", "[meta]\ndefaults_rev = 3\n[display]\nvsync = 0\n", "mailbox");
    if (which == "legacy_relaxed") return run_saved(dir, "[gfx]\npresent_mode = fifo_relaxed\n", "[meta]\ndefaults_rev = 3\n[display]\nvsync = 0\n", "fifo_relaxed");
    if (which == "explicit_off_fifo") return run_saved(dir, "[gfx]\npresent_mode = fifo\n",
                                                        "[meta]\ndefaults_rev = 3\n[display]\nvsync = 0\nvsync_explicit = 1\n", "immediate");
    if (which == "explicit_on_mailbox") return run_saved(dir, "[gfx]\npresent_mode = mailbox\n",
                                                          "[meta]\ndefaults_rev = 3\n[display]\nvsync = 1\nvsync_explicit = 1\n", "mailbox");
    return 3;
}

NXTEST(own_limit_title_defaults_60_and_does_not_use_mailbox_for_zero) {
    Dir d("own_limit");
    CHECK_EQ(run_child("play_present_own_limit", "\"" + d.path.string() + "\" auto fifo 60"), 0);
    CHECK_EQ(run_child("play_present_own_limit", "\"" + d.path.string() + "\" zero fifo 60"), 0);
    CHECK_EQ(run_child("play_present_own_limit", "\"" + d.path.string() + "\" 120 fifo 60"), 0);   // hooks not ready
    CHECK_EQ(run_child("play_present_own_limit", "\"" + d.path.string() + "\" 360 fifo 60"), 0);   // invalid cap
    CHECK_EQ(run_child("play_present_own_limit", "\"" + d.path.string() + "\" 30 fifo 60"), 0);    // 30 needs the hooks
}

NXTEST(f1_vsync_change_preserves_launcher_present_mode_file) {
    Dir d("launcher_file");
    d.write_nxrt("[gfx]\npresent_mode = fifo\n");
    d.write_controls("[meta]\ndefaults_rev = 3\n[display]\nvsync = 1\n");
    CHECK_EQ(run_child("play_present_file_toggle", "\"" + d.path.string() + "\" set:vsync=0,wait:1 immediate 0 45"), 0);
    CHECK_EQ(run_child("play_present_file_toggle", "\"" + d.path.string() + "\" set:vsync=1,wait:1 fifo 1 45"), 0);
}

// A fixed-scene title that supports console mode keeps its saved console preset through hydration and an unrelated F1
// apply (VSync change) without rewriting [upscale] render_quality to native.
NXTEST(fixed_scene_console_survives_an_unrelated_f1_apply) {
    Dir d("fixed_console");
    const std::string cmd = "\"" + d.path.string() + "\"";
    CHECK_EQ(run_child("play_present_fixed_console", cmd), 0);
}

NXTEST(launcher_present_mode_survives_load_and_other_gfx_writes) {
    Dir d("launcher_reload");
    d.write_nxrt("[gfx]\npresent_mode = fifo\n");
    d.write_controls("[meta]\ndefaults_rev = 3\n[display]\nvsync = 0\nvsync_explicit = 1\n");
    CHECK_EQ(run_child("play_present_file_load", "\"" + d.path.string() + "\" immediate"), 0);
}

NXTEST_CHILD(play_present_fixed_console) {
    if (argc < 1) return 2;
    return run_fixed_console_unrelated_apply(argv[0]);
}

NXTEST_CHILD(play_present_own_limit) {
    if (argc < 4) return 2;
    return run_own_limit(argv[0], argv[1], argv[2], argv[3]);
}

NXTEST_CHILD(play_present_toggle) {
    if (argc < 6) return 2;
    return run_toggle(argv[0], argv[1], argv[2], argv[3], argv[4], std::atoi(argv[5]));
}

NXTEST_CHILD(play_present_file_toggle) {
    if (argc < 5) return 2;
    return run_file_toggle(argv[0], argv[1], argv[2], argv[3], std::atoi(argv[4]));
}

NXTEST_CHILD(play_present_file_load) {
    if (argc < 2) return 2;
    return run_file_load(argv[0], argv[1]);
}
