// SPDX-License-Identifier: GPL-3.0-or-later
// Play mode settings page (src/gfx/play/play_ui.cpp) drawn headless: ImGui without a renderer or platform backend, a few frames
// at a time, against a fake host. The category bar is stepped with the gamepad's R1 key, the same way the page is navigated in play.
#include "test_framework.h"

#ifdef _WIN32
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
#include <iterator>
#include <string>
#include <vector>

#include "imgui.h"
#include "imgui_internal.h"
#include "nxrt/config.h"
#include "nxrt/game.h"
#include "nxrt/input_source.h"
#include "nvn/nvn_xb3_shaders.h"
#include "play/play_ui.h"

NXTEST_GROUP(play_ui)

namespace {

namespace play = nxrt::play;
namespace hid = nxrt::hid;

// Records what the page asks of the host and answers from fields the test sets.
class FakeHost final : public play::UiHost {
public:
    play::Settings settings_ = play::default_settings();
    play::LiveStatus status_;
    std::vector<play::InputId> queued;   // capture results, handed out one per poll
    bool capturing_ = false;
    int applies = 0, begins = 0, cancels = 0;
    play::Settings last_applied;

    play::Settings settings() const override { return settings_; }
    play::Settings factory() const override { return play::default_settings(); }
    void apply(const play::Settings& s) override {
        applies++;
        last_applied = s;
    }
    play::LiveStatus status() const override { return status_; }
    std::string settings_path() const override { return "test_settings.ini"; }
    void begin_capture() override {
        begins++;
        capturing_ = true;
    }
    bool capturing() const override { return capturing_; }
    bool capture_result(play::InputId* out) override {
        if (queued.empty()) return false;
        *out = queued.front();
        queued.erase(queued.begin());
        capturing_ = false;
        return true;
    }
    void cancel_capture() override {
        cancels++;
        capturing_ = false;
    }
};

// One ImGui context without a backend. ImGui 1.92 without RendererHasTextures builds the font atlas on request, so it is built here.
struct Headless {
    Headless() {
        IMGUI_CHECKVERSION();
        ImGui::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.DisplaySize = ImVec2(1280, 720);
        io.DeltaTime = 1.0f / 60.0f;
        io.IniFilename = nullptr;   // no imgui.ini in the working directory
        io.LogFilename = nullptr;
        // The page's category bar reads the gamepad's L1/R1 keys; ImGui drops gamepad key state unless the backend says it has one.
        io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
        unsigned char* px = nullptr;
        int w = 0, h = 0;
        io.Fonts->GetTexDataAsRGBA32(&px, &w, &h);
    }
    ~Headless() { ImGui::DestroyContext(); }
};

// Draws n frames of the Controls window with the settings page inside it.
void run_frames(play::UiHost& host, int n) {
    for (int i = 0; i < n; ++i) {
        ImGui::NewFrame();
        ImGui::SetNextWindowSize(ImVec2(640, 720), ImGuiCond_FirstUseEver);
        if (ImGui::Begin("Controls")) play::draw_settings_page(host);
        ImGui::End();
        ImGui::Render();
    }
}

// Draws every category: one frame so the page has loaded, then the gamepad's R1 opens each of the six tabs in turn. The page reports
// the tab it shows through settings_page_tab(); every tab must have drawn during the walk.
bool draw_all_tabs(play::UiHost& host) {
    bool ok = true;
    run_frames(host, 1);
    const int start = play::settings_page_tab();
    for (int i = 1; i <= 6; ++i) {
        ImGuiIO& io = ImGui::GetIO();
        io.AddKeyEvent(ImGuiKey_GamepadR1, true);
        run_frames(host, 1);
        io.AddKeyEvent(ImGuiKey_GamepadR1, false);
        run_frames(host, 1);
        const int want = (start + i) % 6;
        const int got = play::settings_page_tab();
        if (got != want) {
            std::printf("    tab did not open: %d (wanted %d)\n", got, want);
            ok = false;
        }
    }
    return ok;
}

struct ScopedTitle {
    const nxrt::game::Info* previous = nxrt::game::current();
    nxrt::game::Info info;
    ScopedTitle(const char* id, const char* version, uint64_t program_id) {
        info.id = id;
        info.version = version;
        info.program_id = program_id;
        nxrt::game::set_current(&info);
    }
    ~ScopedTitle() { nxrt::game::set_current(previous); }
};

struct FixConfigGuard {
    std::string ao, shadow;
    FixConfigGuard()
        : ao(nxrt::config_get_str("nvn", "xb3_ao_grid_fix", "0")),
          shadow(nxrt::config_get_str("nvn", "xb3_shadow_edge_fix", "0")) {
        nxrt::nvn::be::xb3_shader_fix_session_reset();
    }
    ~FixConfigGuard() {
        nxrt::nvn::be::xb3_shader_fix_session_reset();
        nxrt::config_set("nvn", "xb3_ao_grid_fix", ao.c_str());
        nxrt::config_set("nvn", "xb3_shadow_edge_fix", shadow.c_str());
    }
};

struct EnvVarGuard {
    std::string name, previous;
    bool had_previous = false;
    EnvVarGuard(const char* n, const char* value) : name(n) {
        const char* old = std::getenv(n);
        if (old) {
            had_previous = true;
            previous = old;
        }
        _putenv_s(name.c_str(), value);
    }
    ~EnvVarGuard() { _putenv_s(name.c_str(), had_previous ? previous.c_str() : ""); }
};

struct TempIni {
    std::filesystem::path root, path;
    bool ok = false;
    TempIni() {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        root = std::filesystem::temp_directory_path() /
               ("nxrt_play_ui_" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(stamp));
        path = root / "nxrt.ini";
        std::error_code ec;
        std::filesystem::create_directories(root, ec);
        ok = !ec;
    }
    ~TempIni() {
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
    }
};

}  // namespace

NXTEST(default_settings_draw_20_frames) {
    Headless ui;
    FakeHost host;
    run_frames(host, 20);
    CHECK_EQ(host.applies, 0);   // drawing never applies by itself
    CHECK_EQ(host.begins, 0);
}

NXTEST(vrr_cap_bounds_xc3_and_keeps_the_shared_formula) {
    CHECK_EQ(play::vrr_cap_choice(0.0, true), 0);
    CHECK_EQ(play::vrr_cap_choice(-60.0, false), 0);
    CHECK_EQ(play::vrr_cap_choice(60.0, false), 57);
    CHECK_EQ(play::vrr_cap_choice(360.0, false), 324);
    CHECK_EQ(play::vrr_cap_choice(120.0, true), 116);
    CHECK_EQ(play::vrr_cap_choice(60.0, true), 57);
    CHECK_EQ(play::vrr_cap_choice(360.0, true), 240);   // clamped to XC3's 30..240 limit range
    CHECK_EQ(play::vrr_cap_choice(20.0, true), 30);
}

NXTEST(every_tab_draws_with_default_settings) {
    Headless ui;
    FakeHost host;
    CHECK(draw_all_tabs(host));
    CHECK_EQ(host.applies, 0);
    CHECK_EQ(host.begins, 0);
}

NXTEST(audio_tab_draws_with_51_and_bass_controls) {
    Headless ui;
    FakeHost host;
    nxrt::config_set("audio", "channels", "6");
    nxrt::config_set("audio", "bass_management", "1");
    nxrt::config_set("audio", "bass_crossover_hz", "120");
    nxrt::config_set("audio", "bass_level_db", "-10");
    CHECK(draw_all_tabs(host));
    CHECK_EQ(host.applies, 0);
    CHECK_EQ(host.begins, 0);
    nxrt::config_clear();
}

// The page keeps its working copy for the life of the process, so the binding counts run in a fresh process each.
NXTEST_CHILD(play_ui_empty_bindings) {
    Headless ui;
    FakeHost host;
    host.settings_.bindings.clear();
    return draw_all_tabs(host) ? 0 : 1;
}

NXTEST_CHILD(play_ui_300_bindings) {
    Headless ui;
    FakeHost host;
    host.settings_.bindings.clear();
    for (int i = 0; i < 300; ++i) {
        play::Binding b;
        b.in.kind = play::InKind::Key;
        b.in.code = 4 + i % 26;   // SDL scancodes of the letters
        b.ctx = (i % 2) ? play::Ctx::Play : play::Ctx::Menu;
        b.act = play::Act::Primary;
        b.trig = play::Trig::Tap;   // a timed trigger: the ms column is enabled
        b.ms = 200;
        host.settings_.bindings.push_back(b);
    }
    return draw_all_tabs(host) ? 0 : 1;
}

NXTEST(bindings_empty_and_300_each_in_fresh_process) {
    char exe[MAX_PATH] = {};
    GetModuleFileNameA(nullptr, exe, MAX_PATH);
    const char* kids[] = {"play_ui_empty_bindings", "play_ui_300_bindings"};
    for (const char* k : kids) {
#ifdef _WIN32
        // cmd /c strips the outer pair of quotes, so the whole command is wrapped in one more pair.
        const std::string cmd = std::string("\"\"") + exe + "\" --child " + k + "\"";
#else
        // sh has no /c quoting rule: quote the path once.
        const std::string cmd = std::string("\"") + exe + "\" --child " + k;
#endif
        const int rc = std::system(cmd.c_str());
        CHECK_MSG(rc == 0, std::string("child ") + k + " returned " + std::to_string(rc));
    }
}

NXTEST(status_values_draw) {
    Headless ui;
    FakeHost host;
    host.status_.fps = 59.94;
    host.status_.pads = 1;
    host.status_.pad_name = "Test pad";
    host.status_.pad_gyro = true;
    host.status_.refresh_hz = 60.0f;
    host.status_.window_mode = "windowed";
    host.status_.present_mode = "fifo";
    host.status_.width = 1280;
    host.status_.height = 720;
    host.status_.aim = "aim on";
    host.status_.input_calls = 0;
    CHECK(draw_all_tabs(host));
    host.status_.input_calls = 5;
    host.status_.out.buttons = hid::btn(hid::kBtnA);
    host.status_.out.ly = 1.0f;
    CHECK(draw_all_tabs(host));
    CHECK_EQ(host.applies, 0);
}

NXTEST(capture_hint_and_result_are_consumed) {
    Headless ui;
    FakeHost host;
    host.begin_capture();   // the host is capturing: the page shows the hint line
    run_frames(host, 3);
    play::InputId key;
    key.kind = play::InKind::Key;
    key.code = 4;
    host.queued.push_back(key);
    run_frames(host, 1);
    CHECK(host.queued.empty());   // the page takes the result even when it did not ask for one
    CHECK_EQ(host.applies, 0);
}

// The frame rate counter is live: the game's hotkey can flip fps.show after the page has loaded. Drawing every tab after that must not
// hand anything to the host, and the page keeps drawing.
NXTEST(fps_flip_after_load_draws_without_apply) {
    Headless ui;
    FakeHost host;
    CHECK(draw_all_tabs(host));
    host.settings_.fps.show = true;
    host.settings_.fps.corner = play::Corner::BottomRight;
    CHECK(draw_all_tabs(host));
    CHECK_EQ(host.applies, 0);
    CHECK_EQ(host.begins, 0);
}

NXTEST(gamepad_dpad_nav_stays_in_rows_pane) {
    Headless ui;
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
    FakeHost host;

    auto draw_once = [&](bool first_open) {
        ImGui::NewFrame();
        ImGui::SetNextWindowSize(ImVec2(1280, 720), ImGuiCond_Always);
        if (first_open) ImGui::SetNextWindowFocus();
        if (ImGui::Begin("##xc2_settings_modal")) {
            ImGui::Button("Quit game");
            ImGui::SameLine();
            ImGui::Button("Close");
            play::draw_settings_page(host);
        }
        ImGui::End();
        ImGui::Render();
    };
    auto press_key = [&](ImGuiKey key) {
        for (int f = 0; f < 3; ++f) {
            io.AddKeyEvent(key, f == 0);
            draw_once(false);
        }
    };

    draw_once(true);
    draw_once(false);
    draw_once(false);

    ImGuiContext* ctx = ImGui::GetCurrentContext();
    REQUIRE(ctx->NavWindow != nullptr);
    CHECK(std::strstr(ctx->NavWindow->Name, "##rows_pane") != nullptr);
    const ImGuiID id0 = ctx->NavId;
    CHECK(id0 != 0);

    // D-pad Down moves to card 2 inside ##rows_pane, never wiping NavId or escaping to ##xc2_settings_modal.
    press_key(ImGuiKey_GamepadDpadDown);
    CHECK(std::strstr(ctx->NavWindow->Name, "##rows_pane") != nullptr);
    const ImGuiID id1 = ctx->NavId;
    CHECK(id1 != 0);
    CHECK(id1 != id0);

    // D-pad Right then Left adjusts card 2's value without moving focus out of card 2.
    press_key(ImGuiKey_GamepadDpadRight);
    CHECK(std::strstr(ctx->NavWindow->Name, "##rows_pane") != nullptr);
    CHECK_EQ(ctx->NavId, id1);
    press_key(ImGuiKey_GamepadDpadLeft);
    CHECK(std::strstr(ctx->NavWindow->Name, "##rows_pane") != nullptr);
    CHECK_EQ(ctx->NavId, id1);
    press_key(ImGuiKey_GamepadDpadUp);
    CHECK(std::strstr(ctx->NavWindow->Name, "##rows_pane") != nullptr);
    CHECK_EQ(ctx->NavId, id0);
    press_key(ImGuiKey_GamepadDpadDown);
    CHECK_EQ(ctx->NavId, id1);

    // R1 switches to Graphics tab and keeps focus inside the new tab's ##rows_pane; Down moves through multiple cards.
    press_key(ImGuiKey_GamepadR1);
    CHECK(std::strstr(ctx->NavWindow->Name, "##rows_pane") != nullptr);
    const ImGuiID tab2_id0 = ctx->NavId;
    CHECK(tab2_id0 != 0);

    press_key(ImGuiKey_GamepadDpadDown);
    CHECK(std::strstr(ctx->NavWindow->Name, "##rows_pane") != nullptr);
    const ImGuiID tab2_id1 = ctx->NavId;
    CHECK(tab2_id1 != 0);
    CHECK(tab2_id1 != tab2_id0);

    press_key(ImGuiKey_GamepadDpadDown);
    CHECK(std::strstr(ctx->NavWindow->Name, "##rows_pane") != nullptr);
    CHECK(ctx->NavId != 0);
    CHECK(ctx->NavId != tab2_id1);

    // Step across to Controls tab (Display -> Graphics -> Audio -> Controls) and verify Down crosses all cards + skips monitor lamps cleanly.
    press_key(ImGuiKey_GamepadR1);
    press_key(ImGuiKey_GamepadR1);
    CHECK(std::strstr(ctx->NavWindow->Name, "##rows_pane") != nullptr);
    ImGuiID prev_ctrl = ctx->NavId;
    CHECK(prev_ctrl != 0);
    for (int step = 0; step < 8; ++step) {
        press_key(ImGuiKey_GamepadDpadDown);
        CHECK(std::strstr(ctx->NavWindow->Name, "##rows_pane") != nullptr);
        CHECK(ctx->NavId != 0);
        CHECK(ctx->NavId != prev_ctrl);
        prev_ctrl = ctx->NavId;
    }

    // ZR (GamepadR2) applies & saves settings cleanly from gamepad.
    press_key(ImGuiKey_GamepadR2);
    CHECK(host.applies >= 1);
}

// The two shader-fix switches belong to the exact Xenoblade 3 build, show saved vs frozen session
// values, lock when the environment sets the key, and report only the per-session rewrite outcome.
NXTEST(shader_fix_rows_are_xc3_only_and_show_frozen_state) {
    FixConfigGuard fix_cfg;
    EnvVarGuard env_ao("NXRT_NVN_XB3_AO_GRID_FIX", "");
    EnvVarGuard env_shadow("NXRT_NVN_XB3_SHADOW_EDGE_FIX", "");
    {
        ScopedTitle other("xc2ns2", "3.0.0", 0x010074F013262000ull);
        nxrt::config_set("nvn", "xb3_ao_grid_fix", "1");
        nxrt::config_set("nvn", "xb3_shadow_edge_fix", "1");
        nxrt::nvn::be::xb3_shader_fix_session_reset();
        nxrt::nvn::be::xb3_shader_fix_session_begin();
        CHECK(!play::shader_fix_ui_info(false).visible);
        CHECK(!play::shader_fix_ui_info(true).visible);
        CHECK(!play::shader_fix_ui_info(false).session);
    }
    ScopedTitle title("xc3ns2", "3.0.0", 0x010074F013262000ull);
    nxrt::config_set("nvn", "xb3_ao_grid_fix", "0");
    nxrt::config_set("nvn", "xb3_shadow_edge_fix", "0");
    nxrt::nvn::be::xb3_shader_fix_session_reset();
    nxrt::nvn::be::xb3_shader_fix_session_begin();
    play::ShaderFixUiInfo info = play::shader_fix_ui_info(false);
    CHECK(info.visible);
    CHECK(!info.saved);
    CHECK(!info.env_locked);
    CHECK(info.session_active);
    CHECK(!info.session);
    CHECK(!info.restart_pending);
    CHECK(info.outcome == play::ShaderFixOutcome::Off);
    std::string text = play::shader_fix_status_text(info, false, false);
    CHECK(text == "Off");
    CHECK(play::shader_fix_status_text(info, false, true) == "关闭");

    // A saved change after the session started is pending until a restart; current status stays first.
    nxrt::config_set("nvn", "xb3_ao_grid_fix", "1");
    info = play::shader_fix_ui_info(false);
    CHECK(info.saved);
    CHECK(!info.session);
    CHECK(info.restart_pending);
    CHECK(info.outcome == play::ShaderFixOutcome::Off);
    text = play::shader_fix_status_text(info, false, false);
    CHECK(text == "Off\nSaved: On. Restart the game to apply.");
    CHECK(text.find("Restart the game to apply") != std::string::npos);
    CHECK(play::shader_fix_status_text(info, false, true) == "关闭\n已保存：开启。重启游戏后生效。");

    nxrt::nvn::be::xb3_shader_fix_session_reset();
    nxrt::nvn::be::xb3_shader_fix_session_begin();
    info = play::shader_fix_ui_info(false);
    CHECK(info.saved && info.session && !info.restart_pending);
    CHECK(info.outcome == play::ShaderFixOutcome::Waiting);
    text = play::shader_fix_status_text(info, false, false);
    CHECK(text == "Waiting for a matching shader");
    CHECK(play::shader_fix_status_text(info, false, true) == "正在等待匹配的着色器");

    // The tooltip is short, starts below the status, and contains no config keys or shader terms.
    const std::string desc = play::shader_fix_description(info, false, false);
    CHECK(desc.rfind("Waiting for a matching shader\n\n", 0) == 0);
    CHECK(desc.find(play::shader_fix_tooltip(false, false)) != std::string::npos);
    CHECK(std::string(play::shader_fix_tooltip(false, false)) ==
          "Removes a grid pattern that can appear on flat surfaces after scaling. Look near corners and where objects meet the ground.");
    CHECK(std::string(play::shader_fix_tooltip(true, false)) ==
          "Reduces stray pixels along shadow edges. It does not change shadow distance.");
    for (const std::string& d : {desc, play::shader_fix_description(info, false, true),
                                 play::shader_fix_description(info, true, false),
                                 play::shader_fix_description(info, true, true)}) {
        CHECK(d.find("[nvn]") == std::string::npos);
        CHECK(d.find("nxrt.ini") == std::string::npos);
        CHECK(d.find("displayed pixels") == std::string::npos);
        CHECK(d.find("sampling") == std::string::npos);
    }

    // An environment override locks the row and determines the frozen value.
    _putenv_s("NXRT_NVN_XB3_AO_GRID_FIX", "1");
    nxrt::config_set("nvn", "xb3_ao_grid_fix", "0");
    nxrt::nvn::be::xb3_shader_fix_session_reset();
    nxrt::nvn::be::xb3_shader_fix_session_begin();
    info = play::shader_fix_ui_info(false);
    CHECK(info.saved);
    CHECK(info.env_locked);
    CHECK(info.session);
    text = play::shader_fix_status_text(info, false, false);
    CHECK(text.rfind("Waiting for a matching shader\n", 0) == 0);
    CHECK(text.find("NXRT_NVN_XB3_AO_GRID_FIX") != std::string::npos);
    CHECK(text.find("locked") != std::string::npos);
    CHECK(play::shader_fix_status_text(info, false, true).find("开关已锁定") != std::string::npos);
    _putenv_s("NXRT_NVN_XB3_AO_GRID_FIX", "");

    // The short status distinguishes all outcomes without promising displayed pixels.
    play::ShaderFixUiInfo outcome;
    outcome.session_active = true;
    outcome.session = true;
    outcome.saved = true;
    outcome.outcome = play::ShaderFixOutcome::Patched;
    text = play::shader_fix_status_text(outcome, true, false);
    CHECK(text == "Applied to matching shaders");
    CHECK(play::shader_fix_status_text(outcome, true, true) == "已应用于匹配的着色器");
    outcome.outcome = play::ShaderFixOutcome::Declined;
    CHECK(play::shader_fix_status_text(outcome, true, false) == "No matching shader could be patched");
    CHECK(play::shader_fix_status_text(outcome, true, true) == "没有匹配的着色器可修补");
    outcome.outcome = play::ShaderFixOutcome::PatchedAndDeclined;
    text = play::shader_fix_status_text(outcome, true, false);
    CHECK(text == "Applied to some shaders; others were skipped");
    CHECK(play::shader_fix_status_text(outcome, true, true) == "已应用于部分着色器；其他被跳过");
    CHECK(text.find("improved") == std::string::npos);
    CHECK(text.find("pixels") == std::string::npos);
    nxrt::nvn::be::xb3_shader_fix_session_reset();
}

// Navigating the F1 page with the Xenoblade 3 rows visible reads the switch values without writing
// the config file or queueing settings.
NXTEST(drawing_shader_fix_tabs_does_not_mutate_config) {
    FixConfigGuard fix_cfg;
    TempIni ti;
    REQUIRE(ti.ok);
    const std::string original = "[nvn]\nxb3_ao_grid_fix = 1\nxb3_shadow_edge_fix = 0\n";
    {
        std::ofstream out(ti.path, std::ios::binary | std::ios::trunc);
        REQUIRE(out.good());
        out << original;
    }
    REQUIRE(nxrt::config_load_file(ti.path.string().c_str()));
    ScopedTitle title("xc3ns2", "3.0.0", 0x010074F013262000ull);
    nxrt::nvn::be::xb3_shader_fix_session_reset();
    nxrt::nvn::be::xb3_shader_fix_session_begin();

    Headless ui;
    FakeHost host;
    CHECK(draw_all_tabs(host));
    CHECK_EQ(host.applies, 0);
    CHECK_EQ(host.begins, 0);
    CHECK(nxrt::config_get_bool("nvn", "xb3_ao_grid_fix", false));
    CHECK(!nxrt::config_get_bool("nvn", "xb3_shadow_edge_fix", true));
    {
        std::ifstream in(ti.path, std::ios::binary);
        std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        CHECK(text == original);
    }
    nxrt::config_load_file("");
    nxrt::nvn::be::xb3_shader_fix_session_reset();
}
