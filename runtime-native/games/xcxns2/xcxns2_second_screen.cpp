// SPDX-License-Identifier: GPL-3.0-or-later
// Xenoblade X: Dual-Instance Native Companion Second Screen supervisor and Win32 window controller.
#include "xcxns2_second_screen.h"
#include "xcxns2_second_screen_shm.h"
#include "xcxns2_second_screen_state.h"

#include "nxrt/audio_sink.h"
#include "nxrt/config.h"
#include "nxrt/frame_limiter.h"
#include "nxrt/log.h"
#ifdef NXRT_WITH_GFX
#include "nxrt/platform.h"
#include "nxrt/play.h"
#endif
#include "nxrt/services.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <windowsx.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace nxrt::games::xcxns2::second_screen {

#ifndef _WIN32

bool is_companion_process() { return false; }
uint32_t companion_primary_pid() { return 0; }
void companion_configure_boot() {}

bool start(const Options&) {
    if (config_get_bool("xcx", "second_screen", false)) {
        NXLOG_W("xcx.screen2", "second_screen = 1 is ignored: the dual-instance companion is Windows-only for now");
    }
    return false;
}
void sync() {}
void stop() {}
bool running() { return false; }

void companion_on_mouse_pan(float, float, int, int) {}
void companion_on_mouse_drag_state(bool) {}
void companion_on_mouse_click(float, float) {}
void companion_on_mouse_right_click() {}
void companion_on_mouse_wheel(int) {}

#else

namespace {

namespace stdfs = std::filesystem;

constexpr const char* kTag = "xcx.screen2";
constexpr const char* kEnvCompanionPid = "NXRT_XCX_COMPANION_PID";
constexpr const wchar_t* kCompanionAppUserModelId = L"XenobladeLauncher.XCX.FrontierNav";
constexpr UINT_PTR kCompanionTimerId = 0x58435832u;
constexpr float kDragThresholdPx = 6.0f;

void set_companion_app_user_model_id() {
    using FnSetAppId = HRESULT(WINAPI*)(PCWSTR);
    HMODULE shell32 = GetModuleHandleW(L"shell32.dll");
    if (!shell32) shell32 = LoadLibraryW(L"shell32.dll");
    if (!shell32) return;
    if (auto fn = reinterpret_cast<FnSetAppId>(
            GetProcAddress(shell32, "SetCurrentProcessExplicitAppUserModelID"))) {
        fn(kCompanionAppUserModelId);
    }
}

struct LocalConfig {
    bool enabled         = false;
    int monitor          = 0;
    bool borderless      = false;
    int width            = 1280;
    int height           = 720;
    int fps              = 60;
    bool noactivate      = false;
    bool auto_switch_map = true;
    bool skip_3d_world   = true;
};

LocalConfig read_local_config() {
    LocalConfig c;
    c.enabled = config_get_bool("xcx", "second_screen", false);
    c.monitor = std::clamp(static_cast<int>(config_get_int("xcx", "second_screen_monitor", 0)), 0, 16);
    std::string mode = config_get_str("xcx", "second_screen_mode", "windowed");
    for (char& ch : mode) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    c.borderless = (mode == "borderless" || mode == "fullscreen");
    c.width = std::clamp(static_cast<int>(config_get_int("xcx", "second_screen_width", 1280)), 640, 7680);
    c.height = std::clamp(static_cast<int>(config_get_int("xcx", "second_screen_height", 720)), 360, 4320);
    c.fps = std::clamp(static_cast<int>(config_get_int("xcx", "second_screen_fps", 60)), 15, 240);
    c.noactivate = config_get_bool("xcx", "second_screen_noactivate", false);
    c.auto_switch_map = config_get_bool("xcx", "second_screen_auto_switch", true);
    c.skip_3d_world = config_get_bool("xcx", "second_screen_skip_3d", true);
    return c;
}

CompanionWindowConfig to_shm_config(const LocalConfig& c, HWND primary_hwnd, bool want_quit) {
    CompanionWindowConfig out{};
    out.want_quit = want_quit ? 1u : 0u;
    out.borderless = c.borderless ? 1u : 0u;
    out.noactivate = c.noactivate ? 1u : 0u;
    out.auto_switch_map = c.auto_switch_map ? 1u : 0u;
    out.skip_3d_world = c.skip_3d_world ? 1u : 0u;
    out.monitor = c.monitor;
    out.width = c.width;
    out.height = c.height;
    out.fps_cap = c.fps;
    out.primary_hwnd = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(primary_hwnd));
    return out;
}

bool same_window_placement(const CompanionWindowConfig& a, const CompanionWindowConfig& b) {
    return a.borderless == b.borderless &&
           a.noactivate == b.noactivate &&
           a.monitor == b.monitor &&
           a.width == b.width &&
           a.height == b.height;
}

std::string path_to_utf8(const stdfs::path& p) {
    const std::u8string u8 = p.u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

stdfs::path utf8_to_path(const std::string& s) {
    return stdfs::path(std::u8string(reinterpret_cast<const char8_t*>(s.data()), s.size()));
}

std::wstring utf8_to_wide(const std::string& s) {
    if (s.empty()) return {};
    const int needed = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring out(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), needed);
    return out;
}

struct MonitorEntry {
    HMONITOR handle = nullptr;
    RECT monitor_rc{};
    RECT work_rc{};
    bool is_primary = false;
};

BOOL CALLBACK enum_monitors_cb(HMONITOR hmon, HDC, LPRECT, LPARAM lparam) {
    auto* list = reinterpret_cast<std::vector<MonitorEntry>*>(lparam);
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof mi;
    if (GetMonitorInfoW(hmon, &mi)) {
        MonitorEntry e{};
        e.handle = hmon;
        e.monitor_rc = mi.rcMonitor;
        e.work_rc = mi.rcWork;
        e.is_primary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
        list->push_back(e);
    }
    return TRUE;
}

MonitorEntry pick_target_monitor(int requested_monitor, HWND primary_hwnd) {
    std::vector<MonitorEntry> mons;
    EnumDisplayMonitors(nullptr, nullptr, &enum_monitors_cb, reinterpret_cast<LPARAM>(&mons));
    if (mons.empty()) {
        MonitorEntry fallback{};
        fallback.monitor_rc = {0, 0, 1920, 1080};
        fallback.work_rc = fallback.monitor_rc;
        return fallback;
    }
    if (requested_monitor >= 1 && static_cast<size_t>(requested_monitor) <= mons.size()) {
        return mons[static_cast<size_t>(requested_monitor - 1)];
    }
    HMONITOR primary_hmon = nullptr;
    if (primary_hwnd && IsWindow(primary_hwnd)) {
        primary_hmon = MonitorFromWindow(primary_hwnd, MONITOR_DEFAULTTONEAREST);
    }
    for (const MonitorEntry& m : mons) {
        if (primary_hmon && m.handle != primary_hmon) return m;
        if (!primary_hmon && !m.is_primary) return m;
    }
    return mons[0];
}

// Computes the active 16:9 letterboxed viewport inside a client rectangle of size (cw, ch).
struct Viewport16x9 {
    float x = 0.f;
    float y = 0.f;
    float w = 1.f;
    float h = 1.f;
};

Viewport16x9 compute_viewport_16x9(int cw, int ch) {
    Viewport16x9 vp{};
    const float fw = static_cast<float>(std::max(1, cw));
    const float fh = static_cast<float>(std::max(1, ch));
    constexpr float kTargetAspect = 16.0f / 9.0f;
    const float aspect = fw / fh;
    if (aspect > kTargetAspect) {
        vp.h = fh;
        vp.w = fh * kTargetAspect;
        vp.x = 0.5f * (fw - vp.w);
        vp.y = 0.f;
    } else {
        vp.w = fw;
        vp.h = fw / kTargetAspect;
        vp.x = 0.f;
        vp.y = 0.5f * (fh - vp.h);
    }
    return vp;
}

bool is_transient_save_artifact(const std::string& name) {
    if (name.find(".work.") != std::string::npos) return true;
    if (name.find(".journal.") != std::string::npos) return true;
    if (name.size() >= 7 && name.compare(name.size() - 7, 7, ".commit") == 0) return true;
    return false;
}

bool has_committed_account_save(const stdfs::path& save_root) {
    std::error_code ec;
    const stdfs::path account_dir = save_root / "account";
    if (!stdfs::exists(account_dir, ec)) return false;
    for (stdfs::recursive_directory_iterator it(account_dir, ec), end; it != end && !ec; it.increment(ec)) {
        const std::string fname = path_to_utf8(it->path().filename());
        if (is_transient_save_artifact(fname)) {
            if (it->is_directory(ec)) it.disable_recursion_pending();
            continue;
        }
        if (it->is_regular_file(ec) && fname.find(".meta") == std::string::npos) {
            return true;
        }
    }
    return false;
}

bool clone_committed_saves(const stdfs::path& src_root, const stdfs::path& dst_root) {
    std::error_code ec;
    stdfs::remove_all(dst_root, ec);
    stdfs::create_directories(dst_root, ec);
    if (ec || !stdfs::exists(src_root, ec)) return false;

    for (stdfs::recursive_directory_iterator it(src_root, ec), end; it != end && !ec; it.increment(ec)) {
        const stdfs::path rel = stdfs::relative(it->path(), src_root, ec);
        if (ec || rel.empty()) continue;
        const std::string fname = path_to_utf8(it->path().filename());
        if (is_transient_save_artifact(fname)) {
            if (it->is_directory(ec)) it.disable_recursion_pending();
            continue;
        }
        const stdfs::path target = dst_root / rel;
        if (it->is_directory(ec)) {
            stdfs::create_directories(target, ec);
        } else if (it->is_regular_file(ec)) {
            stdfs::create_directories(target.parent_path(), ec);
            stdfs::copy_file(it->path(), target, stdfs::copy_options::overwrite_existing, ec);
        }
    }
    return !ec;
}

bool write_companion_controls_ini(const stdfs::path& controls_path, const LocalConfig& cfg) {
    std::error_code ec;
    stdfs::create_directories(controls_path.parent_path(), ec);
    std::ofstream out(controls_path, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    // Start windowed so SDL does not fullscreen onto Monitor 1 before Win32 places Companion on the target monitor.
    out << "[meta]\n"
        << "defaults_rev = 4\n\n"
        << "[display]\n"
        << "mode = windowed\n"
        << "width = " << cfg.width << "\n"
        << "height = " << cfg.height << "\n"
        << "vsync = 0\n"
        << "fps_limit = " << cfg.fps << "\n"
        << "keep_aspect = 1\n\n"
        << "[audio]\n"
        << "volume = 0\n\n"
        << "[mouse]\n"
        << "camera_capture = 0\n"
        << "menu_cursor = 0\n\n"
        << "[hdr]\n"
        << "mode = off\n\n"
        << "[bindings.all]\n";
    return static_cast<bool>(out);
}

struct CaseInsensitiveWideLess {
    bool operator()(const std::wstring& a, const std::wstring& b) const {
        return _wcsicmp(a.c_str(), b.c_str()) < 0;
    }
};

std::vector<wchar_t> build_child_environment(const std::map<std::wstring, std::wstring, CaseInsensitiveWideLess>& overrides) {
    std::map<std::wstring, std::wstring, CaseInsensitiveWideLess> env_map;
    std::vector<std::wstring> special_entries;
    if (LPWCH raw = GetEnvironmentStringsW()) {
        const wchar_t* p = raw;
        while (*p) {
            const size_t len = std::wcslen(p);
            std::wstring entry(p, len);
            // Drive-current-directory entries like "=C:=C:\foo" start with '=' and must be preserved verbatim.
            if (!entry.empty() && entry[0] == L'=') {
                special_entries.push_back(std::move(entry));
            } else {
                const size_t eq = entry.find(L'=');
                if (eq != std::wstring::npos && eq > 0) {
                    env_map[entry.substr(0, eq)] = entry.substr(eq + 1);
                }
            }
            p += len + 1;
        }
        FreeEnvironmentStringsW(raw);
    }
    for (const auto& kv : overrides) {
        env_map[kv.first] = kv.second;
    }

    std::vector<wchar_t> block;
    for (const std::wstring& sp : special_entries) {
        block.insert(block.end(), sp.begin(), sp.end());
        block.push_back(L'\0');
    }
    for (const auto& kv : env_map) {
        block.insert(block.end(), kv.first.begin(), kv.first.end());
        block.push_back(L'=');
        block.insert(block.end(), kv.second.begin(), kv.second.end());
        block.push_back(L'\0');
    }
    block.push_back(L'\0');
    return block;
}

struct RuntimeController {
    std::mutex mu;
    bool started = false;
    bool is_companion = false;
    uint32_t primary_pid = 0;

    Options opts{};
    std::string install_root;
    std::string exefs_dir;
    HWND game_hwnd = nullptr;

    HANDLE shm_handle = nullptr;
    CompanionSharedMemory* shm = nullptr;

    // Primary supervisor state.
    LocalConfig last_cfg{};
    HANDLE job_handle = nullptr;
    HANDLE child_process = nullptr;
    DWORD child_pid = 0;
    stdfs::path temp_dir;
    bool user_closed_companion = false;
    bool logged_waiting_for_save = false;
    std::atomic<bool> stop_supervisor{false};
    std::thread supervisor_thread;

    // Companion window & mouse state (owned by Companion's main window thread).
    HANDLE primary_process = nullptr;
    WNDPROC orig_wndproc = nullptr;
    CompanionWindowConfig applied_win_cfg{};
    bool has_applied_placement = false;
    LONG_PTR saved_style = 0;
    LONG_PTR saved_exstyle = 0;
    bool lbutton_down = false;
    bool dragging = false;
    POINT down_pt{};
    POINT last_pt{};
    int wheel_accum = 0;
};

RuntimeController& rc() {
    static RuntimeController* r = new RuntimeController;
    return *r;
}

void close_shm(RuntimeController& r) {
    if (r.shm) {
        UnmapViewOfFile(r.shm);
        r.shm = nullptr;
    }
    if (r.shm_handle) {
        CloseHandle(r.shm_handle);
        r.shm_handle = nullptr;
    }
}

void cleanup_temp_dir(const stdfs::path& dir) {
    if (dir.empty()) return;
    std::error_code ec;
    stdfs::remove_all(dir, ec);
}

// ---- Primary child process lifecycle ---------------------------------------------------------------

void set_primary_game_mouse_disabled(bool disabled) {
#ifdef NXRT_WITH_GFX
    nxrt::play::set_game_mouse_disabled(disabled);
#else
    (void)disabled;
#endif
}

void primary_terminate_child_locked(RuntimeController& r) {
    if (!r.child_process) return;
    if (r.shm) {
        const CompanionWindowConfig quit_cfg = to_shm_config(r.last_cfg, r.game_hwnd, /*want_quit=*/true);
        shm_write_config(r.shm, quit_cfg);
    }
    // Give Companion up to 600 ms to exit gracefully before terminating.
    if (WaitForSingleObject(r.child_process, 600) != WAIT_OBJECT_0) {
        TerminateProcess(r.child_process, 0);
        WaitForSingleObject(r.child_process, 500);
    }
    CloseHandle(r.child_process);
    r.child_process = nullptr;
    r.child_pid = 0;
    cleanup_temp_dir(r.temp_dir);
    set_primary_game_mouse_disabled(false);

    if (r.shm) {
        const CompanionWindowConfig idle_cfg = to_shm_config(r.last_cfg, r.game_hwnd, /*want_quit=*/false);
        shm_write_config(r.shm, idle_cfg);
    }
}

bool primary_is_child_alive_locked(RuntimeController& r) {
    if (!r.child_process) return false;
    if (WaitForSingleObject(r.child_process, 0) == WAIT_TIMEOUT) return true;
    DWORD exit_code = 0;
    GetExitCodeProcess(r.child_process, &exit_code);
    NXLOG_I(kTag, "Companion process (pid=%lu) exited with code %lu",
            static_cast<unsigned long>(r.child_pid), static_cast<unsigned long>(exit_code));
    CloseHandle(r.child_process);
    r.child_process = nullptr;
    r.child_pid = 0;
    cleanup_temp_dir(r.temp_dir);
    set_primary_game_mouse_disabled(false);
    return false;
}

bool primary_spawn_child_locked(RuntimeController& r) {
    if (r.child_process && primary_is_child_alive_locked(r)) return true;
    if (r.exefs_dir.empty() || !r.shm) return false;

    const stdfs::path primary_save = utf8_to_path(nxrt::services::save_dir());
    if (!has_committed_account_save(primary_save)) {
        if (!r.logged_waiting_for_save) {
            NXLOG_I(kTag, "Companion waiting for a committed save in %s before launching",
                    path_to_utf8(primary_save).c_str());
            r.logged_waiting_for_save = true;
        }
        return false;
    }
    r.logged_waiting_for_save = false;

    r.temp_dir = stdfs::temp_directory_path() /
                 ("XCXCompanion_" + std::to_string(static_cast<unsigned long>(r.primary_pid)));
    const stdfs::path temp_save_dir = r.temp_dir / "save";
    const stdfs::path temp_controls = r.temp_dir / "companion_controls.ini";
    const stdfs::path temp_log = r.temp_dir / "xcx_companion.log";

    if (!clone_committed_saves(primary_save, temp_save_dir)) {
        NXLOG_W(kTag, "Failed to clone committed save folder to %s", path_to_utf8(temp_save_dir).c_str());
        return false;
    }
    if (!write_companion_controls_ini(temp_controls, r.last_cfg)) {
        NXLOG_W(kTag, "Failed to write temporary companion controls at %s", path_to_utf8(temp_controls).c_str());
        return false;
    }

    // Reset Companion status & rings before spawning a fresh instance.
    r.shm->status_seq.store(0, std::memory_order_relaxed);
    r.shm->cmd_write_idx.store(0, std::memory_order_relaxed);
    r.shm->cmd_read_idx.store(0, std::memory_order_relaxed);
    r.shm->res_write_idx.store(0, std::memory_order_relaxed);
    r.shm->res_read_idx.store(0, std::memory_order_relaxed);
    shm_write_config(r.shm, to_shm_config(r.last_cfg, r.game_hwnd, /*want_quit=*/false));

    wchar_t exe_buf[MAX_PATH * 4]{};
    const DWORD exe_len = GetModuleFileNameW(nullptr, exe_buf, static_cast<DWORD>(sizeof(exe_buf) / sizeof(wchar_t)));
    if (exe_len == 0) return false;
    const std::wstring exe_w(exe_buf, exe_len);

    std::wstring cmdline = L"\"" + exe_w + L"\" --exefs \"" + utf8_to_wide(r.exefs_dir) +
                           L"\" --gfx window --log \"" + temp_log.wstring() + L"\"";
    std::vector<wchar_t> cmd_mut(cmdline.begin(), cmdline.end());
    cmd_mut.push_back(L'\0');

    std::map<std::wstring, std::wstring, CaseInsensitiveWideLess> env_overrides;
    env_overrides[L"NXRT_XCX_COMPANION_PID"] = std::to_wstring(r.primary_pid);
    env_overrides[L"NXRT_XCX_SECOND_SCREEN"] = L"0";
    env_overrides[L"NXRT_FS_SAVE_DIR"] = temp_save_dir.wstring();
    env_overrides[L"NXRT_PLAY_CONTROLS"] = temp_controls.wstring();
    env_overrides[L"NXRT_PLAY_CAPTURE_MOUSE"] = L"0";
    env_overrides[L"NXRT_AUDIO_SINK"] = L"null";
    env_overrides[L"NXRT_AUDIO_VOLUME"] = L"0";
    env_overrides[L"NXRT_NVN_PIPELINE_CACHE_SAVE"] = L"0";
    env_overrides[L"NXRT_FRAMEGEN_MODE"] = L"off";
    if (!config_file_path().empty()) {
        env_overrides[L"NXRT_INI"] = utf8_to_wide(config_file_path());
    }
    std::vector<wchar_t> env_block = build_child_environment(env_overrides);

    if (!r.job_handle) {
        r.job_handle = CreateJobObjectW(nullptr, nullptr);
        if (r.job_handle) {
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli{};
            jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
            SetInformationJobObject(r.job_handle, JobObjectExtendedLimitInformation, &jeli, sizeof jeli);
        }
    }

    const std::wstring cwd_w = r.install_root.empty() ? std::wstring{} : utf8_to_wide(r.install_root);
    STARTUPINFOW si{};
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_SHOWNOACTIVATE;
    PROCESS_INFORMATION pi{};

    const BOOL ok = CreateProcessW(
        exe_w.c_str(),
        cmd_mut.data(),
        nullptr,
        nullptr,
        FALSE,
        CREATE_UNICODE_ENVIRONMENT,
        env_block.data(),
        cwd_w.empty() ? nullptr : cwd_w.c_str(),
        &si,
        &pi);
    if (!ok) {
        NXLOG_W(kTag, "CreateProcessW failed for FrontierNav companion (err=%lu)", GetLastError());
        cleanup_temp_dir(r.temp_dir);
        return false;
    }

    if (r.job_handle) {
        AssignProcessToJobObject(r.job_handle, pi.hProcess);
    }
    CloseHandle(pi.hThread);
    r.child_process = pi.hProcess;
    r.child_pid = pi.dwProcessId;
    set_primary_game_mouse_disabled(true);
    NXLOG_I(kTag, "Spawned FrontierNav companion process (pid=%lu, save=%s)",
            static_cast<unsigned long>(r.child_pid), path_to_utf8(temp_save_dir).c_str());
    return true;
}

void primary_supervisor_loop() {
    RuntimeController& r = rc();
    while (!r.stop_supervisor.load(std::memory_order_acquire)) {
        {
            std::lock_guard<std::mutex> lk(r.mu);
            if (r.started && !r.is_companion) {
                const bool had_child = (r.child_process != nullptr);
                const bool alive = primary_is_child_alive_locked(r);
                if (had_child && !alive && r.last_cfg.enabled) {
                    // Respect manual window close until the player toggles second_screen off and on again.
                    r.user_closed_companion = true;
                } else if (r.last_cfg.enabled && !alive && !r.user_closed_companion) {
                    primary_spawn_child_locked(r);
                }
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
}

// ---- Companion window placement & WndProc subclass -------------------------------------------------

void companion_apply_window_config(RuntimeController& r, const CompanionWindowConfig& cfg, bool initial) {
    if (!r.game_hwnd || !IsWindow(r.game_hwnd)) return;

#ifdef NXRT_WITH_GFX
    if (nxrt::FrameLimiter* lim = nxrt::play::limiter()) {
        if (cfg.fps_cap >= 15 && cfg.fps_cap <= 240) {
            lim->set_target_fps(static_cast<double>(cfg.fps_cap));
        }
    }
#endif

    if (r.has_applied_placement && same_window_placement(r.applied_win_cfg, cfg)) {
        return;
    }

    const HWND primary_hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(cfg.primary_hwnd));
    const MonitorEntry mon = pick_target_monitor(cfg.monitor, primary_hwnd);

    if (r.saved_style == 0) {
        r.saved_style = GetWindowLongPtrW(r.game_hwnd, GWL_STYLE);
        r.saved_exstyle = GetWindowLongPtrW(r.game_hwnd, GWL_EXSTYLE);
    }

    LONG_PTR style = r.saved_style;
    const LONG_PTR prev_exstyle = GetWindowLongPtrW(r.game_hwnd, GWL_EXSTYLE);
    LONG_PTR exstyle = prev_exstyle;
    if (cfg.noactivate != 0) {
        exstyle |= WS_EX_NOACTIVATE;
        exstyle &= ~static_cast<LONG_PTR>(WS_EX_APPWINDOW);
    } else {
        exstyle &= ~static_cast<LONG_PTR>(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW);
        exstyle |= WS_EX_APPWINDOW;
    }
    constexpr LONG_PTR kTaskbarBits = WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_APPWINDOW;
    const bool taskbar_bits_changed = ((prev_exstyle ^ exstyle) & kTaskbarBits) != 0;

    int target_x = mon.work_rc.left;
    int target_y = mon.work_rc.top;
    int target_w = std::max(640, cfg.width);
    int target_h = std::max(360, cfg.height);

    if (cfg.borderless != 0) {
        style = (style & ~static_cast<LONG_PTR>(WS_OVERLAPPEDWINDOW)) | WS_POPUP | WS_VISIBLE;
        target_x = mon.monitor_rc.left;
        target_y = mon.monitor_rc.top;
        target_w = std::max(640, static_cast<int>(mon.monitor_rc.right - mon.monitor_rc.left));
        target_h = std::max(360, static_cast<int>(mon.monitor_rc.bottom - mon.monitor_rc.top));
    } else {
        style = (style & ~static_cast<LONG_PTR>(WS_POPUP)) | WS_OVERLAPPEDWINDOW | WS_VISIBLE;
        RECT wr{0, 0, target_w, target_h};
        AdjustWindowRectEx(&wr, static_cast<DWORD>(style), FALSE, static_cast<DWORD>(exstyle));
        target_w = wr.right - wr.left;
        target_h = wr.bottom - wr.top;
        const int work_w = mon.work_rc.right - mon.work_rc.left;
        const int work_h = mon.work_rc.bottom - mon.work_rc.top;
        target_x = mon.work_rc.left + std::max(0, (work_w - target_w) / 2);
        target_y = mon.work_rc.top + std::max(0, (work_h - target_h) / 2);
    }

    // The Windows shell caches taskbar membership when a window is first shown; toggle visibility
    // when taskbar-affecting exstyle bits change so the taskbar button appears/updates immediately.
    if (taskbar_bits_changed && IsWindowVisible(r.game_hwnd)) {
        ShowWindow(r.game_hwnd, SW_HIDE);
    }
    SetWindowLongPtrW(r.game_hwnd, GWL_STYLE, style);
    SetWindowLongPtrW(r.game_hwnd, GWL_EXSTYLE, exstyle);
    SetWindowPos(r.game_hwnd, nullptr, target_x, target_y, target_w, target_h,
                 SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED | SWP_SHOWWINDOW);

    if (initial && cfg.noactivate != 0 && primary_hwnd && IsWindow(primary_hwnd)) {
        SetForegroundWindow(primary_hwnd);
    }

    r.applied_win_cfg = cfg;
    r.has_applied_placement = true;
}

LRESULT CALLBACK companion_wndproc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    RuntimeController& r = rc();
    WNDPROC prev = r.orig_wndproc;

    switch (msg) {
        case WM_MOUSEACTIVATE: {
            if (r.applied_win_cfg.noactivate != 0 && LOWORD(lparam) == HTCLIENT) {
                return MA_NOACTIVATE;
            }
            break;
        }
        case WM_LBUTTONDOWN: {
            r.lbutton_down = true;
            r.dragging = false;
            r.down_pt = {GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
            r.last_pt = r.down_pt;
            SetCapture(hwnd);
            companion_on_mouse_drag_state(false);
            return 0;
        }
        case WM_MOUSEMOVE: {
            if (r.lbutton_down) {
                if ((wparam & MK_LBUTTON) == 0) {
                    if (r.dragging) companion_on_mouse_drag_state(false);
                    r.lbutton_down = false;
                    r.dragging = false;
                    return 0;
                }
                const POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
                if (!r.dragging) {
                    const float dist = std::hypot(static_cast<float>(pt.x - r.down_pt.x),
                                                  static_cast<float>(pt.y - r.down_pt.y));
                    if (dist >= kDragThresholdPx) {
                        r.dragging = true;
                        r.last_pt = r.down_pt;
                        companion_on_mouse_drag_state(true);
                    }
                }
                if (r.dragging) {
                    const int dx = pt.x - r.last_pt.x;
                    const int dy = pt.y - r.last_pt.y;
                    r.last_pt = pt;
                    if (dx != 0 || dy != 0) {
                        RECT cr{};
                        GetClientRect(hwnd, &cr);
                        const Viewport16x9 vp = compute_viewport_16x9(cr.right - cr.left, cr.bottom - cr.top);
                        companion_on_mouse_pan(static_cast<float>(dx), static_cast<float>(dy),
                                               static_cast<int>(std::lround(vp.w)),
                                               static_cast<int>(std::lround(vp.h)));
                    }
                }
                return 0;
            }
            break;
        }
        case WM_LBUTTONUP: {
            if (r.lbutton_down) {
                const bool was_drag = r.dragging;
                r.lbutton_down = false;
                r.dragging = false;
                if (GetCapture() == hwnd) ReleaseCapture();
                if (was_drag) {
                    companion_on_mouse_drag_state(false);
                } else {
                    const POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
                    RECT cr{};
                    GetClientRect(hwnd, &cr);
                    const Viewport16x9 vp = compute_viewport_16x9(cr.right - cr.left, cr.bottom - cr.top);
                    if (vp.w > 1.f && vp.h > 1.f) {
                        const float nx = (static_cast<float>(pt.x) + 0.5f - vp.x) / vp.w;
                        const float ny = (static_cast<float>(pt.y) + 0.5f - vp.y) / vp.h;
                        if (nx >= 0.f && nx <= 1.f && ny >= 0.f && ny <= 1.f) {
                            companion_on_mouse_click(nx, ny);
                        }
                    }
                }
                return 0;
            }
            break;
        }
        case WM_CAPTURECHANGED: {
            if (r.dragging) companion_on_mouse_drag_state(false);
            r.lbutton_down = false;
            r.dragging = false;
            break;
        }
        case WM_RBUTTONDOWN:
            return 0;
        case WM_RBUTTONUP:
            companion_on_mouse_right_click();
            return 0;
        case WM_MOUSEWHEEL: {
            r.wheel_accum += GET_WHEEL_DELTA_WPARAM(wparam);
            const int steps = r.wheel_accum / WHEEL_DELTA;
            r.wheel_accum %= WHEEL_DELTA;
            if (steps != 0) {
                companion_on_mouse_wheel(steps);
            }
            return 0;
        }
        case WM_TIMER: {
            if (wparam == kCompanionTimerId) {
                bool should_quit = false;
                if (r.primary_process && WaitForSingleObject(r.primary_process, 0) != WAIT_TIMEOUT) {
                    should_quit = true;
                }
                CompanionWindowConfig cfg{};
                if (r.shm && shm_read_config(r.shm, &cfg)) {
                    if (cfg.want_quit != 0) {
                        should_quit = true;
                    } else {
                        companion_apply_window_config(r, cfg, /*initial=*/false);
                    }
                }
                if (should_quit) {
                    KillTimer(hwnd, kCompanionTimerId);
#ifdef NXRT_WITH_GFX
                    nxrt::platform::request_quit();
#endif
                    PostMessageW(hwnd, WM_CLOSE, 0, 0);
                }
                return 0;
            }
            break;
        }
        default:
            break;
    }

    return prev ? CallWindowProcW(prev, hwnd, msg, wparam, lparam)
                : DefWindowProcW(hwnd, msg, wparam, lparam);
}

}  // namespace

uint32_t companion_primary_pid() {
    char buf[64]{};
    const DWORD n = GetEnvironmentVariableA(kEnvCompanionPid, buf, sizeof buf);
    if (n == 0 || n >= sizeof buf) return 0;
    char* end = nullptr;
    const unsigned long v = std::strtoul(buf, &end, 10);
    if (!end || *end != '\0' || v == 0 || v > 0xffffffffUL) return 0;
    return static_cast<uint32_t>(v);
}

bool is_companion_process() {
    return companion_primary_pid() != 0;
}

void companion_configure_boot() {
    // Give the companion process its own AppUserModelID before SDL creates the window so Windows
    // shows a separate taskbar button instead of grouping it with the main xcx_boot.exe window.
    set_companion_app_user_model_id();

    const LocalConfig cfg = read_local_config();

    // Silence audio completely and discard PCM on a simulated real-time NullSink.
    nxrt::config_set("audio", "sink", "null");
    nxrt::config_set("audio", "volume", "0");
    nxrt::audio::set_muted(true);
    nxrt::audio::set_sink(std::make_shared<nxrt::audio::NullSink>());

    // Prevent mouse capture, frame generation, and pipeline-cache write contention.
    nxrt::config_set("play", "capture_mouse", "0");
    nxrt::config_set("framegen", "mode", "off");
    nxrt::config_set("nvn", "pipeline_cache_save", "0");
    nxrt::config_set("gfx", "window_width", std::to_string(cfg.width).c_str());
    nxrt::config_set("gfx", "window_height", std::to_string(cfg.height).c_str());

    // Ensure Companion never shares or mutates Primary's controls.ini even if launched manually.
    if (!std::getenv("NXRT_PLAY_CONTROLS")) {
        const uint32_t pid = companion_primary_pid();
        const stdfs::path fallback_controls =
            stdfs::temp_directory_path() /
            ("XCXCompanion_" + std::to_string(static_cast<unsigned long>(pid))) /
            "companion_controls.ini";
        if (write_companion_controls_ini(fallback_controls, cfg)) {
            nxrt::config_set("play", "controls", path_to_utf8(fallback_controls).c_str());
        }
    }
}

bool start(const Options& opt) {
    RuntimeController& r = rc();
    std::unique_lock<std::mutex> lk(r.mu);
    if (r.started) return true;

    r.opts = opt;
    r.game_hwnd = static_cast<HWND>(opt.game_hwnd);
    r.install_root = opt.install_root ? opt.install_root : ".";
    r.exefs_dir = opt.exefs_dir ? opt.exefs_dir : "";
    r.is_companion = is_companion_process();

    if (r.is_companion) {
        r.primary_pid = companion_primary_pid();
        const std::string shm_name = companion_shm_name(r.primary_pid);
        r.shm_handle = OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, shm_name.c_str());
        if (!r.shm_handle) {
            NXLOG_W(kTag, "Companion could not open shared memory %s (err=%lu)",
                    shm_name.c_str(), GetLastError());
            return false;
        }
        r.shm = static_cast<CompanionSharedMemory*>(
            MapViewOfFile(r.shm_handle, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(CompanionSharedMemory)));
        if (!r.shm || !shm_valid(r.shm)) {
            NXLOG_W(kTag, "Companion shared memory %s invalid or version mismatch", shm_name.c_str());
            close_shm(r);
            return false;
        }

        r.primary_process = OpenProcess(SYNCHRONIZE, FALSE, r.primary_pid);
        if (!live_state_init(r.exefs_dir.c_str(), r.shm, /*is_companion=*/true)) {
            if (r.primary_process) {
                CloseHandle(r.primary_process);
                r.primary_process = nullptr;
            }
            close_shm(r);
            return false;
        }

        CompanionStatus st{};
        st.companion_heartbeat_ms = GetTickCount64();
        st.companion_pid = GetCurrentProcessId();
        st.booted = 1u;
        shm_write_status(r.shm, st);

        if (r.game_hwnd && IsWindow(r.game_hwnd)) {
            r.orig_wndproc = reinterpret_cast<WNDPROC>(
                SetWindowLongPtrW(r.game_hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&companion_wndproc)));
            SetTimer(r.game_hwnd, kCompanionTimerId, 100, nullptr);
            CompanionWindowConfig cfg{};
            if (!shm_read_config(r.shm, &cfg)) {
                cfg = to_shm_config(read_local_config(), nullptr, /*want_quit=*/false);
            }
            companion_apply_window_config(r, cfg, /*initial=*/true);
        }

        r.started = true;
        NXLOG_I(kTag, "FrontierNav companion attached to Primary pid=%u (%s)",
                r.primary_pid, shm_name.c_str());
        return true;
    }

    // Primary Instance 1 initialization.
    r.primary_pid = GetCurrentProcessId();
    r.last_cfg = read_local_config();

    if (!verify_main_build_id(r.exefs_dir.c_str())) {
        if (r.last_cfg.enabled) {
            NXLOG_W(kTag, "FrontierNav companion disabled: unsupported ExeFS main Build ID");
        }
        return false;
    }

    const std::string shm_name = companion_shm_name(r.primary_pid);
    r.shm_handle = CreateFileMappingA(
        INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
        static_cast<DWORD>(sizeof(CompanionSharedMemory)), shm_name.c_str());
    if (!r.shm_handle) {
        NXLOG_W(kTag, "CreateFileMappingA(%s) failed (err=%lu)", shm_name.c_str(), GetLastError());
        return false;
    }
    r.shm = static_cast<CompanionSharedMemory*>(
        MapViewOfFile(r.shm_handle, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(CompanionSharedMemory)));
    if (!r.shm) {
        NXLOG_W(kTag, "MapViewOfFile(%s) failed (err=%lu)", shm_name.c_str(), GetLastError());
        close_shm(r);
        return false;
    }
    shm_init(r.shm, r.primary_pid);
    shm_write_config(r.shm, to_shm_config(r.last_cfg, r.game_hwnd, /*want_quit=*/false));

    // Install Primary telemetry & command hooks when enabled (or lazily inside sync()).
    if (r.last_cfg.enabled) {
        live_state_init(r.exefs_dir.c_str(), r.shm, /*is_companion=*/false);
        primary_spawn_child_locked(r);
    }

    r.started = true;
    r.stop_supervisor.store(false, std::memory_order_release);
    lk.unlock();
    r.supervisor_thread = std::thread(&primary_supervisor_loop);
    return true;
}

void sync() {
    RuntimeController& r = rc();
    std::lock_guard<std::mutex> lk(r.mu);
    if (!r.started || r.is_companion || !r.shm) return;

    const LocalConfig next_cfg = read_local_config();
    const bool was_enabled = r.last_cfg.enabled;
    r.last_cfg = next_cfg;

    if (!next_cfg.enabled) {
        r.user_closed_companion = false;
        r.logged_waiting_for_save = false;
        if (r.child_process) {
            primary_terminate_child_locked(r);
        } else {
            shm_write_config(r.shm, to_shm_config(next_cfg, r.game_hwnd, /*want_quit=*/false));
        }
        return;
    }

    // Re-enabling in F1 clears any prior manual window-close latch and ensures guest hooks are active.
    if (!was_enabled) {
        r.user_closed_companion = false;
        live_state_init(r.exefs_dir.c_str(), r.shm, /*is_companion=*/false);
    }

    shm_write_config(r.shm, to_shm_config(next_cfg, r.game_hwnd, /*want_quit=*/false));
    if (!primary_is_child_alive_locked(r) && !r.user_closed_companion) {
        primary_spawn_child_locked(r);
    }
}

void stop() {
    RuntimeController& r = rc();
    r.stop_supervisor.store(true, std::memory_order_release);
    if (r.supervisor_thread.joinable()) {
        r.supervisor_thread.join();
    }

    std::lock_guard<std::mutex> lk(r.mu);
    if (!r.started) return;

    if (r.is_companion) {
        if (r.game_hwnd && IsWindow(r.game_hwnd)) {
            KillTimer(r.game_hwnd, kCompanionTimerId);
            if (r.orig_wndproc) {
                SetWindowLongPtrW(r.game_hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(r.orig_wndproc));
                r.orig_wndproc = nullptr;
            }
        }
        live_state_shutdown();
        if (r.primary_process) {
            CloseHandle(r.primary_process);
            r.primary_process = nullptr;
        }
        close_shm(r);
        r.started = false;
        return;
    }

    primary_terminate_child_locked(r);
    live_state_shutdown();
    if (r.job_handle) {
        CloseHandle(r.job_handle);
        r.job_handle = nullptr;
    }
    close_shm(r);
    r.started = false;
}

bool running() {
    RuntimeController& r = rc();
    std::lock_guard<std::mutex> lk(r.mu);
    if (!r.started) return false;
    if (r.is_companion) return r.shm != nullptr;
    return primary_is_child_alive_locked(r);
}

void companion_on_mouse_pan(float dx_px, float dy_px, int client_w, int client_h) {
    state_companion_mouse_pan(dx_px, dy_px, client_w, client_h);
}

void companion_on_mouse_drag_state(bool dragging) {
    state_companion_mouse_drag_state(dragging);
}

void companion_on_mouse_click(float norm_x, float norm_y) {
    state_companion_mouse_click(norm_x, norm_y);
}

void companion_on_mouse_right_click() {
    state_companion_mouse_right_click();
}

void companion_on_mouse_wheel(int steps) {
    state_companion_mouse_wheel(steps);
}

}  // namespace nxrt::games::xcxns2::second_screen

#endif  // _WIN32
