#include "launcher.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <optional>
#include <set>
#include <string>
#include <system_error>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shellapi.h>
#endif

#ifdef OPENRTS_HAS_IMGUI
#include <imgui.h>
#endif

#include <openrts/core/core.hpp>
#include <openrts/core/installation.hpp>
#include <openrts/core/vfs.hpp>
#include <openrts/formats/activity.hpp>
#include <openrts/formats/route_world.hpp>
#include <openrts/formats/train_path.hpp>
#include <openrts/renderer/webgpu_context.hpp>

#include "controls_help.hpp"
#include "discord_status.hpp"
#include "file_dialog.hpp"
#include "frame_limiter.hpp"
#include "brake_settings_ui.hpp"
#include "graphics_presets_ui.hpp"
#include "sound_extras_ui.hpp"
#include "graphics_settings.hpp"
#include "key_layout.hpp"
#include "menu_style.hpp"
#include "rts_config.hpp"
#include "ui_fonts.hpp"
#include "ui_slider.hpp"
#include "ui_text.hpp"
#include "update.hpp"
#include <openrts/renderer/bc7.hpp>

#include "exit_codes.hpp"
#include "viewer_state.hpp"
#include "window_mode.hpp"

namespace openrts::game {
namespace {

#ifdef _WIN32
// MVer = 1 in RTS's registry key (core::registry_mver) by reg.exe with an
// administrator's rights: Windows asks for them; then a wait for it.
void set_mver_elevated() {
    SHELLEXECUTEINFOW info{};
    info.cbSize = sizeof info;
    info.fMask = SEE_MASK_NOCLOSEPROCESS;
    info.lpVerb = L"runas";
    info.lpFile = L"reg.exe";
    info.lpParameters = L"add \"HKLM\\SOFTWARE\\Microsoft\\Microsoft Games\\Train Simulator\\1.0\" /v MVer /t REG_DWORD /d 1 /f /reg:32";
    info.nShow = SW_HIDE;
    if (!ShellExecuteExW(&info) || info.hProcess == nullptr) return;
    WaitForSingleObject(info.hProcess, 15000);
    CloseHandle(info.hProcess);
}
#endif

// A greyed note under a setting, wrapped at the window's (or the column's)
// edge: the long ones ran past it (testers 2026-11-30, the start menu and
// the settings cut at their edges).
void disabled_note(const char* text) {
#ifdef OPENRTS_HAS_IMGUI
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextDisabled("%s", text);
    ImGui::PopTextWrapPos();
#else
    (void)text;
#endif
}

namespace fs = std::filesystem;
using viewer::remember;
using viewer::remembered;
using viewer::tr;
using viewer::trf;

[[nodiscard]] std::string utf8(const fs::path& path) {
    const auto text = path.u8string();
    return {text.begin(), text.end()};
}

[[nodiscard]] fs::path from_utf8(const std::string& text) { return fs::path(std::u8string(text.begin(), text.end())); }

[[nodiscard]] bool is_installation(const fs::path& path) {
    std::error_code error;
    return !path.empty() && fs::is_directory(path / "ROUTES", error);
}

[[nodiscard]] std::string lower(std::string text) {
    for (auto& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return text;
}

[[nodiscard]] int remembered_int(const char* key, const int fallback) {
    const auto value = remembered(key);
    if (!value) return fallback;
    try {
        return std::stoi(*value);
    } catch (...) {
        return fallback;
    }
}

[[nodiscard]] float remembered_float(const char* key, const float fallback) {
    const auto value = remembered(key);
    if (!value) return fallback;
    try {
        return std::stof(*value);
    } catch (...) {
        return fallback;
    }
}

// A command-line argument for CreateProcess (the C runtime's parsing).
[[nodiscard]] std::string quoted(const std::string& argument) {
    if (!argument.empty() && argument.find_first_of(" \t\"") == std::string::npos) return argument;
    std::string out = "\"";
    std::size_t slashes = 0;
    for (const char c : argument) {
        if (c == '\\') {
            ++slashes;
            continue;
        }
        if (c == '"') out.append(slashes * 2 + 1, '\\');
        else out.append(slashes, '\\');
        slashes = 0;
        out += c;
    }
    out.append(slashes * 2, '\\');
    out += '"';
    return out;
}

// Text without the spaces around it.
[[nodiscard]] std::string trimmed(const std::string& text) {
    const auto first = text.find_first_not_of(" \t");
    if (first == std::string::npos) return {};
    return text.substr(first, text.find_last_not_of(" \t") - first + 1);
}

// The characters (not the bytes) of UTF-8 text.
[[nodiscard]] std::size_t characters(const std::string& text) {
    return static_cast<std::size_t>(
        std::count_if(text.begin(), text.end(), [](const char c) { return (static_cast<unsigned char>(c) & 0xC0u) != 0x80u; }));
}

// A list kept in viewer_state.ini as one value: "a;b;c".
[[nodiscard]] std::vector<std::string> split_list(const std::string& text) {
    std::vector<std::string> list;
    std::size_t from = 0;
    while (from <= text.size()) {
        const auto end = (std::min)(text.find(';', from), text.size());
        if (auto item = trimmed(text.substr(from, end - from)); !item.empty()) list.push_back(std::move(item));
        from = end + 1;
    }
    return list;
}

[[nodiscard]] std::string join_list(const std::vector<std::string>& list) {
    std::string text;
    for (const auto& item : list) text += (text.empty() ? "" : ";") + item;
    return text;
}

template <std::size_t N>
void set_text(std::array<char, N>& buffer, const std::string& text) {
    buffer.fill(0);
    std::copy_n(text.begin(), (std::min)(text.size(), N - 1), buffer.begin());
}

constexpr const char* season_keys[] = {"spring", "summer", "autumn", "winter"};
constexpr const char* season_names[] = {"Spring", "Summer", "Autumn", "Winter"};
// RTS's three, then openRTS's thunderstorm (rain with lightning).
constexpr const char* weather_keys[] = {"clear", "snow", "rain", "storm"};
constexpr const char* weather_names[] = {"Clear", "Snow", "Rain", "Thunderstorm"};
constexpr const char* start_names[] = {"Running", "Switched on", "Cold"};
// Where the player starts (--spawn); the last one: no train, a flight over the route.
constexpr const char* spawn_names[] = {"In the cab", "Beside the car", "Above the train", "No train (fly over the route)"};
constexpr const char* spawn_keys[] = {"cab", "car", "above", "none"};
constexpr int beside_the_car = 1;
constexpr int no_train = 3;

// The menu's tabs, remembered by their keys.
// info: the version, the project's links and the keys (until 2026-11-14 a
// Controls tab of the keys alone, remembered as "controls").
enum class Tab { single, network, settings, graphics, info };
constexpr const char* tab_keys[] = {"single", "network", "settings", "graphics", "info"};
constexpr const char* discord_invite = "https://discord.gg/NGTU7mKJXZ";
constexpr const char* project_page = "https://github.com/SmileDoge/openRTS";
constexpr int tab_count = static_cast<int>(std::size(tab_keys));

// How far the running game got in joining a server: its "status:" lines in
// openrts.log (viewer/src/main.cpp, report_status).
enum class NetStep { none, connecting, waiting, loading, playing, failed };

// Where the player is when the dispatcher assigns his train: in the cab
// (--spawn cab), or as before (the camera follows the train from above).
constexpr const char* net_spawn_names[] = {"In the cab", "Above the train"};
// Who joins: a driver, or the dispatcher's console (an openRTS server).
constexpr const char* net_role_names[] = {"Driver", "Dispatcher (console)"};
constexpr const char* net_role_keys[] = {"driver", "dispatcher"};
constexpr int net_role_dispatcher = 1;
// The dispatcher's console in the game (an openRTS server's): hidden from
// 2026-11-09 until the server was done, shown since 2026-11-21. From another
// computer it logs in with the server's dispatcher password.
constexpr bool console_role_shown = true;
constexpr const char* net_spawn_keys[] = {"cab", "above"};
constexpr int net_spawn_cab = 0;

constexpr std::size_t nick_limit = 15;  // RTS takes a nick of 1 to 15 characters (docs/net.md)
constexpr std::size_t servers_kept = 8; // the servers joined before

#ifdef OPENRTS_HAS_IMGUI
using viewer::menu::begin_form;
using viewer::menu::form_row;
using viewer::menu::hint;
using viewer::menu::MenuStyle;
using viewer::menu::panel_flags;
using viewer::menu::warning;
#endif

} // namespace

struct Launcher::State {
    fs::path exe_dir;
    fs::path root;
    std::array<char, 1024> root_text{};
    std::shared_ptr<core::Vfs> vfs;
    std::vector<std::string> routes;      // the folders (remembered, given to the game)
    std::vector<std::string> route_names; // shown: the .trk's Name, else the folder
    std::vector<std::string> consists;
    std::vector<std::string> consist_search; // viewer::search_form(consists[i])
    std::vector<formats::TrainPath> paths;
    int route = -1, consist = -1, path = -1; // -1 path: the route's first
    std::array<char, 128> filter{};
    int minutes = 12 * 60;
    int season = 1, weather = 0, start = 0; // start: running, on, cold
    int spawn = 0;                          // spawn_names
    std::vector<std::string> situations;    // saved for the chosen route (the game's Train window)
    int situation = -1;                     // -1: none
    // Saved games of the chosen route (the game's panel, F2), the newest
    // first: one chosen starts the game from it, as RTS's Load did.
    std::vector<std::string> saves;
    int save = -1;                          // -1: a new game
    // The chosen route's RTS scenarios (RTS_ACT/*.act); one chosen sets the
    // trains, the time, season and weather and the start (-1: none).
    std::vector<formats::ActivityFile> activities;
    int activity = -1;
    bool sound = true;
    // The train on chocks at both ends when its consist has none (--chocks).
    bool chocks = false;
    bool vr = false; // the game in a headset (--vr, docs/vr.md)
    int vr_scale = 150; // its resolution, % of the headset's recommended (--vr-scale)
    float volume = 0.5f;
    bool vsync = true;
    // The brakes, the game's Train window's too (brake_settings_ui.hpp).
    viewer::BrakeSettings brakes;
    // The graphics settings, the game's panel's too (graphics_settings.hpp):
    // each change written at once, only what changed.
    viewer::GraphicsSettings graphics;
    viewer::OwnPresetsUi own_presets; // the presets of one's own, to share
    std::optional<float> fov; // "fov", else RTS's config.ini
    int fps_limit = 0; // the game's FPS limit, shared with its panel ("fps_limit"): 0 none, 30..500
    viewer::WindowMode window_mode = viewer::WindowMode::windowed; // the game's window ("window_mode"), shared with its panel
    std::string status;
    bool registry_missing = false; // "From the registry" found nothing
    // MVer = 1 in RTS's registry key (core/installation.hpp), read once;
    // "Set MVer" pressed and still not 1.
    std::optional<std::optional<bool>> mver;
    bool mver_failed = false;
    Tab tab = Tab::single;
    bool select_tab = true; // the tab bar is told to show `tab` on the next frame
    // Network play: the server ("host[:port]", port 800 when none is given),
    // the nick, the servers joined before (newest first).
    std::array<char, 256> address{};
    std::array<char, 64> nick{};
    std::vector<std::string> servers;
    int net_spawn = 1; // net_spawn_names
    int net_role = 0;  // net_role_names
    bool net_no_train = false; // in without a train (--mp-no-train)
    // The dispatcher's password for a server elsewhere (not kept: passed to
    // the game in OPENRTS_MP_PASSWORD, off its command line).
    std::array<char, 64> password{};
    // An own server: openrts-server.exe started from here with the RTS
    // folder; its window takes the rest, the port too (docs/server.md).
    // The running game; for a network game, how far it got in joining.
    bool network_game = false;
    bool cancelled = false;
    NetStep net_step = NetStep::none;
    std::string net_reason;             // the failed status's word
    std::string net_detail;             // the route while waiting; the failure's detail
    std::string net_address, net_nick;  // what the game was started with
    std::uint64_t log_read = 0;         // bytes of openrts.log read
    std::string log_line;               // its unfinished last line
    std::chrono::steady_clock::time_point next_log_check{};
    // The route's situations are read again now and then: one saved in the
    // game (its Train window) shows up without choosing the route again.
    std::chrono::steady_clock::time_point next_situation_scan{};
#ifdef _WIN32
    HANDLE process = nullptr;
    HANDLE server_process = nullptr; // openrts-server.exe started here
#endif
    // Updates (update.hpp): a check at the start ("update_check"), the offer
    // as a modal window; a version skipped there ("update_skip") is not
    // offered at the start again.
    update::Updater updater;
    bool update_check = true;
    bool update_started = false;  // the start's check asked
    bool update_manual = false;   // "Check now": offered even when skipped
    bool update_popup = false;    // the offer opens on the next frame
    bool update_dev = false;      // a build folder of the sources: told, not replaced
    bool update_writable = true;  // the game's folder can be written to
    update::Updater::Stage update_seen = update::Updater::Stage::idle;
    bool restart = false;         // installed: the menu closes and starts again
    std::chrono::steady_clock::time_point old_files_again{}; // the last update's .old files deleted once more

    [[nodiscard]] fs::path update_folder() const { return viewer::user_data_directory() / "update"; }
    [[nodiscard]] fs::path old_files() const { return update_folder() / "old_files.txt"; }
    void offer_update() {
        update_dev = update::development_build(exe_dir);
        update_writable = !update_dev && update::folder_writable(exe_dir);
        update_popup = true;
    }
    void poll_update();
    void draw_update_popup();
    void draw_update_settings(float label_width);

    // "What's new" (update::parse_changelog): the CHANGELOG.md beside the
    // program (a build of the sources: the sources'). Shown once for a
    // version (remembered as "whats_new_seen"): after an update, what changed
    // since the version before it; never at a player's first start (no RTS
    // folder chosen yet). The Information tab shows every version, folded.
    std::vector<update::VersionChanges> whats_new;
    bool whats_new_all = false;      // every version, folded (the Information tab's)
    bool whats_new_popup = false;    // opens on the next frame
    bool whats_new_at_start = true;  // off for --capture
    bool whats_new_checked = false;
    std::optional<std::string> updated_from; // --updated <version>
    std::string whats_new_error;     // no CHANGELOG.md found
    [[nodiscard]] std::string changelog_text() const {
        std::error_code error;
        auto folder = exe_dir;
        for (int up = 0; up < 5 && !folder.empty(); ++up, folder = folder.parent_path()) {
            const auto file = folder / "CHANGELOG.md";
            if (!fs::is_regular_file(file, error)) continue;
            std::ifstream in(file, std::ios::binary);
            return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
        }
        return {};
    }
    void check_whats_new();
    void open_whats_new_all();
    void draw_whats_new_popup();

    // openrts-ace (tools/ace): beside the game in a release's tools\, in a
    // build's tools\ace\Release\; empty when neither is there.
    std::string ace_status;
    [[nodiscard]] fs::path ace_tool() const {
        std::error_code error;
        for (const auto& candidate : {exe_dir / "tools" / "openrts-ace.exe",
                                      exe_dir.parent_path().parent_path() / "tools" / "ace" / "Release" / "openrts-ace.exe"}) {
            if (fs::exists(candidate, error)) return candidate;
        }
        return {};
    }
    // Runs it with `arguments`, no window, waiting up to 10 s: its exit code
    // (-1: did not start or finish).
    [[nodiscard]] int run_ace_tool(const std::string& arguments) const {
#ifdef _WIN32
        const auto tool = ace_tool();
        if (tool.empty()) return -1;
        std::wstring line = L"\"" + tool.wstring() + L"\" " + from_utf8(arguments).wstring();
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        PROCESS_INFORMATION info{};
        if (!CreateProcessW(nullptr, line.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &info)) return -1;
        DWORD code = static_cast<DWORD>(-1);
        if (WaitForSingleObject(info.hProcess, 10000) == WAIT_OBJECT_0) GetExitCodeProcess(info.hProcess, &code);
        CloseHandle(info.hThread);
        CloseHandle(info.hProcess);
        return static_cast<int>(code);
#else
        (void)arguments;
        return -1;
#endif
    }
    void draw_ace_settings();

    [[nodiscard]] bool running() const {
#ifdef _WIN32
        return process != nullptr;
#else
        return false;
#endif
    }
    [[nodiscard]] bool server_running() const {
#ifdef _WIN32
        return server_process != nullptr;
#else
        return false;
#endif
    }

    // A network game still joining: it can be cancelled.
    [[nodiscard]] bool joining() const noexcept {
        return network_game && (net_step == NetStep::connecting || net_step == NetStep::waiting || net_step == NetStep::loading);
    }

    void set_root(const fs::path& folder) {
        root = folder;
        set_text(root_text, utf8(root));
    }

    void load_settings() {
        viewer::apply_settings_defaults();
        fs::path folder;
        if (const auto value = remembered("root"); value && is_installation(from_utf8(*value))) folder = from_utf8(*value);
        if (folder.empty()) {
            // The openRTS folder sits in the RTS installation; or a build folder below it.
            std::error_code error;
            std::vector<fs::path> starts{fs::current_path(error), exe_dir};
            for (auto from : starts) {
                for (int up = 0; up < 6 && !from.empty() && folder.empty(); ++up) {
                    if (is_installation(from)) folder = from;
                    from = from.parent_path();
                }
            }
        }
        // Else the one Windows knows of (RTS's own key, MDD Launcher's too).
        if (folder.empty()) {
            if (const auto registered = core::registered_installation()) folder = *registered;
        }
        set_root(folder);
        minutes = std::clamp(remembered_int("launcher_time", 12 * 60), 0, 24 * 60 - 1);
        season = std::clamp(remembered_int("launcher_season", 1), 0, 3);
        weather = std::clamp(remembered_int("launcher_weather", 0), 0, 3);
        start = std::clamp(remembered_int("launcher_start", 0), 0, 2);
        sound = remembered_int("launcher_sound", 1) != 0;
        chocks = remembered_int("launcher_chocks", 0) != 0;
        vr = remembered_int("launcher_vr", 0) != 0;
        vr_scale = std::clamp(remembered_int("launcher_vr_scale", 150), 50, 250);
        volume = std::clamp(remembered_float("volume", 0.5f), 0.0f, 1.0f);
        viewer::set_mouse_sensitivity(remembered_float("mouse_sensitivity", 1.0f));
        viewer::set_mouse_smoothing(remembered_float("mouse_smoothing_ms", viewer::default_mouse_smoothing));
        viewer::set_mouse_lock(remembered_int("mouse_lock", 0) != 0);
        viewer::set_head_motion(remembered_float("head_motion", viewer::default_head_motion));
        viewer::set_background_sound(viewer::parse_background_sound(remembered("background_sound").value_or("").c_str()));
        viewer::set_rail_joint_layout(viewer::parse_rail_joint_layout(remembered("rail_joints").value_or("openrts").c_str()));
        viewer::set_body_motion_model(viewer::parse_body_motion_model(remembered("body_motion").value_or("openrts").c_str()));
        vsync = remembered_int("launcher_vsync", 1) != 0;
        brakes = viewer::load_brake_settings();
        load_graphics();
        spawn = std::clamp(remembered_int("launcher_spawn", 0), 0, no_train);
        fps_limit = viewer::clamp_fps_limit(remembered_int("fps_limit", 0));
        window_mode = viewer::parse_window_mode(remembered("window_mode").value_or("")).value_or(viewer::WindowMode::windowed);
        if (const auto value = remembered("launcher_tab")) {
            for (int i = 0; i < tab_count; ++i)
                if (*value == tab_keys[i]) tab = static_cast<Tab>(i);
            if (*value == "controls") tab = Tab::info;
        }
        set_text(address, remembered("mp_address").value_or("127.0.0.1"));
        set_text(nick, remembered("mp_nick").value_or(""));
        servers = split_list(remembered("mp_servers").value_or(""));
        if (const auto value = remembered("mp_spawn")) {
            for (int i = 0; i < 2; ++i)
                if (*value == net_spawn_keys[i]) net_spawn = i;
        }
        net_no_train = remembered("mp_no_train").value_or("0") == "1";
        if (const auto value = remembered("mp_role"); value && console_role_shown) {
            for (int i = 0; i < 2; ++i)
                if (*value == net_role_keys[i]) net_role = i;
        }
    }

    // The graphics settings as kept (at the start, and after the game, whose
    // panel may have changed them).
    void load_graphics() {
        graphics = viewer::load_graphics_settings();
        fov.reset();
        if (const auto value = remembered("fov")) {
            char* end = nullptr;
            const float read = std::strtof(value->c_str(), &end);
            if (end != value->c_str()) fov = std::clamp(read, 15.0f, 100.0f);
        }
    }

    // The field of view the game takes: the remembered one, else RTS's
    // (its config.ini read once a folder), else the game's own.
    fs::path fov_root;
    float rts_fov = 48.7f;
    [[nodiscard]] float game_fov() {
        if (fov) return *fov;
        if (fov_root != root) {
            fov_root = root;
            rts_fov = 48.7f;
            if (!root.empty())
                if (const auto rts = viewer::rts_config_value(viewer::read_rts_config(root), "fov")) rts_fov = std::clamp(*rts, 15.0f, 100.0f);
        }
        return rts_fov;
    }

    void save_settings() const {
        remember("root", utf8(root));
        if (route >= 0) remember("launcher_route", routes[static_cast<std::size_t>(route)]);
        if (consist >= 0) remember("launcher_consist", consists[static_cast<std::size_t>(consist)]);
        remember("launcher_path", path >= 0 ? paths[static_cast<std::size_t>(path)].file : std::string());
        remember("launcher_time", std::to_string(minutes));
        remember("launcher_season", std::to_string(season));
        remember("launcher_weather", std::to_string(weather));
        remember("launcher_start", std::to_string(start));
        remember("launcher_sound", sound ? "1" : "0");
        remember("launcher_chocks", chocks ? "1" : "0");
        remember("launcher_vr", vr ? "1" : "0");
        remember("launcher_vr_scale", std::to_string(vr_scale));
        remember("volume", std::to_string(volume));
        remember("launcher_vsync", vsync ? "1" : "0");
        remember("launcher_spawn", std::to_string(spawn));
        remember("launcher_situation", situation >= 0 ? situations[static_cast<std::size_t>(situation)] : std::string());
        remember("launcher_tab", tab_keys[static_cast<int>(tab)]);
        remember("mp_address", address_text());
        remember("mp_nick", nick_text());
        remember("mp_servers", join_list(servers));
        remember("mp_spawn", net_spawn_keys[net_spawn]);
        remember("mp_role", net_role_keys[net_role]);
        remember("mp_no_train", net_no_train ? "1" : "0");
    }

    void scan() {
        routes.clear();
        route_names.clear();
        consists.clear();
        paths.clear();
        route = consist = path = -1;
        vfs.reset();
        status.clear();
        if (!is_installation(root)) {
            status = tr("There is no ROUTES folder here: give the RTS folder.");
            return;
        }
        vfs = std::make_shared<core::Vfs>();
        core::mount_installation(*vfs, root, core::load_installation_config(root));
        vfs->build_index();
        if (const auto folder = core::VirtualPath::parse("ROUTES")) {
            for (const auto& entry : vfs->list(*folder)) {
                if (!entry.directory) continue;
                bool track = false;
                for (const auto& file : vfs->list(entry.path))
                    if (!file.directory && lower(std::string(file.path.filename())).ends_with(".trk")) track = true;
                if (!track) continue;
                routes.emplace_back(entry.path.filename());
                // The route's Name as RTS's menu shows it (a converted ZDS
                // route's "Kyiv-Poltava (ZDS)"), else its folder.
                std::string shown;
                try {
                    shown = formats::load_route_definition(*vfs, entry.path).name;
                } catch (const std::exception&) {
                }
                route_names.push_back(shown.empty() ? routes.back() : shown);
            }
        }
        std::set<std::string> seen;
        std::vector<core::VirtualPath> stack;
        for (const auto* name : {"TRAINS/CONSISTS_RTS", "TRAINS/CONSISTS"})
            if (const auto folder = core::VirtualPath::parse(name)) stack.push_back(*folder);
        while (!stack.empty()) {
            const auto folder = stack.back();
            stack.pop_back();
            for (const auto& entry : vfs->list(folder)) {
                if (entry.directory) {
                    stack.push_back(entry.path);
                    continue;
                }
                std::string name(entry.path.filename());
                if (lower(name).ends_with(".con")) {
                    name.resize(name.size() - 4);
                    if (seen.insert(core::fold_case(name)).second) consists.push_back(name);
                }
            }
        }
        const auto by_name = [](const std::string& a, const std::string& b) { return core::fold_case(a) < core::fold_case(b); };
        std::sort(routes.begin(), routes.end(), by_name);
        std::sort(consists.begin(), consists.end(), by_name);
        consist_search.clear();
        for (const auto& name : consists) consist_search.push_back(viewer::search_form(name));
        const auto find = [](const std::vector<std::string>& list, const std::optional<std::string>& name) {
            if (!name) return -1;
            for (std::size_t i = 0; i < list.size(); ++i)
                if (core::fold_case(list[i]) == core::fold_case(*name)) return static_cast<int>(i);
            return -1;
        };
        route = find(routes, remembered("launcher_route"));
        consist = find(consists, remembered("launcher_consist"));
        load_paths();
        if (const auto wanted = remembered("launcher_path"); wanted && !wanted->empty()) {
            for (std::size_t i = 0; i < paths.size(); ++i)
                if (lower(paths[i].file) == lower(*wanted)) path = static_cast<int>(i);
        }
        if (routes.empty()) status = tr("No routes in this folder.");
    }

    [[nodiscard]] fs::path situation_folder() const {
        return route < 0 ? fs::path{} : viewer::user_data_directory() / "situations" / routes[static_cast<std::size_t>(route)];
    }

    // The chosen route's saved situations, by name.
    [[nodiscard]] std::vector<std::string> scan_situations() const {
        std::vector<std::string> found;
        if (route < 0) return found;
        std::error_code error;
        for (const auto& entry : fs::directory_iterator(situation_folder(), error)) {
            if (entry.path().extension() == ".situation") found.push_back(utf8(entry.path().stem()));
        }
        std::sort(found.begin(), found.end());
        return found;
    }

    [[nodiscard]] fs::path saves_folder() const {
        return route < 0 ? fs::path{} : viewer::user_data_directory() / "saves" / routes[static_cast<std::size_t>(route)];
    }
    // The chosen route's saved games by name, the newest first.
    [[nodiscard]] std::vector<std::string> scan_saves() const {
        std::vector<std::pair<fs::file_time_type, std::string>> found;
        std::error_code error;
        if (route < 0) return {};
        for (const auto& entry : fs::directory_iterator(saves_folder(), error))
            if (entry.path().extension() == ".save") found.emplace_back(entry.last_write_time(error), utf8(entry.path().stem()));
        std::sort(found.begin(), found.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
        std::vector<std::string> names;
        for (auto& [_, name] : found) names.push_back(std::move(name));
        return names;
    }
    void refresh_saves() {
        auto found = scan_saves();
        if (found == saves) return;
        const auto chosen = save >= 0 && save < static_cast<int>(saves.size()) ? saves[static_cast<std::size_t>(save)] : std::string();
        saves = std::move(found);
        save = -1;
        for (std::size_t i = 0; i < saves.size() && !chosen.empty(); ++i)
            if (saves[i] == chosen) save = static_cast<int>(i);
    }

    // The route's saved situations, the remembered one chosen again.
    void load_situations() {
        situations = scan_situations();
        situation = -1;
        if (const auto wanted = remembered("launcher_situation"); wanted && !wanted->empty()) {
            for (std::size_t i = 0; i < situations.size(); ++i)
                if (situations[i] == *wanted) situation = static_cast<int>(i);
        }
    }

    // The situations read again (saved or deleted meanwhile), the chosen
    // one kept while it is there.
    void refresh_situations() {
        auto found = scan_situations();
        if (found == situations) return;
        const auto chosen = situation >= 0 ? situations[static_cast<std::size_t>(situation)] : std::string();
        situations = std::move(found);
        situation = -1;
        for (std::size_t i = 0; i < situations.size() && !chosen.empty(); ++i)
            if (situations[i] == chosen) situation = static_cast<int>(i);
    }

    // A consist is wanted: not when the trains come from a scenario or a
    // situation, or there is no train.
    [[nodiscard]] bool consist_used() const noexcept { return spawn != no_train && situation < 0 && activity < 0 && save < 0; }
    [[nodiscard]] bool ready() const noexcept { return route >= 0 && (save >= 0 || !consist_used() || consist >= 0); }
    [[nodiscard]] const formats::ActivityFile* chosen_activity() const noexcept {
        return activity >= 0 && activity < static_cast<int>(activities.size()) ? &activities[static_cast<std::size_t>(activity)] : nullptr;
    }

    [[nodiscard]] std::string address_text() const { return trimmed(address.data()); }
    [[nodiscard]] std::string nick_text() const { return trimmed(nick.data()); }
    [[nodiscard]] bool nick_fits() const {
        const auto length = characters(nick_text());
        return length >= 1 && length <= nick_limit;
    }
    // A server can be joined: the RTS folder (the server's route is opened
    // from it), an address and a nick.
    [[nodiscard]] bool network_ready() const { return vfs != nullptr && !address_text().empty() && nick_fits(); }
    [[nodiscard]] bool ready_for(const Tab which) const { return which == Tab::network ? network_ready() : ready(); }

    void load_paths() {
        load_situations();
        saves = scan_saves();
        save = -1;
        paths.clear();
        path = -1;
        activities.clear();
        activity = -1;
        if (!vfs || route < 0) return;
        if (const auto folder = core::VirtualPath::parse("ROUTES/" + routes[static_cast<std::size_t>(route)])) {
            activities = formats::load_activities(*vfs, *folder);
            std::erase_if(activities, [](const formats::ActivityFile& file) { return !file.activity.ok(); });
            paths = formats::load_train_paths(*vfs, *folder);
            std::erase_if(paths, [](const formats::TrainPath& p) { return !p.ok(); });
            std::sort(paths.begin(), paths.end(), [](const formats::TrainPath& a, const formats::TrainPath& b) {
                return lower(a.name.empty() ? a.file : a.name) < lower(b.name.empty() ? b.file : b.name);
            });
        }
    }

    // The port the own server's window was last started with (its
    // server_window.ini, in the same user data folder); 800 by default.
    [[nodiscard]] static int own_server_port() {
        std::ifstream in(viewer::user_data_directory() / "server_window.ini");
        for (std::string line; std::getline(in, line);) {
            if (!line.starts_with("port=")) continue;
            const int port = std::atoi(line.c_str() + 5);
            if (port > 0 && port <= 65535) return port;
        }
        return 800;
    }

    [[nodiscard]] fs::path server_exe() const {
        const std::vector<fs::path> candidates{
            exe_dir / "openrts-server.exe",
            exe_dir.parent_path().parent_path() / "server" / exe_dir.filename() / "openrts-server.exe",
        };
        std::error_code error;
        for (const auto& candidate : candidates)
            if (fs::is_regular_file(candidate, error)) return candidate;
        return {};
    }

    [[nodiscard]] fs::path game_exe() const {
        const std::vector<fs::path> candidates{
            exe_dir / "openrts_viewer.exe",
            exe_dir.parent_path().parent_path() / "viewer" / exe_dir.filename() / "openrts_viewer.exe",
        };
        std::error_code error;
        for (const auto& candidate : candidates)
            if (fs::is_regular_file(candidate, error)) return candidate;
        return {};
    }

    // The game's command line for a tab's choice (empty: not ready, or no
    // game); `editor`: the map editor on the chosen route (docs/editor.md),
    // the route all it needs.
    [[nodiscard]] std::string command_line(const Tab which, const bool editor = false) const {
        if (editor ? route < 0 : !ready_for(which)) return {};
        const auto exe = game_exe();
        if (exe.empty()) return {};
        std::vector<std::string> args{utf8(exe), "--window"};
        if (editor) {
            args.insert(args.end(), {"--route", routes[static_cast<std::size_t>(route)], "--root", utf8(root), "--editor"});
        } else if (which == Tab::network) {
            // The route, its season and weather, the time and the train are the server's.
            args.insert(args.end(), {"--mp-connect", address_text(), "--mp-nick", nick_text(), "--root", utf8(root)});
            if (net_role == net_role_dispatcher) {
                args.push_back("--mp-console");
            } else {
                if (net_spawn == net_spawn_cab) args.insert(args.end(), {"--spawn", "cab"});
                if (net_no_train) args.push_back("--mp-no-train");
            }
        } else {
            args.insert(args.end(), {"--route", routes[static_cast<std::size_t>(route)], "--root", utf8(root)});
            if (save >= 0 && save < static_cast<int>(saves.size())) {
                // A saved game: its scenario, trains, clock and weather are in
                // the file (the game reads them from it).
                args.insert(args.end(), {"--load", utf8(saves_folder() / from_utf8(saves[static_cast<std::size_t>(save)] + ".save"))});
            } else if (const auto* chosen = chosen_activity()) {
                // The scenario sets the trains, the start, the time, season
                // and weather (the game reads them from it).
                args.insert(args.end(), {"--activity", chosen->file});
            } else if (situation >= 0) {
                args.insert(args.end(), {"--situation", utf8(situation_folder() / from_utf8(situations[static_cast<std::size_t>(situation)] + ".situation"))});
            } else if (consist_used()) {
                args.insert(args.end(), {"--consist", consists[static_cast<std::size_t>(consist)]});
                if (path >= 0) {
                    args.push_back("--path");
                    args.push_back(paths[static_cast<std::size_t>(path)].file);
                }
            }
            if (!chosen_activity() && save < 0) {
                if (spawn != no_train) args.insert(args.end(), {"--spawn", spawn_keys[spawn]});
                char time[16];
                std::snprintf(time, sizeof time, "%02d:%02d", minutes / 60, minutes % 60);
                args.insert(args.end(), {"--time", time, "--season", season_keys[season], "--weather", weather_keys[weather]});
                if (start == 1) args.insert(args.end(), {"--start", "on"});
                if (start == 2) args.insert(args.end(), {"--start", "cold"});
                if (chocks) args.push_back("--chocks");
            }
        }
        if (sound) {
            args.insert(args.end(), {"--volume", std::to_string(volume)});
        } else {
            args.push_back("--no-sound");
        }
        if (graphics.msaa != 4) args.insert(args.end(), {"--msaa", std::to_string(graphics.msaa)});
        if (!vsync) args.push_back("--no-vsync");
        if (graphics.experimental) args.push_back("--experimental");
        if (graphics.hdr) args.push_back("--hdr");
        // HDR output and VR: not in the editor (its panels are drawn in SDR).
        if (graphics.hdr && graphics.hdr_output && !editor)
            args.insert(args.end(), {"--hdr-output", "--hdr-paper-white", std::to_string(graphics.hdr_paper_white), "--hdr-peak",
                                     std::to_string(graphics.hdr_peak)});
#ifdef OPENRTS_HAS_XR
        if (vr && !editor) args.insert(args.end(), {"--vr", "--vr-scale", std::to_string(vr_scale / 100.0f)});
#endif
        std::string command;
        for (const auto& a : args) command += (command.empty() ? "" : " ") + quoted(a);
        return command;
    }

    // What the running network game is doing, or why it could not join.
    [[nodiscard]] std::string net_message() const {
        switch (net_step) {
        case NetStep::none: return {};
        case NetStep::connecting: return trf("Connecting to %s...", net_address.c_str());
        case NetStep::waiting:
            return trf("On the server, route %s. Waiting for a train: the dispatcher assigns one to %s on the console.", net_detail.c_str(),
                       net_nick.c_str());
        case NetStep::loading: return tr("A train is assigned: loading the world and the route...");
        case NetStep::playing: return trf("In the game on %s. The menu comes back when it is closed.", net_address.c_str());
        case NetStep::failed: break;
        }
        if (net_reason == "unreachable") return trf("The server %s does not answer: check the address and the port.", net_address.c_str());
        if (net_reason == "refused") {
            if (net_detail == "nick") return trf("The nick %s is in use on the server: choose another.", net_nick.c_str());
            if (net_detail == "full") return tr("The server takes no new players: all its places are taken, or it lets nobody new in.");
            if (net_detail == "version") return tr("The server speaks another protocol version (RTS's is 101).");
            if (net_detail == "console") return tr("The server lets in the dispatcher from another computer only with its dispatcher password, and it has none set.");
            if (net_detail == "password") return tr("The dispatcher password is wrong.");
            return trf("The server refused the login (code %s).", net_detail.c_str());
        }
        if (net_reason == "closed") return tr("The server closed the connection.");
        if (net_reason == "no-world") return tr("The server did not send the world.");
        if (net_reason == "timeout") return tr("No train was assigned in 30 minutes.");
        if (net_reason == "no-route") return trf("The server plays route %s, and it is not in the RTS folder.", net_detail.c_str());
        return trf("The game could not join the server: see openrts.log in %s.", utf8(viewer::user_data_directory()).c_str());
    }

    // A "status: <word> [detail]" line of the game (viewer/src/main.cpp).
    void take_status(const std::string& line) {
        constexpr std::string_view prefix = "status: ";
        if (!line.starts_with(prefix)) return;
        const auto rest = line.substr(prefix.size());
        const auto space = rest.find(' ');
        const auto word = rest.substr(0, space);
        const auto detail = space == std::string::npos ? std::string() : rest.substr(space + 1);
        if (word == "connecting") {
            net_step = NetStep::connecting;
        } else if (word == "waiting") {
            net_step = NetStep::waiting;
            net_detail = detail;
        } else if (word == "loading") {
            net_step = NetStep::loading;
        } else if (word == "playing") {
            net_step = NetStep::playing;
        } else {
            net_step = NetStep::failed;
            net_reason = word;
            net_detail = detail;
        }
        status = net_message();
    }

    // The game's new lines in openrts.log, for its status lines.
    void read_log() {
#ifdef _WIN32
        const auto log_path = viewer::user_data_directory() / L"openrts.log";
        const HANDLE file = CreateFileW(log_path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) return;
        LARGE_INTEGER at{};
        at.QuadPart = static_cast<LONGLONG>(log_read);
        if (SetFilePointerEx(file, at, nullptr, FILE_BEGIN)) {
            char buffer[16384];
            DWORD got = 0;
            while (ReadFile(file, buffer, sizeof buffer, &got, nullptr) && got > 0) {
                log_read += got;
                log_line.append(buffer, got);
                for (auto end = log_line.find('\n'); end != std::string::npos; end = log_line.find('\n')) {
                    auto line = log_line.substr(0, end);
                    log_line.erase(0, end + 1);
                    if (!line.empty() && line.back() == '\r') line.pop_back();
                    take_status(line);
                }
            }
        }
        CloseHandle(file);
#endif
    }

    void launch(const Tab which, const bool editor = false) {
        if (running() || (editor ? route < 0 : !ready_for(which))) return;
        const auto command = command_line(which, editor);
        if (command.empty()) {
            status = tr("openrts_viewer.exe is not found next to the menu.");
            return;
        }
        network_game = which == Tab::network && !editor;
        cancelled = false;
        net_step = network_game ? NetStep::connecting : NetStep::none;
        net_reason.clear();
        net_detail.clear();
        net_address = address_text();
        net_nick = nick_text();
        log_read = 0;
        log_line.clear();
        if (network_game) {
            std::erase(servers, net_address);
            servers.insert(servers.begin(), net_address);
            if (servers.size() > servers_kept) servers.resize(servers_kept);
        }
        save_settings();
#ifdef _WIN32
        const int length = MultiByteToWideChar(CP_UTF8, 0, command.c_str(), -1, nullptr, 0);
        std::wstring wide(static_cast<std::size_t>((std::max)(length, 1)), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, command.c_str(), -1, wide.data(), length);
        // The game's console output goes to openrts.log beside the settings
        // (no console window); a network game's steps are read back from it.
        SECURITY_ATTRIBUTES inherit{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
        const auto log_path = viewer::user_data_directory() / L"openrts.log";
        // The last two runs' logs kept beside it (openrts.1.log, then
        // openrts.2.log): a player who starts the game again has not lost
        // what happened (testers 2026-11-21: a helper's log, needed for a
        // network bug, was gone once he logged in again).
        {
            const auto older = viewer::user_data_directory() / L"openrts.2.log";
            const auto old = viewer::user_data_directory() / L"openrts.1.log";
            MoveFileExW(old.c_str(), older.c_str(), MOVEFILE_REPLACE_EXISTING);
            MoveFileExW(log_path.c_str(), old.c_str(), MOVEFILE_REPLACE_EXISTING);
        }
        const HANDLE log = CreateFileW(log_path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit,
                                       CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        STARTUPINFOW startup{};
        startup.cb = sizeof startup;
        if (log != INVALID_HANDLE_VALUE) {
            startup.dwFlags = STARTF_USESTDHANDLES;
            startup.hStdOutput = log;
            startup.hStdError = log;
            startup.hStdInput = nullptr;
        }
        PROCESS_INFORMATION info{};
        // The dispatcher's password goes in the game's environment alone.
        const bool with_password = network_game && net_role == net_role_dispatcher && password[0] != 0;
        if (with_password) {
            const std::string text(password.data());
            const int units = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, nullptr, 0);
            std::wstring value(static_cast<std::size_t>((std::max)(units, 1)), L'\0');
            MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, value.data(), units);
            SetEnvironmentVariableW(L"OPENRTS_MP_PASSWORD", value.c_str());
        }
        const BOOL ok = CreateProcessW(nullptr, wide.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr,
                                       &startup, &info);
        if (with_password) SetEnvironmentVariableW(L"OPENRTS_MP_PASSWORD", nullptr);
        if (log != INVALID_HANDLE_VALUE) CloseHandle(log);
        if (!ok) {
            net_step = NetStep::none;
            status = viewer::trf("The game did not start (error %lu).", static_cast<unsigned long>(GetLastError()));
            return;
        }
        CloseHandle(info.hThread);
        process = info.hProcess;
        status = network_game ? net_message() : std::string(tr("The game is running. The menu comes back when it is closed."));
#else
        status = tr("Starting the game is only done on Windows yet.");
#endif
    }

    // openrts-server.exe in its own window (its start form: the route, the
    // season, the weather, the time, the port, the dispatcher password),
    // with the RTS folder given; its log beside the settings.
    void start_server() {
#ifdef _WIN32
        if (server_running()) return;
        const auto exe = server_exe();
        if (exe.empty()) {
            status = tr("openrts-server.exe is not found next to the menu.");
            return;
        }
        std::vector<std::string> args{utf8(exe)};
        if (!root.empty()) args.insert(args.end(), {"--root", utf8(root)});
        std::string command;
        for (const auto& a : args) command += (command.empty() ? "" : " ") + quoted(a);
        const int length = MultiByteToWideChar(CP_UTF8, 0, command.c_str(), -1, nullptr, 0);
        std::wstring wide(static_cast<std::size_t>((std::max)(length, 1)), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, command.c_str(), -1, wide.data(), length);
        SECURITY_ATTRIBUTES inherit{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
        const auto log_path = viewer::user_data_directory() / L"openrts-server.log";
        const HANDLE log = CreateFileW(log_path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit,
                                       CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        STARTUPINFOW startup{};
        startup.cb = sizeof startup;
        if (log != INVALID_HANDLE_VALUE) {
            startup.dwFlags = STARTF_USESTDHANDLES;
            startup.hStdOutput = log;
            startup.hStdError = log;
            startup.hStdInput = nullptr;
        }
        PROCESS_INFORMATION info{};
        const BOOL ok = CreateProcessW(nullptr, wide.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr,
                                       &startup, &info);
        if (log != INVALID_HANDLE_VALUE) CloseHandle(log);
        if (!ok) {
            status = viewer::trf("The server did not start (error %lu).", static_cast<unsigned long>(GetLastError()));
            return;
        }
        CloseHandle(info.hThread);
        server_process = info.hProcess;
        status = tr("The server's window opens: pick the route there and press \"Start\".");
#else
        status = tr("Starting the server is only done on Windows yet.");
#endif
    }

    // A game joined from a player's Discord profile ("Join"; Discord started
    // this menu for it, or it was open): its server in the address, as a
    // driver, joined at once when the nick and the RTS folder are there.
    void join_from_discord(const std::string& secret) {
        constexpr std::string_view prefix = "openrts1 ";
        const auto where = secret.starts_with(prefix) ? secret.substr(prefix.size()) : std::string();
        constexpr std::string_view allowed = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-:[]";
        if (where.empty() || where.size() > 100 || where.find_first_not_of(allowed) != std::string::npos) {
            status = tr("Discord handed over a game that is not an openRTS server's.");
            return;
        }
        set_text(address, where);
        net_role = 0;
        tab = Tab::network;
        select_tab = true;
        if (running()) {
            status = viewer::trf("Discord: joining %s. Close the running game first, then press \"Connect\".", where.c_str());
        } else if (!network_ready()) {
            status = viewer::trf("Discord: the server %s is filled in. Give a nick (and the RTS folder in Settings), then press \"Connect\".", where.c_str());
        } else {
            launch(Tab::network);
        }
    }

    // Stops a network game that is still joining (the server sees the
    // connection close).
    void cancel() {
#ifdef _WIN32
        if (!process || !joining()) return;
        TerminateProcess(process, 1);
        cancelled = true;
#endif
    }

    void poll() {
        if (const auto now = std::chrono::steady_clock::now(); now >= next_situation_scan) {
            next_situation_scan = now + std::chrono::milliseconds(1500);
            refresh_situations();
            refresh_saves();
        }
#ifdef _WIN32
        // The own server's window closed: it is stopped.
        if (server_process && WaitForSingleObject(server_process, 0) == WAIT_OBJECT_0) {
            CloseHandle(server_process);
            server_process = nullptr;
        }
        if (!process) return;
        const bool ended = WaitForSingleObject(process, 0) == WAIT_OBJECT_0;
        const auto now = std::chrono::steady_clock::now();
        if (joining() && !cancelled && (ended || now >= next_log_check)) {
            next_log_check = now + std::chrono::milliseconds(250);
            read_log();
        }
        if (!ended) return;
        DWORD code = 0;
        GetExitCodeProcess(process, &code);
        CloseHandle(process);
        process = nullptr;
        // Situations saved in the game are there at once.
        refresh_situations();
        // The game's panel may have changed it.
        fps_limit = viewer::clamp_fps_limit(remembered_int("fps_limit", 0));
        window_mode = viewer::parse_window_mode(remembered("window_mode").value_or("")).value_or(viewer::WindowMode::windowed);
        load_graphics();
        if (cancelled) {
            net_step = NetStep::none;
            status = tr("The connection was cancelled.");
        } else if (!network_game || net_step != NetStep::failed) {
            // A failed join keeps its status: it says why.
            net_step = NetStep::none;
            status = code == static_cast<DWORD>(viewer::exit_code::server_gone) ? std::string(tr("The server stopped: the network game is over."))
                   : code == static_cast<DWORD>(viewer::exit_code::device_lost)
                       ? std::string(tr("The video card reset the game's graphics (the device was lost). Try DirectX 12 in Graphics."))
                   : code == 0 ? std::string(tr("The game is over."))
                               : viewer::trf("The game ended with code %lu: see openrts.log in %s.", static_cast<unsigned long>(code),
                                             utf8(viewer::user_data_directory()).c_str());
        }
#endif
    }

#ifdef OPENRTS_HAS_IMGUI
    void draw_tabs();
    void draw_single(float height);
    void draw_network(float height);
    void draw_settings(float height);
    void draw_graphics(float height);
    void draw_info(float height);
    void draw_bar(float button_width, float button_height, float status_height);
#endif
};

#ifdef OPENRTS_HAS_IMGUI
// The tabs. Their items close at once; the chosen tab is drawn below them.
void Launcher::State::draw_tabs() {
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {20.0f, 8.0f});
    auto* large = viewer::large_font();
    if (large) ImGui::PushFont(large);
    // A tab chosen in code shows on the next frame; till then the bar's
    // own choice does not count.
    const bool forcing = select_tab;
    select_tab = false;
    if (ImGui::BeginTabBar("##tabs", ImGuiTabBarFlags_NoTooltip)) {
        const std::string labels[] = {std::string(tr("Single player")) + "###single", std::string(tr("Network game")) + "###network",
                                      std::string(tr("Settings")) + "###settings", std::string(tr("Graphics")) + "###graphics",
                                      std::string(tr("Information")) + "###info"};
        for (int i = 0; i < tab_count; ++i) {
            const auto which = static_cast<Tab>(i);
            const ImGuiTabItemFlags flags = forcing && tab == which ? ImGuiTabItemFlags_SetSelected : ImGuiTabItemFlags_None;
            if (!ImGui::BeginTabItem(labels[i].c_str(), nullptr, flags)) continue;
            ImGui::EndTabItem();
            if (!forcing && tab != which) {
                tab = which;
                remember("launcher_tab", tab_keys[i]);
            }
        }
        ImGui::EndTabBar();
    }
    if (large) ImGui::PopFont();
    ImGui::PopStyleVar();
}

// Single player: route, consist (with its search) and path on the left, the
// trip on the right.
void Launcher::State::draw_single(const float height) {
    if (!vfs) {
        if (ImGui::BeginChild("##single_empty", {0.0f, height}, panel_flags)) {
            ImGui::TextWrapped("%s", tr("The routes and consists are read from the RTS folder: give it in Settings."));
            ImGui::Spacing();
            if (ImGui::Button(tr("Go to Settings"))) {
                tab = Tab::settings;
                select_tab = true;
            }
        }
        ImGui::EndChild();
        return;
    }
    const float spacing = ImGui::GetStyle().ItemSpacing.x;
    const float options_width = std::clamp(ImGui::GetIO().DisplaySize.x * 0.36f, 430.0f, 540.0f);
    const float lists_width = ImGui::GetContentRegionAvail().x - options_width - spacing;

    if (ImGui::BeginChild("##lists", {lists_width, height})) {
        constexpr auto table_flags = ImGuiTableFlags_Resizable | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_SizingStretchSame;
        if (ImGui::BeginTable("##choice", 3, table_flags, ImGui::GetContentRegionAvail())) {
            const auto route_header = std::string(tr("Route")) + "  " + std::to_string(routes.size()) + "###route";
            const auto consist_header = std::string(tr("Consist")) + "  " + std::to_string(consists.size()) + "###consist";
            const auto path_header = std::string(tr("Train path")) + "  " + std::to_string(paths.size()) + "###path";
            ImGui::TableSetupColumn(route_header.c_str());
            ImGui::TableSetupColumn(consist_header.c_str());
            ImGui::TableSetupColumn(path_header.c_str());
            ImGui::TableHeadersRow();
            ImGui::TableNextRow();

            ImGui::TableNextColumn();
            if (ImGui::BeginListBox("##routes", {-FLT_MIN, -FLT_MIN})) {
                for (std::size_t i = 0; i < routes.size(); ++i) {
                    const auto label = route_names[i] + "##route" + std::to_string(i);
                    if (ImGui::Selectable(label.c_str(), route == static_cast<int>(i)) && route != static_cast<int>(i)) {
                        route = static_cast<int>(i);
                        load_paths();
                    }
                }
                ImGui::EndListBox();
            }

            ImGui::TableNextColumn();
            ImGui::BeginDisabled(!consist_used());
            ImGui::SetNextItemWidth(-FLT_MIN);
            ImGui::InputTextWithHint("##filter", tr("search"), filter.data(), filter.size());
            const auto wanted = viewer::search_form(filter.data());
            if (ImGui::BeginListBox("##consists", {-FLT_MIN, -FLT_MIN})) {
                for (std::size_t i = 0; i < consists.size(); ++i) {
                    if (!wanted.empty() && i < consist_search.size() && consist_search[i].find(wanted) == std::string::npos) continue;
                    if (ImGui::Selectable(consists[i].c_str(), consist == static_cast<int>(i))) consist = static_cast<int>(i);
                }
                ImGui::EndListBox();
            }

            ImGui::TableNextColumn();
            ImGui::BeginDisabled(!consist_used());
            if (ImGui::BeginListBox("##paths", {-FLT_MIN, -FLT_MIN})) {
                if (ImGui::Selectable(tr("(the route's first path)"), path < 0)) path = -1;
                for (std::size_t i = 0; i < paths.size(); ++i) {
                    const auto& p = paths[i];
                    const auto label = (p.name.empty() ? p.file : p.name) + "##" + p.file;
                    if (ImGui::Selectable(label.c_str(), path == static_cast<int>(i))) path = static_cast<int>(i);
                    if (ImGui::IsItemHovered() && !p.start.empty()) ImGui::SetTooltip("%s -> %s (%s)", p.start.c_str(), p.end.c_str(), p.file.c_str());
                }
                ImGui::EndListBox();
            }
            ImGui::EndDisabled();
            ImGui::EndDisabled();
            ImGui::EndTable();
        }
    }
    ImGui::EndChild();
    ImGui::SameLine();

    if (ImGui::BeginChild("##trip_panel", {options_width, height}, panel_flags)) {
        const float label_width = std::clamp(options_width * 0.48f, 190.0f, 240.0f);
        ImGui::SeparatorText(tr("Trip"));
        const auto* scenario = chosen_activity();
        if (begin_form("##saved_game_form", label_width)) {
            // A saved game (as RTS's Load): it sets everything below.
            form_row(tr("Saved game"));
            const auto fresh = std::string(tr("(a new game)"));
            const auto& shown = save >= 0 && save < static_cast<int>(saves.size()) ? saves[static_cast<std::size_t>(save)] : fresh;
            ImGui::BeginDisabled(saves.empty());
            if (ImGui::BeginCombo("##saved_game", shown.c_str())) {
                if (ImGui::Selectable(fresh.c_str(), save < 0)) save = -1;
                for (int i = 0; i < static_cast<int>(saves.size()); ++i)
                    if (ImGui::Selectable(saves[static_cast<std::size_t>(i)].c_str(), save == i)) save = i;
                ImGui::EndCombo();
            }
            ImGui::EndDisabled();
            ImGui::EndTable();
        }
        if (save >= 0) hint(tr("The saved game sets the scenario, the trains, the time and the weather: the choices below wait."));
        ImGui::BeginDisabled(save >= 0);
        if (begin_form("##scenario_form", label_width)) {
            // The route's RTS scenarios (RTS_ACT): one sets everything below.
            form_row(tr("Scenario"));
            const auto none = std::string(tr("none"));
            const auto shown = scenario ? (scenario->activity.name.empty() ? scenario->file : scenario->activity.name) : none;
            ImGui::BeginDisabled(activities.empty());
            ImGui::SetNextItemWidth(-FLT_MIN);
            if (ImGui::BeginCombo("##activity", shown.c_str())) {
                if (ImGui::Selectable(none.c_str(), activity < 0)) activity = -1;
                for (int i = 0; i < static_cast<int>(activities.size()); ++i) {
                    const auto& file = activities[static_cast<std::size_t>(i)];
                    const auto label = (file.activity.name.empty() ? file.file : file.activity.name) + "##" + file.file;
                    if (ImGui::Selectable(label.c_str(), activity == i)) activity = i;
                }
                ImGui::EndCombo();
            }
            ImGui::EndDisabled();
            ImGui::EndTable();
        }
        if (scenario) {
            const auto& a = scenario->activity;
            const auto clock = [](const std::int32_t seconds) {
                char text[16];
                std::snprintf(text, sizeof text, "%02d:%02d", seconds / 3600 % 24, seconds / 60 % 60);
                return std::string(text);
            };
            if (!a.starts_in.empty() || !a.ends_in.empty()) hint(trf("From %s to %s", a.starts_in.c_str(), a.ends_in.c_str()).c_str());
            hint(trf("Starts at %s, lasts %s; %s, %s", clock(a.start_time).c_str(), clock(a.duration).c_str(),
                     tr(season_names[std::clamp(a.season, 0, 3)]), tr(weather_names[std::clamp(a.weather, 0, 2)]))
                     .c_str());
            if (!a.description.empty()) hint(a.description.c_str());
            std::size_t traffic = 0;
            for (const auto& service : a.services)
                if (service.type == formats::ActivityServiceType::traffic) traffic += service.trains.size();
            hint(trf("The scenario's events run: its messages (F11), its reports (F8), signals, sounds; its %zu traffic trains come "
                     "out at their times and run as RTS's traffic (block points, the end of their paths).",
                     traffic)
                     .c_str());
        } else if (activities.empty() && route >= 0) {
            hint(tr("The route has no scenarios (RTS_ACT)."));
        }
        ImGui::Spacing();
        ImGui::BeginDisabled(scenario != nullptr);
        if (begin_form("##trip", label_width)) {
            char time[16];
            std::snprintf(time, sizeof time, "%02d:%02d", minutes / 60, minutes % 60);
            form_row(tr("Time"));
            ImGui::SliderInt("##time", &minutes, 0, 24 * 60 - 1, time);
            const char* seasons[4];
            for (int i = 0; i < 4; ++i) seasons[i] = tr(season_names[i]);
            form_row(tr("Season"));
            ImGui::Combo("##season", &season, seasons, 4);
            const char* weathers[4];
            for (int i = 0; i < 4; ++i) weathers[i] = tr(weather_names[i]);
            form_row(tr("Weather"));
            ImGui::Combo("##weather", &weather, weathers, 4);
            const char* starts[3];
            for (int i = 0; i < 3; ++i) starts[i] = tr(start_names[i]);
            form_row(tr("Train start"));
            ImGui::Combo("##start", &start, starts, 3);
            form_row(tr("Chocks"));
            ImGui::Checkbox(tr("at the front and rear##chocks"), &chocks);
            if (chocks) {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TableNextColumn();
                hint(tr("Put under the train at the start when its consist has none of its own; taken off with the car menu's \"Remove drag\"."));
            }
            const char* spawns[4];
            for (int i = 0; i < 4; ++i) spawns[i] = tr(spawn_names[i]);
            form_row(tr("Start at"));
            ImGui::Combo("##spawn", &spawn, spawns, 4);
            form_row(tr("Situation"));
            const auto none = std::string(tr("none"));
            const auto& shown = situation >= 0 ? situations[static_cast<std::size_t>(situation)] : none;
            ImGui::BeginDisabled(situations.empty());
            if (ImGui::BeginCombo("##situation", shown.c_str())) {
                if (ImGui::Selectable(none.c_str(), situation < 0)) situation = -1;
                for (int i = 0; i < static_cast<int>(situations.size()); ++i) {
                    if (ImGui::Selectable(situations[static_cast<std::size_t>(i)].c_str(), situation == i)) situation = i;
                }
                ImGui::EndCombo();
            }
            ImGui::EndDisabled();
            ImGui::EndTable();
        }
        ImGui::EndDisabled();
        ImGui::Spacing();
        if (!scenario) {
            // A scenario sets all of it.
            if (spawn == beside_the_car) hint(tr("On foot next to the cab car, as RTS starts an activity."));
            if (spawn == no_train) hint(tr("A flight over the route; the first consist put on the track in Track control (Ctrl+Alt+F7) is yours."));
            if (situation >= 0) {
                hint(tr("The situation's trains replace the consist chosen here."));
            } else if (situations.empty()) {
                hint(tr("Situations are saved in the game: Train window, Situations."));
            }
        }
        ImGui::EndDisabled(); // the choices a saved game sets
    }
    ImGui::EndChild();
}

// Network play: joining a server on the left; an own server on the right.
void Launcher::State::draw_network(const float height) {
    const float spacing = ImGui::GetStyle().ItemSpacing.x;
    const float host_width = std::clamp(ImGui::GetIO().DisplaySize.x * 0.36f, 430.0f, 540.0f);
    const float join_width = ImGui::GetContentRegionAvail().x - host_width - spacing;

    if (ImGui::BeginChild("##join", {join_width, height}, panel_flags)) {
        const float label_width = std::clamp(join_width * 0.30f, 170.0f, 240.0f);
        ImGui::SeparatorText(tr("Join a server"));
        if (begin_form("##join_form", label_width)) {
            form_row(tr("Server address"));
            ImGui::InputTextWithHint("##address", "127.0.0.1:800", address.data(), address.size());
            form_row(tr("Nick"));
            ImGui::InputText("##nick", nick.data(), nick.size());
            if (console_role_shown) {
                const char* roles[2];
                for (int i = 0; i < 2; ++i) roles[i] = tr(net_role_names[i]);
                form_row(tr("Join as"));
                ImGui::Combo("##net_role", &net_role, roles, 2);
            }
            if (net_role == net_role_dispatcher) {
                form_row(tr("Dispatcher password"));
                ImGui::InputText("##password", password.data(), password.size(), ImGuiInputTextFlags_Password);
            }
            if (net_role != net_role_dispatcher) {
                const char* spawns[2];
                for (int i = 0; i < 2; ++i) spawns[i] = tr(net_spawn_names[i]);
                form_row(tr("Start at"));
                ImGui::Combo("##net_spawn", &net_spawn, spawns, 2);
                form_row(tr("Without a train"));
                ImGui::Checkbox(tr("Go in without a train (to look round, to help a driver)##no_train"), &net_no_train);
            }
            ImGui::EndTable();
        }
        if (net_role == net_role_dispatcher) {
            hint(tr("The dispatcher's console of an openRTS server: the route's map and the console's window (trains, players, station routes, signals, time). "
                    "On the server's own computer no password is needed; from another one the dispatcher password set in the server's window."));
        } else {
            hint(net_spawn == net_spawn_cab ? tr("When the dispatcher assigns your train, you sit at its desk.")
                                            : tr("When the dispatcher assigns your train, the camera follows it from above."));
            hint(net_no_train ? tr("You go into the world at once, without a train: the dispatcher may give you one later, a driver may take you as his helper.")
                              : tr("As in RTS, the game waits until the dispatcher gives you a train."));
        }
        hint(tr("The port is 800 when none is given. The nick is how the other players and the dispatcher see you."));
        const auto length = characters(nick_text());
        if (length == 0) {
            warning(tr("Give a nick: 1 to 15 characters."));
        } else if (length > nick_limit) {
            warning(trf("The nick has %zu characters: RTS takes 15 at most.", length).c_str());
        }
        if (!vfs) warning(tr("Give the RTS folder in Settings: the server's route is opened from it."));
        ImGui::Spacing();
        ImGui::SeparatorText(tr("Servers joined before"));
        if (servers.empty()) {
            disabled_note(tr("none yet"));
        } else {
            const auto rows = static_cast<float>((std::min)(servers.size(), servers_kept));
            const float box = rows * ImGui::GetTextLineHeightWithSpacing() + ImGui::GetStyle().FramePadding.y * 2.0f;
            if (ImGui::BeginListBox("##servers", {-FLT_MIN, box})) {
                const auto current = address_text();
                for (const auto& server : servers) {
                    if (ImGui::Selectable(server.c_str(), server == current)) set_text(address, server);
                }
                ImGui::EndListBox();
            }
        }
        ImGui::Spacing();
        ImGui::SeparatorText(tr("In the game"));
        hint(tr("The server gives the route, the season, the weather and the time. Your train is assigned by the dispatcher on the console; until then the game waits, and this menu says so."));
        hint(tr("An RTS server (rts_server.exe) takes openRTS and RTS (rts1.exe) players together."));
    }
    ImGui::EndChild();
    ImGui::SameLine();

    if (ImGui::BeginChild("##host", {host_width, height}, panel_flags)) {
        ImGui::SeparatorText(tr("Own server"));
        hint(tr("openRTS's server opens a window of its own: there the route, season, weather, time and the dispatcher password are set, "
                "then it is the dispatcher's console on the route's map. openRTS and RTS (rts1.exe) players join it."));
        ImGui::Spacing();
        if (server_running()) {
            ImGui::TextUnformatted(tr("The server's window is open. Closing it stops the server."));
            ImGui::BeginDisabled(running());
            if (ImGui::Button(tr("Join my server"), {-FLT_MIN, 0.0f})) {
                set_text(address, "127.0.0.1:" + std::to_string(own_server_port()));
                launch(Tab::network);
            }
            ImGui::EndDisabled();
            hint(tr("Joins 127.0.0.1 at the port set in the server's window, with the nick and the role on the left, once the route is started there."));
        } else {
            const bool found = !server_exe().empty();
            ImGui::BeginDisabled(!found);
            if (ImGui::Button(tr("Open the server's start window"), {-FLT_MIN, 0.0f})) start_server();
            ImGui::EndDisabled();
            if (!found) warning(tr("openrts-server.exe is not found next to the menu."));
        }
        ImGui::Spacing();
        ImGui::SeparatorText(tr("For the players"));
        hint(tr("Players join by this computer's address and the port. From the internet the port (TCP) must be open on the router, "
                "or everyone plays in one virtual network (Radmin VPN, ZeroTier and the like)."));
        hint(tr("A dispatcher at another computer joins as \"Dispatcher (console)\" with the dispatcher password."));
    }
    ImGui::EndChild();
}

// Settings: the game (RTS folder, language, keys) and the sound on the left,
// the graphics on the right.
void Launcher::State::draw_settings(const float height) {
    const float spacing = ImGui::GetStyle().ItemSpacing.x;
    const float half = (ImGui::GetContentRegionAvail().x - spacing) * 0.5f;
    const float label_width = std::clamp(half * 0.38f, 170.0f, 260.0f);

    if (ImGui::BeginChild("##settings_game", {half, height}, panel_flags)) {
        ImGui::SeparatorText(tr("Game"));
        if (begin_form("##game_form", label_width)) {
            form_row(tr("RTS folder"));
            const char* read = tr("Read");
            const char* browse = tr("Browse...");
            const char* registry = tr("From the registry");
            const float pad = ImGui::GetStyle().FramePadding.x * 2.0f + 24.0f;
            const float read_width = ImGui::CalcTextSize(read).x + pad;
            const float browse_width = ImGui::CalcTextSize(browse).x + pad;
            const float registry_width = ImGui::CalcTextSize(registry).x + pad;
            // A narrow column (a small window): the buttons under the field,
            // not cut off at its edge (testers 2026-11-30).
            const float buttons = read_width + browse_width + registry_width + spacing * 3.0f;
            const bool narrow = ImGui::GetContentRegionAvail().x < buttons + 160.0f;
            ImGui::SetNextItemWidth(narrow ? -FLT_MIN : -buttons);
            const bool entered = ImGui::InputText("##root", root_text.data(), root_text.size(), ImGuiInputTextFlags_EnterReturnsTrue);
            if (!narrow) ImGui::SameLine();
            // The next button on this line when it fits, else on the next.
            const auto beside = [&](const float width) {
                const float right = ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMax().x;
                if (ImGui::GetItemRectMax().x + spacing + width <= right) ImGui::SameLine();
            };
            bool chosen = false;
            if (ImGui::Button(browse, {browse_width, 0.0f})) {
                // The system's folder picker, from the folder given (or the one above it).
                fs::path from = from_utf8(std::string(root_text.data()));
                std::error_code error;
                if (!from.empty() && !fs::is_directory(from, error)) from = from.parent_path();
                if (const auto folder = viewer::open_folder_dialog(from, from_utf8(tr("Choose the RTS folder (the one with ROUTES and TRAINS)")).wstring())) {
                    set_root(*folder);
                    chosen = true;
                }
            }
            beside(registry_width);
            if (ImGui::Button(registry, {registry_width, 0.0f})) {
                // RTS's own key (MSTS's before it): where the installers put it.
                const auto folder = core::registered_installation();
                registry_missing = !folder;
                if (folder) {
                    set_root(*folder);
                    chosen = true;
                }
            }
            beside(read_width);
            if (ImGui::Button(read, {read_width, 0.0f}) || entered || chosen) {
                set_root(from_utf8(std::string(root_text.data())));
                scan();
                if (is_installation(root)) {
                    remember("root", utf8(root));
                    registry_missing = false;
                }
            }
            int language = viewer::ui_language() == viewer::UiLanguage::russian ? 0 :
                           viewer::ui_language() == viewer::UiLanguage::english ? 1 : 2;
            const char* languages[] = {"Русский", "English", "Українська"};
            form_row(tr("Language"));
            if (ImGui::Combo("##language", &language, languages, 3)) {
                viewer::set_ui_language(language == 0 ? viewer::UiLanguage::russian :
                                         language == 1 ? viewer::UiLanguage::english : viewer::UiLanguage::ukrainian);
                remember("language", language == 0 ? "ru" : language == 1 ? "en" : "uk");
            }
            int layout = viewer::key_layout() == viewer::KeyLayout::rts ? 0 : 1;
            const char* layouts[] = {tr("RTS (Num0 / Num1)"), tr("openRTS (no numeric keypad)")};
            form_row(tr("Keys"));
            if (ImGui::Combo("##keys", &layout, layouts, 2)) {
                viewer::set_key_layout(layout == 0 ? viewer::KeyLayout::rts : viewer::KeyLayout::openrts);
                remember("key_layout", layout == 0 ? "rts" : "openrts");
            }
            form_row(tr("Key hints at the bottom of the screen"));
            bool hints = viewer::key_hints();
            if (ImGui::Checkbox("##key_hints", &hints)) {
                viewer::set_key_hints(hints);
                remember("key_hints", hints ? "1" : "0");
            }
            form_row(tr("Mouse sensitivity"));
            float sensitivity = viewer::mouse_sensitivity();
            ImGui::SetNextItemWidth(220.0f);
            if (viewer::slider_with_input("##mouse_sensitivity", &sensitivity, viewer::min_mouse_sensitivity, viewer::max_mouse_sensitivity, "%.2f", "%.2f")) {
                viewer::set_mouse_sensitivity(sensitivity);
                remember("mouse_sensitivity", std::to_string(viewer::mouse_sensitivity()));
            }
            form_row(tr("Mouse smoothing, ms"));
            float smooth = viewer::mouse_smoothing();
            ImGui::SetNextItemWidth(220.0f);
            if (viewer::slider_with_input("##mouse_smoothing", &smooth, 0.0f, viewer::max_mouse_smoothing, "%.0f", "%.0f")) {
                viewer::set_mouse_smoothing(smooth);
                remember("mouse_smoothing_ms", std::to_string(viewer::mouse_smoothing()));
            }
            disabled_note(tr("(0: the view turns at once with the mouse; more: smoother, a little behind it)"));
            form_row(tr("Mouse lock (the wheel's click)"));
            bool lock = viewer::mouse_lock();
            if (ImGui::Checkbox("##mouse_lock", &lock)) {
                viewer::set_mouse_lock(lock);
                remember("mouse_lock", lock ? "1" : "0");
            }
            disabled_note(tr("(the view always turns with the mouse, the cursor hidden; a dot in the middle clicks the cab's controls; while the panel (Esc) is shown the cursor is free)"));
            form_row(tr("Head motion in the cab"));
            float head = viewer::head_motion();
            ImGui::SetNextItemWidth(220.0f);
            if (viewer::slider_with_input("##head_motion", &head, 0.0f, viewer::max_head_motion, "%.2f", "%.2f")) {
                viewer::set_head_motion(head);
                remember("head_motion", std::to_string(viewer::head_motion()));
            }
            disabled_note(tr("(the head nods with speeding up, braking and rail joints and leans in curves; 0: as RTS, the cab only sways)"));
            ImGui::EndTable();
        }
        if (vfs) {
            hint(trf("Found: %zu routes, %zu consists.", routes.size(), consists.size()).c_str());
        } else {
            warning(tr("There is no ROUTES folder here: give the RTS folder."));
        }
        if (registry_missing) warning(tr("Windows's registry names no RTS folder with ROUTES (Microsoft Games\\Train Simulator\\1.0, Path)."));
#ifdef _WIN32
        // The game sets MVer at its start where its rights let it; without
        // them, here, with the ones Windows asks for.
        if (!mver) mver = core::registry_mver();
        if (*mver == false) {
            warning(tr("RTS's registry key has no MVer = 1: without it traction motors trip on some trains."));
            if (ImGui::Button(tr("Set MVer = 1 (Windows asks for an administrator's rights)"))) {
                set_mver_elevated();
                mver = core::registry_mver();
                mver_failed = *mver != true;
            }
            if (mver_failed) warning(tr("MVer was not set (the rights not given?)."));
        }
#endif
        ImGui::Spacing();
        ImGui::SeparatorText(tr("Sound"));
        if (begin_form("##sound_form", label_width)) {
            form_row(tr("Sound"));
            ImGui::Checkbox("##sound", &sound);
            form_row(tr("Sound volume"));
            ImGui::BeginDisabled(!sound);
            viewer::slider_with_input("##volume", &volume, 0.0f, 1.0f, "%.2f", "%.2f");
            form_row(tr("Sound in the background (minimised or behind another window)"));
            int quiet = static_cast<int>(viewer::background_sound());
            const char* choices[] = {tr("plays as in front"), tr("quieter"), tr("silent")};
            ImGui::SetNextItemWidth(220.0f);
            if (ImGui::Combo("##background_sound", &quiet, choices, 3)) {
                viewer::set_background_sound(static_cast<viewer::BackgroundSound>(quiet));
                remember("background_sound", viewer::background_sound_key(viewer::background_sound()));
            }
            form_row(tr("Own sounds"));
            ImGui::BeginGroup();
            viewer::draw_sound_extras();
            ImGui::EndGroup();
            ImGui::EndDisabled();
            form_row(tr("Rail joints"));
            int joints = viewer::rail_joint_layout() == simulation::RailJointLayout::rts ? 1 : 0;
            const char* joint_layouts[] = {"openRTS", "RTS"};
            ImGui::SetNextItemWidth(220.0f);
            if (ImGui::Combo("##rail_joints", &joints, joint_layouts, 2)) {
                viewer::set_rail_joint_layout(joints == 1 ? simulation::RailJointLayout::rts : simulation::RailJointLayout::openrts);
                remember("rail_joints", joints == 1 ? "rts" : "openrts");
            }
            disabled_note(joints == 1 ? tr("(as RTS: a joint every 50 m; on stretches over 2 km four joints 12.5 m apart every 600 m)")
                                                  : tr("(25 m rails; on stretches of 1 km or more between switches welded strings of about 800 m with 3 or 4 joints 12.5 m apart between them)"));
            form_row(tr("Body motion"));
            int bodies = viewer::body_motion_model() == simulation::BodyMotionModel::rts ? 1 : 0;
            const char* body_models[] = {"openRTS", "RTS"};
            ImGui::SetNextItemWidth(220.0f);
            if (ImGui::Combo("##body_motion", &bodies, body_models, 2)) {
                viewer::set_body_motion_model(bodies == 1 ? simulation::BodyMotionModel::rts : simulation::BodyMotionModel::openrts);
                remember("body_motion", bodies == 1 ? "rts" : "openrts");
            }
            disabled_note(bodies == 1 ? tr("(as RTS: one swing that grows with the speed, sideways, up and down)")
                                                  : tr("(each body on its own springs over its bogies: the track's errors under each bogie, rail joints and switches, hunting, curves; bounce, pitch, sway, yaw and roll)"));
            ImGui::EndTable();
        }
        // The brakes: the game's Train window's section (brake_settings_ui.hpp).
        ImGui::Spacing();
        ImGui::SeparatorText(tr("Brakes"));
        viewer::draw_brake_settings(brakes, nullptr, label_width);
    }
    ImGui::EndChild();
    ImGui::SameLine();

    if (ImGui::BeginChild("##settings_files", {0.0f, height}, panel_flags)) {
#ifdef _WIN32
        // The settings and the game's log (openrts.log, for a bug report).
        ImGui::SeparatorText(tr("Settings and log"));
        if (ImGui::Button(tr("Open the settings and log folder"), {-FLT_MIN, 0.0f}))
            ShellExecuteW(nullptr, L"open", viewer::user_data_directory().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        hint(utf8(viewer::user_data_directory()).c_str());
        ImGui::Spacing();
#endif
        draw_update_settings(label_width);
        ImGui::Spacing();
        // Discord (discord_status.hpp): the profile says what the game does.
        ImGui::SeparatorText("Discord");
        if (begin_form("##discord_form", label_width)) {
            form_row(tr("Show the game in the Discord profile"));
            bool shown = viewer::discord_presence_enabled();
            if (ImGui::Checkbox("##discord_presence", &shown)) viewer::set_discord_presence_enabled(shown);
            ImGui::EndTable();
        }
        hint(tr("Others see \"Playing openRTS\": in the menu or driving which engine, on which route and for how long. Only the Discord program on this computer is told; nothing of a server's."));
        ImGui::Spacing();
        draw_ace_settings();
        ImGui::Spacing();
        // For developers (viewer_state.hpp): F12 in the game too.
        ImGui::SeparatorText(tr("For developers"));
        if (begin_form("##developer_form", label_width)) {
            form_row(tr("Settings for developers (F12)"));
            bool developer = viewer::developer_mode();
            if (ImGui::Checkbox("##developer_mode", &developer)) viewer::set_developer_mode(developer);
            ImGui::EndTable();
        }
        hint(tr("Debug settings and readouts, the Performance tab and the inspector."));
    }
    ImGui::EndChild();
}

// ACE textures: openrts-ace, and opening .ace with it.
void Launcher::State::draw_ace_settings() {
    ImGui::SeparatorText(tr("ACE textures"));
    hint(tr("openrts-ace turns ACE textures into PNG and back (DXT1, RGB, RGB + mask, RGBA). Registered, a double click on an .ace shows it as PNG, and PNG files and folders get \"to ACE (openRTS)\" in their menu (this Windows user only)."));
    if (ace_tool().empty()) {
        warning(tr("openrts-ace is not found beside the game."));
        return;
    }
    if (ImGui::Button(tr("Open .ace with openRTS"))) {
        const int code = run_ace_tool("--register --no-wait");
        ace_status = code == 0 ? tr("Done: .ace opens with openrts-ace. If Windows still opens it with another program: Open with -> openrts-ace -> Always.")
                               : trf("openrts-ace did not finish (code %d).", code);
    }
    ImGui::SameLine();
    if (ImGui::Button(tr("Remove##ace"))) {
        const int code = run_ace_tool("--unregister --no-wait");
        ace_status = code == 0 ? tr("The association is removed; .ace opens as before.") : trf("openrts-ace did not finish (code %d).", code);
    }
    if (!ace_status.empty()) hint(ace_status.c_str());
}

namespace {

// What a setting costs the processor and the video card, beside it: from
// openRTS's own frames and players' reports, roughly; coloured from grey
// (nothing) through green, yellow, orange and red to violet.
enum class Load { unknown, none, negligible, medium, above_medium, high, extreme };

[[nodiscard]] const char* load_name(const Load load) {
    switch (load) {
    case Load::unknown: return "-";
    case Load::none: return "no effect";
    case Load::negligible: return "almost none";
    case Load::medium: return "medium";
    case Load::above_medium: return "above medium";
    case Load::high: return "high";
    case Load::extreme: return "very high";
    }
    return "";
}

[[nodiscard]] ImVec4 load_colour(const Load load) {
    switch (load) {
    case Load::negligible: return {0.45f, 0.80f, 0.50f, 1.0f};
    case Load::medium: return {0.92f, 0.84f, 0.36f, 1.0f};
    case Load::above_medium: return {1.00f, 0.64f, 0.28f, 1.0f};
    case Load::high: return {1.00f, 0.40f, 0.32f, 1.0f};
    case Load::extreme: return {0.90f, 0.40f, 0.95f, 1.0f};
    default: return {0.55f, 0.58f, 0.64f, 1.0f};
    }
}

constexpr float load_width = 128.0f;

// A group's table: the setting, its control, CPU, GPU.
[[nodiscard]] bool begin_group(const char* id, const float label_width) {
    if (!ImGui::BeginTable(id, 4, ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_RowBg)) return false;
    ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed, label_width);
    ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthStretch);
    ImGui::TableSetupColumn("CPU", ImGuiTableColumnFlags_WidthFixed, load_width);
    ImGui::TableSetupColumn("GPU", ImGuiTableColumnFlags_WidthFixed, load_width);
    ImGui::TableHeadersRow();
    return true;
}

// A row: the label, its loads, then the control's cell, where the caller
// draws the control (the whole width).
void group_row(const char* label, const Load cpu, const Load gpu) {
    ImGui::TableNextRow();
    ImGui::TableSetColumnIndex(0);
    ImGui::AlignTextToFramePadding();
    ImGui::TextWrapped("%s", label);
    for (int i = 0; i < 2; ++i) {
        const Load load = i == 0 ? cpu : gpu;
        ImGui::TableSetColumnIndex(2 + i);
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(load_colour(load), "%s", tr(load_name(load)));
    }
    ImGui::TableSetColumnIndex(1);
    ImGui::SetNextItemWidth(-FLT_MIN);
}

// What a row's setting does, under its control (dim, wrapped).
void row_note(const char* text) {
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
    ImGui::TextWrapped("%s", text);
    ImGui::PopStyleColor();
}

[[nodiscard]] Load by_steps(const float value, const float first, const float second, const Load low, const Load mid, const Load top) {
    return value <= first ? low : value <= second ? mid : top;
}

} // namespace

// Graphics: a preset, then every setting of the game's panel in groups, each
// with its load on the processor (CPU) and the video card (GPU).
void Launcher::State::draw_graphics(const float height) {
    const auto before = graphics;
    auto& g = graphics;
    auto& e = g.effects;
    if (ImGui::BeginChild("##graphics", {0.0f, height}, panel_flags)) {
        const float label_width = std::clamp(ImGui::GetContentRegionAvail().x * 0.30f, 220.0f, 360.0f);

        ImGui::SeparatorText(tr("Preset"));
        const auto preset = viewer::matching_graphics_preset(g);
        for (int i = 0; i < viewer::graphics_preset_count; ++i) {
            const auto which = static_cast<viewer::GraphicsPreset>(i);
            const bool chosen = preset && *preset == which;
            if (chosen) {
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4{0.16f, 0.52f, 0.30f, 1.0f});
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4{0.20f, 0.62f, 0.36f, 1.0f});
                ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4{0.14f, 0.45f, 0.26f, 1.0f});
            }
            // The last, everything at its most: its name bold and red.
            const bool warns = viewer::graphics_preset_warns(which);
            if (warns) {
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4{1.0f, 0.22f, 0.18f, 1.0f});
                if (viewer::bold_font()) ImGui::PushFont(viewer::bold_font());
            }
            if (ImGui::Button(tr(viewer::graphics_preset_name(which)), {warns ? 160.0f : 140.0f, 0.0f})) viewer::apply_graphics_preset(g, which);
            if (warns) {
                if (viewer::bold_font()) ImGui::PopFont();
                ImGui::PopStyleColor();
            }
            if (chosen) ImGui::PopStyleColor(3);
            ImGui::SameLine();
        }
        ImGui::AlignTextToFramePadding();
        if (preset) {
            ImGui::TextUnformatted("");
        } else {
            ImGui::TextColored(ImVec4{0.95f, 0.80f, 0.45f, 1.0f}, "%s", tr("Custom (changed by hand)"));
        }
        hint(preset ? tr(viewer::graphics_preset_note(*preset))
                    : tr("A preset sets the costly settings together: the shadows, the ambient occlusion, the lamp and cloud shadows. Anti-aliasing and the look (HDR, exposure, the lamps' strength, the sky and the water) stay as they are."));
        ImGui::SeparatorText(tr("Your presets (to share with other players)"));
        viewer::draw_own_graphics_presets(own_presets, g, 260.0f);
        ImGui::Spacing();
        // The load's scale, in its colours.
        disabled_note(tr("The load on the processor (CPU) and the video card (GPU):"));
        for (const Load load : {Load::none, Load::negligible, Load::medium, Load::above_medium, Load::high, Load::extreme}) {
            ImGui::SameLine();
            ImGui::TextColored(load_colour(load), "%s", tr(load_name(load)));
        }

        ImGui::SeparatorText(tr("Screen"));
        if (begin_group("##screen", label_width)) {
            int backend = 0;
            if (const auto key = remembered("backend"))
                backend = static_cast<int>(renderer::parse_graphics_backend(*key).value_or(renderer::GraphicsBackend::automatic));
            const char* backends[] = {tr("Automatic"), "Vulkan", "DirectX 12", "OpenGL"};
            group_row(tr("Graphics API"), Load::unknown, Load::unknown);
            if (ImGui::Combo("##backend", &backend, backends, 4))
                remember("backend", renderer::graphics_backend_key(static_cast<renderer::GraphicsBackend>(backend)));
            row_note(tr("Automatic: Vulkan, else DirectX 12. Try DirectX 12 if the game does not start or the screen stays black; OpenGL is for old cards, the experimental renderer may not work there."));
            {
                int mode = static_cast<int>(window_mode);
                const char* modes[] = {viewer::window_mode_name(viewer::WindowMode::windowed),
                                       viewer::window_mode_name(viewer::WindowMode::borderless),
                                       viewer::window_mode_name(viewer::WindowMode::fullscreen)};
                group_row(tr("Window mode"), Load::none, Load::none);
                if (ImGui::Combo("##window_mode", &mode, modes, viewer::window_mode_count)) {
                    window_mode = static_cast<viewer::WindowMode>(mode);
                    remember("window_mode", viewer::window_mode_key(window_mode));
                }
            }
            group_row(tr("VSync"), Load::none, Load::none);
            ImGui::Checkbox("##vsync", &vsync);
            {
                // One slider: 30..500, its right end "no limit".
                int shown = fps_limit == 0 ? viewer::max_fps_limit + 1 : fps_limit;
                const std::string format = shown > viewer::max_fps_limit ? std::string(tr("no limit")) : std::string(tr("%d frames/s"));
                group_row(tr("FPS limit"), Load::unknown, Load::unknown);
                if (ImGui::SliderInt("##fps_limit", &shown, viewer::min_fps_limit, viewer::max_fps_limit + 1, format.c_str(),
                                     ImGuiSliderFlags_AlwaysClamp)) {
                    fps_limit = shown > viewer::max_fps_limit ? 0 : shown;
                    remember("fps_limit", std::to_string(fps_limit));
                }
                row_note(tr("In the background (another window in front, or minimised): at most 30 frames/s."));
            }
            group_row(tr("VR headset (OpenXR)"), Load::unknown, Load::unknown);
#ifdef OPENRTS_HAS_XR
            ImGui::Checkbox("##vr", &vr);
            group_row(tr("VR resolution"), Load::high, Load::high);
            ImGui::BeginDisabled(!vr);
            ImGui::SliderInt("##vr_scale", &vr_scale, 50, 250, tr("%d%% of the headset's"), ImGuiSliderFlags_AlwaysClamp);
            ImGui::EndDisabled();
            row_note(tr("Above 100%: sharper, fewer jagged edges (the headset takes the picture down), the video card works harder."));
            row_note(tr("Seated in the cab, the keyboard and the mouse. The view centred again: Insert, or the left controller's menu button. Start SteamVR or the headset's app first."));
#else
            ImGui::BeginDisabled();
            ImGui::Checkbox("##vr", &vr);
            ImGui::EndDisabled();
            row_note(tr("This build has no VR (it needs openRTS's own wgpu-native)."));
#endif
            {
                constexpr std::uint32_t counts[] = {1, 2, 4, 8};
                const char* names[] = {tr("no anti-aliasing"), "2x", "4x", "8x"};
                int index = 2;
                for (int i = 0; i < 4; ++i) {
                    if (counts[i] == g.msaa) index = i;
                }
                group_row(tr("Anti-aliasing (MSAA)"), Load::none, g.msaa >= 8 ? Load::high : Load::above_medium);
                if (ImGui::Combo("##msaa", &index, names, 4)) g.msaa = counts[index];
                if (g.msaa <= 1)
                    row_note(tr("Without it RTS's content loses its alpha to coverage: glass and see-through overlays hide what is drawn behind them, thin wires break up."));
                else if (g.msaa != 4)
                    row_note(tr("2x and 8x where the video card takes them, else 4x. RTS draws with 4x."));
            }
            {
                float shown = game_fov();
                group_row(tr("Field of view"), Load::negligible, Load::negligible);
                if (viewer::slider_with_input("##fov", &shown, 15.0f, 100.0f, tr("%.1f degrees"), "%.1f")) {
                    fov = shown;
                    remember("fov", std::to_string(shown));
                }
                if (!fov) row_note(tr("RTS's, from its config.ini, until changed here or in the game (Num+ / Num-)."));
            }
            ImGui::EndTable();
        }
        hint(tr("Window mode: full screen takes the monitor in its own mode; a borderless window covers it and Alt+Tab is quicker. In the game Alt+Enter switches between the window and full screen."));

        ImGui::SeparatorText(tr("Renderer"));
        if (begin_group("##renderer", label_width)) {
            group_row(tr("Experimental renderer"), Load::negligible, Load::medium);
            ImGui::Checkbox("##experimental", &g.experimental);
            row_note(tr("openRTS's own lighting, with the shadows, the ambient occlusion and the lamps below. Off: as RTS draws."));
            group_row("HDR", Load::none, Load::negligible);
            ImGui::Checkbox("##hdr", &g.hdr);
            ImGui::SameLine();
            disabled_note(tr("tone curve with the experimental renderer"));
            if (g.hdr) {
                const char* curves[] = {tr("none (as RTS)"), "Khronos PBR Neutral", "AgX (punchy)", "ACES", tr("auto: Khronos by day, AgX by night"),
                                        tr("auto: ACES by day, AgX by night")};
                group_row(tr("Tone curve"), Load::none, Load::none);
                ImGui::Combo("##tone", &g.tone_curve, curves, 6);
                group_row(tr("Exposure"), Load::none, Load::none);
                viewer::slider_with_input("##exposure", &g.exposure, 0.25f, 4.0f, "%.2f", "%.2f", ImGuiSliderFlags_Logarithmic);
                group_row(tr("Auto exposure"), Load::none, Load::negligible);
                ImGui::Checkbox("##auto_exposure", &g.auto_exposure.on);
                ImGui::SameLine();
                disabled_note(tr("the picture gets used to the light, as an eye"));
                if (g.auto_exposure.on) {
                    group_row(tr("Auto exposure strength"), Load::none, Load::none);
                    viewer::slider_with_input("##auto_exposure_strength", &g.auto_exposure.strength, 0.0f, 1.0f, "%.2f", "%.2f");
                }
                if (g.tone_curve == 4 || g.tone_curve == 5) {
                    group_row(tr("Night exposure"), Load::none, Load::none);
                    viewer::slider_with_input("##night_exposure", &g.night_exposure, 0.5f, 6.0f, "%.2f", "%.2f", ImGuiSliderFlags_Logarithmic);
                }
                group_row(tr("Saturation"), Load::none, Load::none);
                viewer::slider_with_input("##saturation", &g.saturation, 0.5f, 1.8f, "%.2f", "%.2f");
                group_row(tr("HDR output"), Load::none, Load::negligible);
                ImGui::Checkbox("##hdr_output", &g.hdr_output);
                ImGui::SameLine();
                disabled_note(tr("to an HDR monitor: DirectX 12, HDR on in Windows"));
                if (g.hdr_output) {
                    group_row(tr("Paper white"), Load::none, Load::none);
                    viewer::slider_with_input("##hdr_paper_white", &g.hdr_paper_white, 80.0f, 600.0f, tr("%.0f nits"), "%.0f");
                    group_row(tr("Monitor peak"), Load::none, Load::none);
                    viewer::slider_with_input("##hdr_peak", &g.hdr_peak, 200.0f, 4000.0f, tr("%.0f nits"), "%.0f", ImGuiSliderFlags_Logarithmic);
                }
            }
            ImGui::EndTable();
        }

        // The experimental renderer's own.
        if (!g.experimental) warning(tr("The shadows, the ambient occlusion and the lamps below work with the experimental renderer only."));
        ImGui::BeginDisabled(!g.experimental);
        ImGui::SeparatorText(tr("Shadows"));
        if (begin_group("##shadows", label_width)) {
            group_row(tr("Sun shadows"), Load::above_medium, Load::high);
            ImGui::Checkbox("##shadows", &e.shadows);
            ImGui::BeginDisabled(!e.shadows);
            group_row(tr("Shadow distance"), by_steps(e.shadow_distance, 250.0f, 500.0f, Load::medium, Load::above_medium, Load::high),
                      by_steps(e.shadow_distance, 250.0f, 500.0f, Load::medium, Load::above_medium, Load::high));
            viewer::slider_with_input("##shadow_distance", &e.shadow_distance, 100.0f, 1000.0f, tr("%.0f m"), "%.0f");
            {
                const char* sizes[] = {"1024", "2048", "4096"};
                int quality = e.shadow_map_size <= 1024 ? 0 : e.shadow_map_size >= 4096 ? 2 : 1;
                const Load loads[] = {Load::medium, Load::above_medium, Load::high};
                group_row(tr("Shadow quality"), Load::none, loads[quality]);
                if (ImGui::Combo("##shadow_quality", &quality, sizes, 3)) e.shadow_map_size = 1024u << quality;
                row_note(tr("Texels a side of each cascade's map: sharper shadows, more video memory (4096: 64 MB a cascade)."));
            }
            {
                int cascades = static_cast<int>(e.shadow_cascades);
                const Load load = cascades <= 2 ? Load::medium : cascades == 3 ? Load::above_medium : Load::high;
                group_row(tr("Shadow cascades"), load, load);
                if (ImGui::SliderInt("##shadow_cascades", &cascades, 2, 4)) e.shadow_cascades = static_cast<std::uint32_t>(cascades);
                row_note(tr("Pieces the shadow distance is split into: more keeps the middle distance sharp, each one more pass."));
            }
            group_row(tr("Shadow softness"), Load::none, Load::negligible);
            viewer::slider_with_input("##shadow_softness", &e.shadow_softness, 0.5f, 4.0f, "%.1f", "%.1f");
            group_row(tr("Shadow cache (what stays still)"), Load::negligible, Load::negligible);
            ImGui::Checkbox("##shadow_cache", &e.cache_far_cascades);
            row_note(tr("The terrain, trees and buildings are drawn into the sun's shadows once and kept, only the strips the view moves into again; trains, cars and moving parts every frame. Video memory: a map a cascade more (64 MB at 4096)."));
            group_row(tr("Sharp shadows in the cab"), Load::medium, Load::medium);
            ImGui::Checkbox("##shadow_cab", &e.cab_shadows);
            row_note(tr("A shadow map of its own around the cab: sharp edges on the desk, one more pass."));
            group_row(tr("Shadows by rays"), Load::negligible, Load::medium);
            ImGui::Checkbox("##shadow_rays", &e.ray_shadows);
            row_note(tr("The models' shadows from the sun traced by rays: exact and sharp, wires and posts too. Only graphics cards with ray tracing (GeForce RTX, Radeon RX 6000 and later, Arc); without it the shadow maps."));
            ImGui::EndDisabled();
            ImGui::EndTable();
        }

        ImGui::SeparatorText(tr("Ambient occlusion"));
        if (begin_group("##occlusion", label_width)) {
            group_row(tr("Ambient occlusion, GTAO"), Load::medium, e.occlusion_low ? Load::high : Load::extreme);
            ImGui::Checkbox("##ao", &e.ambient_occlusion);
            row_note(tr("Darkens the sky light in corners and creases, from the depth of the scene."));
            ImGui::BeginDisabled(!e.ambient_occlusion);
            group_row(tr("Occlusion quality"), Load::none, e.occlusion_low ? Load::high : Load::extreme);
            if (ImGui::RadioButton(tr("low (half resolution, several times faster)"), e.occlusion_low)) e.occlusion_low = true;
            ImGui::SameLine();
            if (ImGui::RadioButton(tr("high##occlusion"), !e.occlusion_low)) e.occlusion_low = false;
            ImGui::EndDisabled();
            // The sky seen by rays (effects/ray_sky): rays a pixel, their reach.
            group_row(tr("The sky's light by rays"), Load::none, e.ray_sky >= 2 ? Load::extreme : e.ray_sky == 1 ? Load::high : Load::none);
            for (const std::uint32_t count : {0u, 1u, 2u, 4u}) {
                if (count > 0) ImGui::SameLine();
                const char* names[] = {"off##sky_rays", "1 ray a pixel", "2 rays a pixel", "", "4 rays a pixel"};
                if (ImGui::RadioButton(tr(names[count]), e.ray_sky == count)) e.ray_sky = count;
            }
            row_note(tr("Rays from every surface into the sky above it: what they meet hides the sky's light and its reflection. A cab is lit by its windows, the ground under a car and a platform under its roof go dark. Only graphics cards with ray tracing (GeForce RTX, Radeon RX 6000 and later, Arc)."));
            ImGui::BeginDisabled(e.ray_sky == 0);
            group_row(tr("Sky rays' reach, m"), Load::none, Load::none);
            viewer::slider_with_input("##sky_rays_reach", &e.ray_sky_reach, 10.0f, 400.0f, "%.0f", "%.0f");
            row_note(tr("How far a ray looks for what hides the sky: farther finds a hill or a building across the street, and costs more."));
            group_row(tr("Denoise the rays (SVGF): even light without grain and blotches"), Load::negligible,
                      e.ray_sky > 0 && e.ray_sky_denoise ? Load::medium : Load::none);
            ImGui::Checkbox("##sky_denoise", &e.ray_sky_denoise);
            row_note(tr("Five passes of an edge-aware filter over the rays' light, after its frames are averaged: a wall's corner and a shade's edge stay sharp, the grain between goes. Off: the frames' average alone."));
            group_row(tr("Light thrown back by rays (lamps, sun, sky)"), Load::negligible, e.ray_bounce ? Load::high : Load::none);
            ImGui::Checkbox("##sky_bounce", &e.ray_bounce);
            row_note(tr("The same rays: where one meets a wall, a platform or a desk, their light (the lamps', the cab's, the sun's, as the last frame drew them) lights the surface. A station under its lamps lights the cars at night, the sun on the floor lights the cab. Needs the sky's light by rays."));
            ImGui::BeginDisabled(!e.ray_bounce);
            group_row(tr("Light thrown back's strength"), Load::none, Load::none);
            viewer::slider_with_input("##sky_bounce_strength", &e.ray_bounce_strength, 0.0f, 2.0f, "%.2f", "%.2f");
            ImGui::EndDisabled();
            ImGui::EndDisabled();
            ImGui::EndTable();
        }

        ImGui::SeparatorText("Bloom");
        if (begin_group("##bloom", label_width)) {
            group_row(tr("Bloom: light spreads round lamps, signals and the sun (HDR)"), Load::negligible, Load::negligible);
            ImGui::Checkbox("##bloom", &e.bloom);
            row_note(tr("The lights' glow and what is brighter than white, spread round them as an eye and a lens scatter it."));
            ImGui::BeginDisabled(!e.bloom);
            group_row(tr("Bloom strength"), Load::none, Load::none);
            viewer::slider_with_input("##bloom_strength", &e.bloom_strength, 0.0f, 3.0f, "%.2f", "%.2f");
            group_row(tr("At night from the textures' brightest too (lamps' bulbs, lit windows, signs)"), Load::none, Load::none);
            ImGui::Checkbox("##bloom_textures", &e.bloom_textures);
            row_note(tr("Only what a texture paints near white: a dark wall, or a lamp's light painted onto a platform, does not glow. Off: only the signals, the train's lights and the sun."));
            ImGui::EndDisabled();
            group_row(tr("Light shafts: the sun's beams in the air through trees, windows and clouds (HDR, not as in RTS)"), Load::negligible,
                      Load::medium);
            ImGui::Checkbox("##light_shafts", &e.light_shafts);
            row_note(tr("Each pixel's view ray marched through the sun shadows and the clouds' at half the screen's size: the shadows stand in the air as beams. They need the sun shadows."));
            ImGui::BeginDisabled(!e.light_shafts);
            group_row(tr("Light shafts' strength"), Load::none, Load::none);
            viewer::slider_with_input("##shafts_strength", &e.light_shafts_strength, 0.0f, 4.0f, "%.2f", "%.2f");
            ImGui::EndDisabled();
            ImGui::EndTable();
        }

        ImGui::SeparatorText(tr("Lamps"));
        if (begin_group("##lamps", label_width)) {
            group_row(tr("Every lamp, clustered"), Load::negligible, Load::medium);
            ImGui::Checkbox("##clusters", &e.clustered_lights);
            row_note(tr("Every lamp and headlight near the camera lights the scene, not RTS's nine a ring."));
            {
                int count = static_cast<int>(e.lamp_shadows);
                const Load load = count == 0 ? Load::none : count <= 2 ? Load::medium : count <= 4 ? Load::above_medium : Load::high;
                group_row(tr("Lamp shadows"), load, load);
                if (ImGui::SliderInt("##lamp_shadows", &count, 0, static_cast<int>(renderer::SceneEffects::max_lamp_shadows)))
                    e.lamp_shadows = static_cast<std::uint32_t>(count);
                row_note(tr("Lamps that throw shadows: those lighting the cab (or the view) most, by power, direction and reach, so a floodlight does not shine through the roof. Each is one more pass."));
            }
            {
                const Load load = g.light_range < 1.0f ? Load::negligible : g.light_range <= 1000.0f ? Load::medium : Load::above_medium;
                group_row(tr("Light range"), load, load);
                viewer::slider_with_input("##light_range", &g.light_range, 0.0f, 3000.0f, g.light_range < 1.0f ? tr("as RTS") : tr("%.0f m"), "%.0f");
                row_note(tr("How far the scenery's lamps and floodlights still light the scene; at 0 as RTS's MaxLightDistance."));
            }
            group_row(tr("Headlight reach"), Load::none, Load::negligible);
            viewer::slider_with_input("##headlight_reach", &g.headlight_reach, 1.0f, 5.0f, "x%.1f", "%.1f");
            row_note(tr("How far the trains' headlights and searchlights reach, as a factor of their .eng; 1 as RTS."));
            group_row(tr("Physical light falloff"), Load::none, Load::none);
            ImGui::Checkbox("##light_falloff", &g.physical_light);
            row_note(tr("Headlights and lamps fall off as 1/distance squared with a soft cone edge; off: the RTS light shapes."));
            group_row(tr("Lamps in daylight"), Load::none, Load::none);
            viewer::slider_with_input("##lamps_daylight", &e.lamps_in_daylight, 0.0f, 1.0f, "%.2f", "%.2f");
            row_note(tr("How strong lamps are in full daylight against the night: an eye used to the sun hardly sees a cab lamp. 1: as at night."));
            group_row(tr("Night sky light"), Load::none, Load::none);
            viewer::slider_with_input("##night_ambient", &g.night_ambient, 0.5f, 8.0f, "%.2f", "%.2f", ImGuiSliderFlags_Logarithmic);
            row_note(tr("The environment's ambient light at night, as a factor: the unlit surroundings brighter, the lamps as they are. No effect by day."));
            group_row(tr("Ground bounce"), Load::none, Load::negligible);
            viewer::slider_with_input("##ground_bounce", &e.ground_bounce, 0.0f, 0.5f, "%.2f", "%.2f");
            row_note(tr("Light the sunlit ground throws back onto bogies and the underframe, as the ground's reflectance (ballast and grass about 0.2). 0: none."));
            group_row(tr("Light in the cab by day"), Load::none, Load::negligible);
            viewer::slider_with_input("##indoor_light", &e.indoor_light, 0.0f, 1.0f, "%.2f", "%.2f");
            row_note(tr("The sun through the windows and the sky's light thrown about the cab or salon you are in, which the shadows alone leave dark. 0: none."));
            group_row(tr("A lamp throws no shadow of its own model"), Load::negligible, Load::none);
            ImGui::Checkbox("##lamp_own_model", &g.lamp_own_model);
            ImGui::EndTable();
        }
        ImGui::EndDisabled();

        ImGui::SeparatorText(tr("Sky and water"));
        if (begin_group("##sky", label_width)) {
            group_row(tr("openRTS sky: atmosphere, volumetric clouds (not as in RTS)"), Load::negligible, Load::above_medium);
            ImGui::Checkbox("##native_sky", &g.native_sky);
            ImGui::BeginDisabled(!g.native_sky);
            group_row(tr("Cloud cover by the weather (clear 42 %, snow 95 %, rain 92 %, thunderstorm 97 %)"), Load::none, Load::none);
            ImGui::Checkbox("##cloud_cover_weather", &g.cloud_cover_weather);
            ImGui::BeginDisabled(g.cloud_cover_weather);
            group_row(tr("Cloud cover"), Load::none, Load::negligible);
            viewer::slider_with_input("##cloud_cover", &g.cloud_cover, 0.0f, 100.0f, "%.0f %%", "%.0f");
            ImGui::EndDisabled();
            ImGui::BeginDisabled(!g.experimental);
            group_row(tr("Cloud shadows on the ground (experimental renderer)"), Load::none, Load::medium);
            ImGui::Checkbox("##cloud_shadows", &g.cloud_shadows);
            ImGui::BeginDisabled(!g.cloud_shadows);
            group_row(tr("Cloud shadow darkness (the sun a thick cloud takes)"), Load::none, Load::none);
            viewer::slider_with_input("##cloud_shadow_darkness", &g.cloud_shadow_darkness, 0.0f, 100.0f, "%.0f %%", "%.0f");
            group_row(tr("Cloud shadow sharpness (1: soft, as the clouds)"), Load::none, Load::none);
            viewer::slider_with_input("##cloud_shadow_sharpness", &g.cloud_shadow_sharpness, 1.0f, 10.0f, "%.1f", "%.1f");
            ImGui::EndDisabled();
            ImGui::EndDisabled();
            ImGui::EndDisabled();
            ImGui::BeginDisabled(!g.experimental);
            group_row(tr("Aerial perspective"), Load::none, Load::negligible);
            ImGui::Checkbox("##aerial", &e.aerial_perspective);
            row_note(tr("Distance haze thinning with height and brighter towards the sun, instead of RTS's linear fog."));
            ImGui::EndDisabled();
            group_row(tr("openRTS water: waves, sky reflection, soft shores (not as in RTS)"), Load::none, Load::medium);
            ImGui::Checkbox("##native_water", &g.native_water);
            ImGui::EndTable();
        }

        ImGui::SeparatorText(tr("World"));
        if (begin_group("##world", label_width)) {
            group_row(tr("Keep trees off tracks and roads (not as in RTS)"), Load::negligible, Load::none);
            ImGui::Checkbox("##forest_clearance", &g.forest_clearance);
            ImGui::BeginDisabled(!g.forest_clearance);
            group_row(tr("Trees from the track's or road's edge"), Load::none, Load::none);
            viewer::slider_with_input("##forest_clearance_distance", &g.forest_clearance_distance, 0.5f, 20.0f, tr("%.1f m"), "%.1f");
            ImGui::EndDisabled();
            group_row(tr("Signal lights at the lens's size, far off a dot (not as in RTS)"), Load::none, Load::none);
            ImGui::Checkbox("##signal_lights", &g.signal_lights_real_size);
            group_row(tr("Night textures of the models (as in RTS)"), Load::none, Load::none);
            ImGui::Checkbox("##night_textures", &g.night_textures);
            row_note(tr("(TEXTURES\\NIGHT: lit windows and lamps painted in; off: the day's textures at night, lit by the lamps)"));
            group_row(tr("Sharp cab screens: drawn at a higher resolution (not as in RTS)"), Load::negligible, Load::negligible);
            ImGui::Checkbox("##screen_supersampling", &g.screen_supersampling);
            group_row(tr("Smooth the compression blocks of the trains' textures (BC7, not as in RTS)"), Load::medium, Load::negligible);
            ImGui::Checkbox("##smooth_train_textures", &g.smooth_train_textures);
            row_note(tr("DXT1's 4x4 blocks in the shade of cars and cabs smoothed; the first load of a train a few seconds longer, then from the cache; twice the video memory for the trains."));
            group_row(tr("Uncompressed textures and PBR maps (BC7, normals BC5)"), Load::none, Load::none);
            {
                const char* modes[] = {tr("Don't compress (as in RTS)"), tr("Compress, not kept on disk"), tr("Compress and keep on disk")};
                ImGui::SetNextItemWidth(-1.0f);
                ImGui::Combo("##compress_textures", &g.compress_textures, modes, 3);
            }
            row_note(tr("Compressed: a quarter of their video memory, barely seen; for cards with 8 GB and less. Kept on disk: the first load of a route or train longer, then read from the cache. Not kept: every load longer, nothing written."));
            {
                // The disk cache (renderer/bc7.hpp): counted every 2 s while shown.
                static renderer::TextureCacheSize cache_size;
                static double counted_at = -100.0;
                const auto folder = viewer::user_data_directory() / "texture_cache" / "bc7";
                if (ImGui::GetTime() - counted_at > 2.0) {
                    cache_size = renderer::texture_cache_size(folder);
                    counted_at = ImGui::GetTime();
                }
                group_row(tr("The compressed textures' cache on disk"), Load::none, Load::none);
                ImGui::Text(tr("%.0f MB, %llu files"), static_cast<double>(cache_size.bytes) / 1048576.0,
                            static_cast<unsigned long long>(cache_size.files));
                ImGui::SameLine();
                if (ImGui::Button(tr("Clear the cache"))) {
                    renderer::clear_texture_cache(folder);
                    counted_at = -100.0;
                }
                row_note(tr("The trains' smoothed textures and the compressed ones; cleared, they are made again on the next load."));
            }
            group_row(tr("Relief by the materials' height maps (parallax, not as in RTS)"), Load::negligible, Load::none);
            ImGui::Checkbox("##parallax", &g.effects.parallax);
            ImGui::BeginDisabled(!g.effects.parallax);
            group_row(tr("Relief out to"), Load::none, Load::none);
            viewer::slider_with_input("##parallax_distance", &g.effects.parallax_distance, 5.0f, 100.0f, tr("%.0f m"), "%.0f");
            ImGui::EndDisabled();
            row_note(tr("Only materials with a height map: the image shifts where the eye's ray meets the relief (rivets, ribs, panel seams); the outline stays flat."));
            group_row(tr("Depth for ReShade"), Load::none, Load::negligible);
            ImGui::Checkbox("##reshade_depth", &g.reshade_depth);
            row_note(tr("Keeps the scene depth to the end of the frame and, with anti-aliasing, adds a copy ReShade can take. In ReShade: RESHADE_DEPTH_INPUT_IS_REVERSED 1, RESHADE_DEPTH_MULTIPLIER 20 (see INSTALL.md)."));
            ImGui::EndTable();
        }
        hint(tr("The game reads these at its start; they are in the game's panel as well, and what is changed there shows here."));
    }
    ImGui::EndChild();
    if (g != before) viewer::save_graphics_settings(g, before);
}

namespace {
void open_page(const std::string& url);
}

// The version, the project's Discord and GitHub, then the simulator's keys
// and mouse (the game's panel has the same in its Controls tab).
void Launcher::State::draw_info(const float height) {
    if (ImGui::BeginChild("##info", {0.0f, height}, panel_flags)) {
        ImGui::TextUnformatted(core::version_text().c_str());
        if (ImGui::Button(tr("What's new: the list of changes"))) open_whats_new_all();
        if (!whats_new_error.empty()) {
            ImGui::SameLine();
            disabled_note(whats_new_error.c_str());
        }
        ImGui::TextWrapped("%s", tr("Questions, discussion and bug reports: our Discord. The releases, the source and the documentation: GitHub."));
        if (ImGui::Button(tr("Discord: join the server"))) open_page(discord_invite);
        ImGui::SameLine();
        disabled_note(discord_invite);
        if (ImGui::Button(tr("GitHub: the project's page"))) open_page(project_page);
        ImGui::SameLine();
        disabled_note(project_page);
        ImGui::SeparatorText(tr("Controls"));
        viewer::draw_controls_help();
    }
    ImGui::EndChild();
}

// The bottom bar of a game tab: what was chosen, and the button that starts
// it (Cancel while a network game is joining).
void Launcher::State::draw_bar(const float button_width, const float button_height, const float status_height) {
    const float line = ImGui::GetTextLineHeightWithSpacing();
    const float bar_height = ImGui::GetContentRegionAvail().y - status_height;
    const float bar_top = ImGui::GetCursorPosY() + (std::max)(0.0f, (bar_height - button_height) * 0.5f);
    ImGui::SetCursorPosY(bar_top + (std::max)(0.0f, (button_height - 2.0f * line) * 0.5f));
    ImGui::BeginGroup();
    if (tab == Tab::network) {
        const auto server = address_text();
        const auto who = nick_text();
        ImGui::Text("%s  ·  %s", server.empty() ? tr("no server address") : server.c_str(), who.empty() ? tr("no nick") : who.c_str());
        disabled_note(tr("The route, the time and the train come from the server."));
    } else if (!ready()) {
        disabled_note(tr("Choose a route and a consist."));
    } else if (!consist_used()) {
        const auto what = situation >= 0 ? viewer::trf("situation %s", situations[static_cast<std::size_t>(situation)].c_str())
                                         : std::string(tr("no train"));
        ImGui::Text("%s  ·  %s", route_names[static_cast<std::size_t>(route)].c_str(), what.c_str());
        ImGui::TextDisabled("%02d:%02d  ·  %s  ·  %s", minutes / 60, minutes % 60, tr(season_names[season]), tr(weather_names[weather]));
    } else {
        ImGui::Text("%s  ·  %s", route_names[static_cast<std::size_t>(route)].c_str(), consists[static_cast<std::size_t>(consist)].c_str());
        const auto& shown = path < 0 || path >= static_cast<int>(paths.size())
                                ? std::string(tr("(the route's first path)"))
                                : (paths[static_cast<std::size_t>(path)].name.empty() ? paths[static_cast<std::size_t>(path)].file
                                                                                      : paths[static_cast<std::size_t>(path)].name);
        ImGui::TextDisabled("%s  ·  %02d:%02d  ·  %s  ·  %s", shown.c_str(), minutes / 60, minutes % 60, tr(season_names[season]),
                            tr(weather_names[weather]));
    }
    ImGui::EndGroup();

    ImGui::SetCursorPos({ImGui::GetWindowContentRegionMax().x - button_width, bar_top});
    auto* large = viewer::large_font();
    if (large) ImGui::PushFont(large);
    if (running() && joining()) {
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4{0.55f, 0.22f, 0.20f, 1.0f});
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4{0.66f, 0.27f, 0.24f, 1.0f});
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4{0.48f, 0.18f, 0.16f, 1.0f});
        if (ImGui::Button(tr("Cancel"), {button_width, button_height})) cancel();
        ImGui::PopStyleColor(3);
    } else {
        const bool busy = running();
        ImGui::BeginDisabled(busy || !ready_for(tab));
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4{0.16f, 0.52f, 0.30f, 1.0f});
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4{0.20f, 0.62f, 0.36f, 1.0f});
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4{0.14f, 0.45f, 0.26f, 1.0f});
        const char* label = busy ? tr("The game is running") : tab == Tab::network ? tr("Connect") : tr("Start");
        if (ImGui::Button(label, {button_width, button_height})) launch(tab);
        ImGui::PopStyleColor(3);
        ImGui::EndDisabled();
    }
    if (large) ImGui::PopFont();
    // The map editor on the chosen route (docs/editor.md): left of Start,
    // the route all it needs (no train, no scenario).
    if (tab == Tab::single && !(running() && joining())) {
        const float editor_width = button_width * 0.7f;
        ImGui::SetCursorPos({ImGui::GetWindowContentRegionMax().x - button_width - ImGui::GetStyle().ItemSpacing.x - editor_width, bar_top});
        ImGui::BeginDisabled(running() || route < 0);
        if (ImGui::Button(tr("Map editor"), {editor_width, button_height})) launch(Tab::single, true);
        ImGui::EndDisabled();
    }
}
#endif

// The check at the start, and what a finished one leads to.
void Launcher::State::poll_update() {
    using Stage = update::Updater::Stage;
    if (!update_started && update_check) {
        update_started = true;
        updater.check(std::string(core::version()));
    }
    if (old_files_again != std::chrono::steady_clock::time_point{} && std::chrono::steady_clock::now() >= old_files_again) {
        old_files_again = {};
        update::remove_old_files(old_files());
    }
    const auto now = updater.status();
    if (update_seen == Stage::checking && now.stage != Stage::checking) {
        // Offered when newer, unless skipped (asked for by hand: anyway).
        if (now.stage == Stage::available && now.release && (update_manual || remembered("update_skip").value_or("") != now.release->tag))
            offer_update();
        update_manual = false;
    }
    if (now.stage == Stage::installed) restart = true;
    update_seen = now.stage;
    check_whats_new();
}

#ifdef OPENRTS_HAS_IMGUI
namespace {

void open_page(const std::string& url) {
#ifdef _WIN32
    if (url.rfind("https://", 0) != 0) return;
    const int size = MultiByteToWideChar(CP_UTF8, 0, url.data(), static_cast<int>(url.size()), nullptr, 0);
    std::wstring wide(static_cast<std::size_t>(size), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, url.data(), static_cast<int>(url.size()), wide.data(), size);
    ShellExecuteW(nullptr, L"open", wide.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
#else
    (void)url;
#endif
}

[[nodiscard]] std::string failure_text(const update::Updater::Status& status) {
    std::string text = tr(status.error.c_str());
    if (!status.detail.empty()) text += ": " + status.detail;
    return text;
}

void draw_changes(const std::vector<update::VersionChanges>& versions, float height, bool folded);

} // namespace

// The offer: what is new, then update / the release's page / later / skip;
// the download's progress; a failure.
void Launcher::State::draw_update_popup() {
    using Stage = update::Updater::Stage;
    // Not over "What's new": one after the other.
    if (update_popup && !ImGui::IsPopupOpen("##whats_new")) {
        ImGui::OpenPopup("##update");
        update_popup = false;
    }
    const auto& io = ImGui::GetIO();
    const auto offered = updater.status();
    const bool with_changes = offered.release && !offered.release->changes.empty();
    ImGui::SetNextWindowPos({io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f}, ImGuiCond_Always, {0.5f, 0.5f});
    ImGui::SetNextWindowSize({(std::min)(with_changes ? 820.0f : 620.0f, io.DisplaySize.x - 40.0f), 0.0f});
    if (!ImGui::BeginPopupModal("##update", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove))
        return;
    const auto now = updater.status();
    if (!now.release || (now.stage != Stage::available && now.stage != Stage::downloading && now.stage != Stage::installing &&
                         now.stage != Stage::installed && now.stage != Stage::failed)) {
        ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
        return;
    }
    const auto& release = *now.release;
    if (auto* large = viewer::large_font()) ImGui::PushFont(large);
    ImGui::TextUnformatted(tr("A new version of openRTS"));
    if (viewer::large_font()) ImGui::PopFont();
    ImGui::TextUnformatted(trf("%s is out; you have %s.", release.tag.c_str(), std::string(core::version()).c_str()).c_str());
    if (!release.changes.empty()) {
        // Its CHANGELOG: every version since this one.
        ImGui::Spacing();
        ImGui::TextUnformatted(tr("What changed since your version:"));
        draw_changes(release.changes, (std::min)(420.0f, io.DisplaySize.y * 0.5f), false);
    } else if (!release.summary.empty()) {
        ImGui::Spacing();
        ImGui::TextWrapped("%s", release.summary.c_str());
    }
    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();
    const float button_height = ImGui::GetFrameHeight() * 1.3f;
    switch (now.stage) {
    case Stage::available: {
        const bool can_install = !update_dev && update_writable;
        if (update_dev) {
            hint(tr("This is a build folder of the sources: an update does not replace it. The release can be downloaded from its page."));
        } else if (!update_writable) {
            warning(trf("The game's folder cannot be written to (%s): download the release from its page, or start the menu as administrator.",
                        utf8(exe_dir).c_str())
                        .c_str());
        } else if (running()) {
            hint(tr("Close the game to update."));
        } else {
            hint(tr("The archive is downloaded and checked, the game's files are replaced, and the menu starts again. Your settings stay."));
        }
        ImGui::Spacing();
        if (can_install) {
            ImGui::BeginDisabled(running());
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4{0.16f, 0.52f, 0.30f, 1.0f});
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4{0.20f, 0.62f, 0.36f, 1.0f});
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4{0.14f, 0.45f, 0.26f, 1.0f});
            if (ImGui::Button(tr("Update"), {0.0f, button_height})) updater.install(exe_dir, update_folder(), old_files());
            ImGui::PopStyleColor(3);
            ImGui::EndDisabled();
            ImGui::SameLine();
        }
        if (ImGui::Button(tr("Release page"), {0.0f, button_height})) open_page(release.page);
        ImGui::SameLine();
        if (ImGui::Button(tr("Later"), {0.0f, button_height})) ImGui::CloseCurrentPopup();
        ImGui::SameLine();
        if (ImGui::Button(tr("Skip this version"), {0.0f, button_height})) {
            remember("update_skip", release.tag);
            ImGui::CloseCurrentPopup();
        }
        break;
    }
    case Stage::downloading: {
        const double total = static_cast<double>(now.total);
        const float fraction = total > 0.0 ? static_cast<float>(static_cast<double>(now.done) / total) : 0.0f;
        const auto label = trf("Downloading: %.1f of %.1f MB", static_cast<double>(now.done) / 1048576.0, total / 1048576.0);
        ImGui::ProgressBar(fraction, {-FLT_MIN, 0.0f}, label.c_str());
        ImGui::Spacing();
        if (ImGui::Button(tr("Cancel"), {0.0f, button_height})) updater.cancel();
        break;
    }
    case Stage::installing: ImGui::TextUnformatted(tr("Checking the archive and installing...")); break;
    case Stage::installed: ImGui::TextUnformatted(tr("Installed. The menu starts again.")); break;
    case Stage::failed:
        warning(failure_text(now).c_str());
        ImGui::Spacing();
        if (!update_dev && update_writable) {
            ImGui::BeginDisabled(running());
            if (ImGui::Button(tr("Try again"), {0.0f, button_height})) updater.install(exe_dir, update_folder(), old_files());
            ImGui::EndDisabled();
            ImGui::SameLine();
        }
        if (ImGui::Button(tr("Release page"), {0.0f, button_height})) open_page(release.page);
        ImGui::SameLine();
        if (ImGui::Button(tr("Close"), {0.0f, button_height})) ImGui::CloseCurrentPopup();
        break;
    default: break;
    }
    ImGui::EndPopup();
}

// Settings: this version, the check at the start, the last check's answer.
void Launcher::State::draw_update_settings(const float label_width) {
    using Stage = update::Updater::Stage;
    ImGui::SeparatorText(tr("Updates"));
    if (begin_form("##update_form", label_width)) {
        form_row(tr("Version"));
        ImGui::TextUnformatted(core::version_text().c_str());
        form_row(tr("Check for a new version at the start"));
        if (ImGui::Checkbox("##update_check", &update_check)) remember("update_check", update_check ? "1" : "0");
        ImGui::EndTable();
    }
    const auto now = updater.status();
    switch (now.stage) {
    case Stage::checking: hint(tr("Asking GitHub for the latest version...")); break;
    case Stage::up_to_date:
        hint(trf("This is the latest version (%s).", now.release ? now.release->tag.c_str() : "").c_str());
        break;
    case Stage::available:
    case Stage::downloading:
    case Stage::installing:
    case Stage::installed:
        if (now.release) {
            ImGui::TextUnformatted(trf("Version %s is out.", now.release->tag.c_str()).c_str());
            ImGui::SameLine();
            if (ImGui::SmallButton(tr("Update..."))) offer_update();
        }
        break;
    case Stage::failed: warning(failure_text(now).c_str()); break;
    default: break;
    }
    ImGui::BeginDisabled(updater.busy());
    if (ImGui::Button(tr("Check now"))) {
        update_manual = true;
        updater.check(std::string(core::version()));
    }
    ImGui::EndDisabled();
    hint(tr("The menu asks GitHub for the latest release (not the nightly build). An update downloads its archive, checks it and replaces the game's files; the settings stay."));
}

namespace {

// A line of the list of changes, wrapped at the region's edge word by word:
// **...** in the label's colour, `...` in the code's; a bullet before an
// item, its wrapped lines under its text.
void rich_text(const std::string_view text, const float indent, const bool bullet) {
    constexpr ImU32 label_colour = IM_COL32(255, 212, 140, 255);
    constexpr ImU32 code_colour = IM_COL32(140, 200, 255, 255);
    const ImU32 text_colour = ImGui::GetColorU32(ImGuiCol_Text);
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    const float width = ImGui::GetContentRegionAvail().x;
    const float bullet_width = bullet ? ImGui::CalcTextSize("• ").x : 0.0f;
    const float left = origin.x + indent + bullet_width;
    const float right = origin.x + width;
    const float space = ImGui::CalcTextSize(" ").x;
    const float step = ImGui::GetTextLineHeightWithSpacing();
    auto* draw = ImGui::GetWindowDrawList();
    if (bullet) draw->AddText({origin.x + indent, origin.y}, text_colour, "•");

    // The words: their pieces (a style each) with no space between.
    struct Piece {
        std::string_view text;
        ImU32 colour;
    };
    std::vector<Piece> word;
    float x = left, y = origin.y;
    bool bold = false, code = false;
    const auto put_word = [&] {
        if (word.empty()) return;
        float word_width = 0.0f;
        for (const auto& piece : word)
            word_width += ImGui::CalcTextSize(piece.text.data(), piece.text.data() + piece.text.size()).x;
        if (x > left) {
            if (x + space + word_width > right) {
                x = left;
                y += step;
            } else {
                x += space;
            }
        }
        for (const auto& piece : word) {
            draw->AddText({x, y}, piece.colour, piece.text.data(), piece.text.data() + piece.text.size());
            x += ImGui::CalcTextSize(piece.text.data(), piece.text.data() + piece.text.size()).x;
        }
        word.clear();
    };
    std::size_t start = 0;
    const auto cut = [&](const std::size_t end) {
        if (end > start) word.push_back({text.substr(start, end - start), code ? code_colour : bold ? label_colour : text_colour});
    };
    for (std::size_t i = 0; i < text.size();) {
        if (text[i] == ' ') {
            cut(i);
            put_word();
            start = ++i;
        } else if (text[i] == '`') {
            cut(i);
            code = !code;
            start = ++i;
        } else if (!code && text.compare(i, 2, "**") == 0) {
            cut(i);
            bold = !bold;
            i += 2;
            start = i;
        } else {
            ++i;
        }
    }
    cut(text.size());
    put_word();
    ImGui::Dummy({width, y - origin.y + ImGui::GetTextLineHeight()});
}

// An item's short label ("3ЭС4К: заработал МСУД", up to 40 letters before
// its first colon, outside quotes and code) marked as **...**, as the
// release's Discord message shows it (discord_announce.py); an item with
// marks of its own or a sentence before any colon as it is.
[[nodiscard]] std::string labelled(const std::string& text) {
    if (text.find("**") != std::string::npos) return text;
    int quotes = 0, letters = 0;
    bool straight = false, code = false;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const auto c = static_cast<unsigned char>(text[i]);
        if ((c & 0xC0) != 0x80) ++letters;
        if (c == '`') {
            code = !code;
        } else if (code) {
            continue;
        } else if (text.compare(i, 2, "«") == 0) {
            ++quotes;
        } else if (text.compare(i, 2, "»") == 0) {
            quotes = (std::max)(quotes - 1, 0);
        } else if (c == '"') {
            straight = !straight;
        } else if (quotes == 0 && !straight && (c == ':' || c == '.' || c == ';') && i + 1 < text.size() && text[i + 1] == ' ') {
            if (c != ':' || letters > 41 || i == 0) return text;
            return "**" + text.substr(0, i) + "**" + text.substr(i);
        }
    }
    return text;
}

// The versions' changes in a scrolled region of `height`: each version's
// tag and title, its headings and items. Folded: each version under a
// header of its own, the first open.
void draw_changes(const std::vector<update::VersionChanges>& versions, const float height, const bool folded) {
    if (!ImGui::BeginChild("##changes", {0.0f, height}, viewer::menu::panel_flags)) {
        ImGui::EndChild();
        return;
    }
    const float indent = ImGui::CalcTextSize("• ").x;
    for (std::size_t i = 0; i < versions.size(); ++i) {
        const auto& version = versions[i];
        std::string title = version.tag;
        if (!version.title.empty()) title += " — " + version.title;
        if (!version.released) title += std::string(" (") + tr("not released yet") + ")";
        if (folded) {
            ImGui::PushID(static_cast<int>(i));
            const bool open = ImGui::CollapsingHeader(title.c_str(), i == 0 ? ImGuiTreeNodeFlags_DefaultOpen : 0);
            ImGui::PopID();
            if (!open) continue;
        } else {
            if (i > 0) ImGui::Spacing();
            if (auto* large = viewer::large_font()) ImGui::PushFont(large);
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextUnformatted(title.c_str());
            ImGui::PopTextWrapPos();
            if (viewer::large_font()) ImGui::PopFont();
        }
        for (const auto& line : version.lines) {
            switch (line.kind) {
            case update::ChangeLine::Kind::heading:
                ImGui::Spacing();
                ImGui::SeparatorText(line.text.c_str());
                break;
            case update::ChangeLine::Kind::item: rich_text(labelled(line.text), 0.0f, true); break;
            case update::ChangeLine::Kind::subitem: rich_text(labelled(line.text), indent, true); break;
            case update::ChangeLine::Kind::paragraph: rich_text(line.text, 0.0f, false); break;
            }
        }
        ImGui::Spacing();
    }
    ImGui::EndChild();
}

} // namespace

// Once a version: after an update, what changed since the version before.
void Launcher::State::check_whats_new() {
    if (whats_new_checked || !whats_new_at_start) return;
    whats_new_checked = true;
    const auto mine = update::parse_version(core::version());
    if (!mine) return;
    const auto seen_text = remembered("whats_new_seen");
    auto after = seen_text ? update::parse_version(*seen_text) : std::nullopt;
    if (after && !(*mine > *after)) return; // this one seen (or a newer one: an older build here)
    if (!after && updated_from) after = update::parse_version(*updated_from);
    // A player's first start (no RTS folder chosen): nothing to compare with.
    const bool first_start = !after && !remembered("root");
    remember("whats_new_seen", std::string(core::version()));
    if (first_start) return;
    auto changes = update::changes_between(update::parse_changelog(changelog_text()), after, mine);
    // Without the version before: this one's alone.
    if (!after && changes.size() > 1) changes.resize(1);
    if (changes.empty()) return;
    whats_new = std::move(changes);
    whats_new_all = false;
    whats_new_popup = true;
}

// The Information tab's: every version, folded.
void Launcher::State::open_whats_new_all() {
    whats_new = update::parse_changelog(changelog_text());
    whats_new_error = whats_new.empty() ? tr("No list of changes: CHANGELOG.md is not beside the game.") : "";
    whats_new_all = true;
    whats_new_popup = !whats_new.empty();
}

void Launcher::State::draw_whats_new_popup() {
    // Not over the update's offer: one after the other.
    if (whats_new_popup && !ImGui::IsPopupOpen("##update")) {
        ImGui::OpenPopup("##whats_new");
        whats_new_popup = false;
    }
    const auto& io = ImGui::GetIO();
    ImGui::SetNextWindowPos({io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f}, ImGuiCond_Always, {0.5f, 0.5f});
    ImGui::SetNextWindowSize({(std::min)(820.0f, io.DisplaySize.x - 40.0f), 0.0f});
    if (!ImGui::BeginPopupModal("##whats_new", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove))
        return;
    if (auto* large = viewer::large_font()) ImGui::PushFont(large);
    ImGui::TextUnformatted(tr("What's new in openRTS"));
    if (viewer::large_font()) ImGui::PopFont();
    if (!whats_new_all) ImGui::TextUnformatted(trf("Your version: %s.", std::string(core::version()).c_str()).c_str());
    ImGui::Spacing();
    draw_changes(whats_new, (std::min)(520.0f, io.DisplaySize.y * 0.62f), whats_new_all);
    ImGui::Spacing();
    const float button_height = ImGui::GetFrameHeight() * 1.3f;
    if (ImGui::Button(tr("Close"), {0.0f, button_height}) || ImGui::IsKeyPressed(ImGuiKey_Escape)) ImGui::CloseCurrentPopup();
    const auto newest = std::find_if(whats_new.begin(), whats_new.end(), [](const auto& version) { return version.released; });
    if (newest != whats_new.end()) {
        ImGui::SameLine();
        if (ImGui::Button(trf("%s on GitHub: the whole list and the archive", newest->tag.c_str()).c_str(), {0.0f, button_height}))
            open_page("https://github.com/SmileDoge/openRTS/releases/tag/" + newest->tag);
    }
    ImGui::EndPopup();
}
#else
void Launcher::State::draw_update_popup() {}
void Launcher::State::draw_update_settings(float) {}
void Launcher::State::check_whats_new() {}
void Launcher::State::open_whats_new_all() {}
void Launcher::State::draw_whats_new_popup() {}
#endif

Launcher::Launcher(std::filesystem::path exe_dir) : state_(std::make_unique<State>()) {
    state_->exe_dir = std::move(exe_dir);
    // The last update's old files (the menu that ran it may still be closing:
    // once more a few seconds on).
    update::remove_old_files(state_->old_files());
    state_->old_files_again = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    state_->update_check = remembered_int("update_check", 1) != 0;
    state_->load_settings();
    state_->scan();
    // No RTS folder yet: the settings first, where it is given.
    if (!state_->vfs) state_->tab = Tab::settings;
}

std::string Launcher::command() const { return state_->command_line(Tab::single); }

std::string Launcher::network_command() const { return state_->command_line(Tab::network); }

void Launcher::show_tab(const std::string_view key) {
    for (int i = 0; i < tab_count; ++i) {
        if (key != tab_keys[i]) continue;
        state_->tab = static_cast<Tab>(i);
        state_->select_tab = true;
    }
}

std::string Launcher::summary() const {
    const auto& s = *state_;
    return "root " + utf8(s.root) + ": " + std::to_string(s.routes.size()) + " routes, " + std::to_string(s.consists.size()) +
           " consists, " + std::to_string(s.paths.size()) + " paths of the chosen route; tab " + tab_keys[static_cast<int>(s.tab)] +
           "; server " + s.address_text() + " as " + s.nick_text() + (s.status.empty() ? "" : " (" + s.status + ")");
}

Launcher::~Launcher() {
#ifdef _WIN32
    if (state_->process) CloseHandle(state_->process);
#endif
}

void Launcher::set_update_check(const bool on) { state_->update_check = on && state_->update_check; }

void Launcher::set_updated_from(std::string version) {
    state_->status = trf("openRTS is updated: %s -> %s.", version.c_str(), std::string(core::version()).c_str());
    state_->updated_from = std::move(version);
}

void Launcher::set_whats_new_at_start(const bool on) { state_->whats_new_at_start = on; }

void Launcher::show_whats_new() { state_->open_whats_new_all(); }

bool Launcher::wants_close() const { return state_->restart; }

void Launcher::discord_join(const std::string& secret) { state_->join_from_discord(secret); }

std::optional<viewer::ScenePresence> Launcher::presence() const {
    if (state_->running()) return std::nullopt;
    return viewer::ScenePresence{.details = tr("In the menu")};
}

void Launcher::update(renderer::ModelRenderer&, viewer::ViewerCamera&, const viewer::SceneClock&, const viewer::SceneInput&) {
    state_->poll();
    state_->poll_update();
}

viewer::SceneEnvironment Launcher::environment() const {
    viewer::SceneEnvironment environment;
    environment.clear_colour = {0.10f, 0.11f, 0.13f, 1.0f};
    return environment;
}

void Launcher::draw_overlay(const viewer::ViewerCamera&) const {
#ifdef OPENRTS_HAS_IMGUI
    auto& s = *state_;
    const auto& io = ImGui::GetIO();
    const MenuStyle style;
    ImGui::SetNextWindowPos({0.0f, 0.0f});
    ImGui::SetNextWindowSize(io.DisplaySize);
    constexpr auto flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                           ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings |
                           ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoScrollbar;
    ImGui::Begin("##launcher", nullptr, flags);

    // The name, then the tabs.
    if (auto* title = viewer::title_font()) {
        ImGui::PushFont(title);
        ImGui::TextUnformatted("openRTS");
        ImGui::PopFont();
    } else {
        ImGui::TextUnformatted("openRTS");
    }
    s.draw_tabs();
    ImGui::Spacing();

    // The bottom keeps its height (the separator with its spacing, on a game
    // tab the button, a status line or two); the tab's panels take the rest.
    constexpr float button_width = 240.0f, button_height = 46.0f;
    const bool game_tab = s.tab == Tab::single || s.tab == Tab::network;
    const auto& style_now = ImGui::GetStyle();
    const float status_height = s.status.empty() ? 0.0f : ImGui::GetTextLineHeightWithSpacing() * 2.0f;
    const float bar = (game_tab ? button_height + style_now.ItemSpacing.y * 4.0f : style_now.ItemSpacing.y * 2.0f) + 6.0f;
    const float middle = (std::max)(200.0f, ImGui::GetContentRegionAvail().y - bar - status_height);

    ImGui::BeginDisabled(s.running());
    switch (s.tab) {
    case Tab::single: s.draw_single(middle); break;
    case Tab::network: s.draw_network(middle); break;
    case Tab::settings: s.draw_settings(middle); break;
    case Tab::graphics: s.draw_graphics(middle); break;
    case Tab::info: s.draw_info(middle); break;
    }
    ImGui::EndDisabled();

    s.draw_update_popup();
    s.draw_whats_new_popup();

    ImGui::Separator();
    if (game_tab) s.draw_bar(button_width, button_height, status_height);
    if (!s.status.empty()) {
        const bool failed = s.net_step == NetStep::failed;
        ImGui::PushStyleColor(ImGuiCol_Text, failed ? ImVec4{1.0f, 0.55f, 0.45f, 1.0f} : ImVec4{0.95f, 0.80f, 0.45f, 1.0f});
        ImGui::TextWrapped("%s", s.status.c_str());
        ImGui::PopStyleColor();
    }
    ImGui::End();
#endif
}

} // namespace openrts::game
