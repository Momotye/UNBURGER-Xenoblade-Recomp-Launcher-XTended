// SPDX-License-Identifier: GPL-3.0-or-later
// The production F1 VSync change path through play::start(): the settings page host applies a VSync change, the
// frame-boundary hook saves controls.ini and queues the present mode, and the presenting thread's pre-frame hook
// updates the renderer. Headless renderer with the validation layer active.
#include <SDL3/SDL.h>

#ifdef _WIN32
#include <windows.h>
#else
#include "nxrt/win_compat.h"
#endif

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>

#include "nxrt/config.h"
#include "nxrt/game.h"
#include "nxrt/gfx.h"
#include "nxrt/hooks.h"
#include "nxrt/platform.h"
#include "nxrt/play.h"
#include "play/play_game.h"
#include "play/play_types.h"
#include "test_framework.h"

NXTEST_GROUP(play_present_gpu)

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
    i.id = "play-present-gpu-test";
    i.main_base = kBase;
    i.play = &kTestGamePlay;
    return i;
}();

}  // namespace

NXTEST(f1_vsync_off_changes_the_renderer_present_mode_at_the_frame_boundary) {
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / "nxrt_play_present_gpu_test";
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);
    const std::filesystem::path controls_path = dir / "controls.ini";
    {
        std::ofstream f(controls_path, std::ios::trunc);
        f << "[meta]\ndefaults_rev = 3\n[display]\nvsync = 1\n";
    }
    nxrt::config_clear();
    nxrt::config_load_string("[gfx]\npresent_mode = fifo\n");
    nxrt::config_set("play", "controls", controls_path.string().c_str());
    nxrt::config_set("play", "selftest", "set:vsync=0,wait:1");
    nxrt::config_set("play", "game_base", "0x5B00000000");
    _putenv_s("SDL_VIDEO_DRIVER", "offscreen");
    SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "offscreen");
    REQUIRE(nxrt::platform::init());
    nxrt::game::set_current(&kTestGame);
    play::load();
    const play::DisplayConfig disp = play::display();
    REQUIRE(gfx::present_mode_name(disp.present_mode) == std::string("fifo"));

    gfx::DeviceDesc dd;
    dd.headless = 1;
    dd.validation = 1;
    std::string err;
    auto dev = gfx::Device::create(dd, &err);
    REQUIRE(dev != nullptr);
    CHECK(dev->validation_enabled());
    gfx::RendererDesc rd;
    rd.headless_width = 64;
    rd.headless_height = 48;
    rd.present_mode = disp.present_mode;
    auto renderer = gfx::Renderer::create(*dev, rd, &err);
    REQUIRE(renderer != nullptr);
    CHECK(renderer->requested_present_mode() == gfx::PresentMode::Fifo);
    CHECK(renderer->present_mode() == gfx::PresentMode::Fifo);

    play::StartOptions options;
    options.device = dev.get();
    options.renderer = renderer.get();
    options.window = false;
    options.overlay = false;
    REQUIRE(play::start(options));
    for (int i = 0; i < 45; ++i) {
        ::Ctx c{};
        nx_hook_entry(&c, kBase + kUpdate);
        play::limiter()->run_pre_frame_hook();   // the presenting thread's pre-frame hook
    }
    CHECK(renderer->requested_present_mode() == gfx::PresentMode::Immediate);
    CHECK(renderer->present_mode() == gfx::PresentMode::Immediate);
    CHECK(play::display().present_mode == gfx::PresentMode::Immediate);
    std::ifstream in(controls_path, std::ios::binary);
    const std::string saved((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    CHECK(saved.find("vsync = 0\n") != std::string::npos);
    CHECK(saved.find("vsync_explicit = 1\n") != std::string::npos);
    CHECK_EQ(dev->validation_stats().errors, 0ull);
    play::stop();
    renderer.reset();
    dev.reset();
    nxrt::platform::shutdown();
    std::filesystem::remove_all(dir, ec);
}
