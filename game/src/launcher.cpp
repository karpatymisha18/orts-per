#include "launcher.hpp"

#include <algorithm>
#include <array>
#include <atomic>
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
#include <thread>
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
#include <openrts/assets/route_content.hpp>
#include <openrts/formats/route_world.hpp>
#include <openrts/formats/train_path.hpp>
#include <openrts/renderer/webgpu_context.hpp>

#include "benchmark.hpp"
#include "benchmark_graph.hpp"
#include "benchmark_site.hpp"
#include "controls_help.hpp"
#include "debug_view.hpp"
#include "discord_status.hpp"
#include "file_dialog.hpp"
#include "frame_limiter.hpp"
#include "brake_settings_ui.hpp"
#include "graphics_presets_ui.hpp"
#include "atmosphere_ui.hpp"
#include "graphics_quality.hpp"
#include "sound_extras_ui.hpp"
#include "sound_mixer.hpp"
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
// Controls tab of the keys alone, remembered as "controls"). benchmark: the
// benchmark's scene, its results and their message for Discord
// (docs/benchmark.md).
enum class Tab { single, network, settings, graphics, benchmark, info };
// The benchmark started: the ordinary one, the full one, the A/B run.
enum class BenchKind { normal, full, ab };
constexpr const char* tab_keys[] = {"single", "network", "settings", "graphics", "benchmark", "info"};
constexpr const char* discord_invite = "https://discord.openrts.dev";
constexpr const char* project_page = "https://github.openrts.dev";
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
    // openRTS's САВПЭ: its timetable maker opens once the train is on its
    // path (docs/savpe.md, stage 4; the game reads savpe_maker_on_spawn).
    bool savpe_maker = false;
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
    // The benchmark (docs/benchmark.md): the scene chosen, the results kept
    // (the newest first) and the one shown, the running one's file.
    int bench_scene = 0;
    std::vector<fs::path> bench_files;
    std::vector<std::optional<viewer::BenchmarkRun>> bench_rows; // their summaries, read once
    int bench_chosen = -1;
    // The one shown: from its JSON (the frames too) when there, else its
    // summary; its parts' graphs as drawn last.
    std::optional<viewer::BenchmarkRun> bench_shown;
    std::vector<viewer::BenchmarkGraph> bench_graphs;
    int bench_part = 0; // the full one's part whose graph is shown
    int bench_view = 0; // the result's tab: 0 the message, 1 the graph
    bool bench_view_set = false; // bench_view chosen from outside (--benchmark-view)
    fs::path bench_file;      // the running benchmark's result
    bool bench_game = false;  // the running game is a benchmark
    bool bench_full = false;  // ... the full one (every preset, both renderers)
    bool bench_ab = false;    // ... the A/B run (High, one change a part)
    // --run-benchmark ab-study: the A/B run's study of the cut-outs;
    // --benchmark-ab-height: an A/B run's parts drawn at that height
    // (docs/benchmark.md; research, no button).
    bool bench_ab_study = false;
    // --run-benchmark refused: other programs on the video card (main.cpp's
    // exit code gpu_busy).
    bool bench_refused_busy = false;
    int bench_ab_height = 0;
    int bench_seconds = 0;    // --benchmark-seconds: each measure's (checks)
    std::optional<BenchKind> bench_start; // --run-benchmark: started at once ...
    bool bench_close = false;        // ... and the menu closed when it ends
    // Other programs on the video card (gpu_busy.hpp): checked for 2 s on a
    // thread before a benchmark starts; busy, the player is asked (start
    // anyway, or cancel); --benchmark-ignore-busy: not asked.
    struct BusyJob {
        std::thread thread;
        std::atomic<bool> done{false};
        BenchKind kind = BenchKind::normal;
        viewer::GpuBusyCheck check;
    };
    std::unique_ptr<BusyJob> bench_busy_job;
    std::optional<std::pair<BenchKind, viewer::GpuBusyCheck>> bench_busy_ask;
    bool bench_ignore_busy = false;
    std::string bench_note;   // under the buttons: copied, or why not
    // The benchmark's site (docs/benchmark.md, "The site"): its address
    // (--bench-site, OPENRTS_BENCH_SITE, else bench.openrts.dev), the nick
    // typed for it (this run only), the chosen result's upload (its text
    // file keeps it), the upload or the delete running on its own thread.
    std::string bench_site = viewer::benchmark_site_address();
    std::array<char, 96> bench_nick{};
    std::optional<viewer::BenchmarkUpload> bench_upload;
    struct SiteJob {
        std::thread thread;
        std::atomic<bool> done{false};
        bool deleting = false;
        fs::path file; // the result's text file
        viewer::BenchmarkSiteAnswer answer;
    };
    std::unique_ptr<SiteJob> bench_job;
    std::string bench_site_note; // what the last upload or delete came to
    bool bench_site_failed = false;
    // --upload-benchmark, --delete-benchmark-upload: done at the start with
    // the newest result, the menu closed after (checks).
    bool bench_site_upload_now = false, bench_site_delete_now = false, bench_site_close = false;
    bool registry_missing = false; // "From the registry" found nothing
    // MVer = 1 in RTS's registry key (core/installation.hpp), read once.
    std::optional<std::optional<bool>> mver;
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
    bool quit = false;            // the game's menu: "Quit the game", this one closes too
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
        savpe_maker = remembered_int("savpe_maker_on_spawn", 0) != 0;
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
        remember("savpe_maker_on_spawn", savpe_maker ? "1" : "0");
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

    // ROUTES as the VFS shows it: the folders with a .trk.
    void list_routes() {
        routes.clear();
        route_names.clear();
        if (!vfs) return;
        if (const auto folder = core::VirtualPath::parse("ROUTES")) {
            for (const auto& entry : vfs->list(*folder)) {
                if (!entry.directory) continue;
                bool track = false;
                bool from_mod = false; // its .trk from MODS_OPENRTS (docs/vfs.md, "A route as a mod")
                for (const auto& file : vfs->list(entry.path)) {
                    if (file.directory || !lower(std::string(file.path.filename())).ends_with(".trk")) continue;
                    track = true;
                    if (const auto origin = vfs->origin(file.path); origin && origin->layer == core::VfsLayer::mod) from_mod = true;
                }
                if (!track) continue;
                routes.emplace_back(entry.path.filename());
                // The route's Name as RTS's menu shows it (a converted ZDS
                // route's "Kyiv-Poltava (ZDS)"), else its folder.
                std::string shown;
                try {
                    shown = formats::load_route_definition(*vfs, entry.path).name;
                } catch (const std::exception&) {
                }
                if (shown.empty()) shown = routes.back();
                // A route built from an openRTS project (docs/editor.md, 2.4).
                if (assets::read_route_manifest(*vfs, entry.path)) shown += tr(" (openRTS)");
                if (from_mod) shown += tr(" (mod)");
                route_names.push_back(shown);
            }
        }
    }

    // A project built while the game or the editor ran: its route is in the
    // list at once (docs/editor.md, 2.3), the chosen route kept.
    void add_built_routes() {
        if (!vfs || core::mount_new_built_routes(*vfs, root) == 0) return;
        const auto chosen = route >= 0 && static_cast<std::size_t>(route) < routes.size() ? routes[static_cast<std::size_t>(route)] : std::string{};
        list_routes();
        route = -1;
        for (std::size_t i = 0; i < routes.size(); ++i)
            if (!chosen.empty() && core::fold_case(routes[i]) == core::fold_case(chosen)) route = static_cast<int>(i);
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
        list_routes();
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
    [[nodiscard]] bool ready_for(const Tab which) const {
        return which == Tab::network ? network_ready() : which == Tab::benchmark ? benchmark_ready() : ready();
    }

    // The benchmark's scene, its route in the RTS folder.
    [[nodiscard]] const viewer::BenchmarkScene& chosen_bench_scene() const {
        const auto scenes = viewer::benchmark_scenes();
        return scenes[static_cast<std::size_t>(std::clamp(bench_scene, 0, static_cast<int>(scenes.size()) - 1))];
    }
    [[nodiscard]] bool has_route(const std::string_view folder) const {
        return std::any_of(routes.begin(), routes.end(), [&](const std::string& r) { return core::fold_case(r) == core::fold_case(std::string(folder)); });
    }
    [[nodiscard]] bool benchmark_ready() const { return vfs != nullptr && has_route(chosen_bench_scene().route); }
    // A measure's seconds: the full one's parts', or the scene's.
    [[nodiscard]] int bench_measure_seconds() const {
        return bench_seconds > 0 ? bench_seconds
               : bench_ab        ? viewer::ab_benchmark_seconds
               : bench_full      ? viewer::full_benchmark_seconds
                                 : chosen_bench_scene().seconds;
    }
    // --run-benchmark: started on the first frame; not ready, the menu
    // closes at once when it was to close after it.
    void start_benchmark_now() {
        if (!bench_start || running()) return;
        const BenchKind kind = *bench_start;
        bench_start.reset();
        launch_benchmark(kind);
    }

    // The results kept, the newest chosen (or the one given).
    void load_bench_results(const fs::path& choose = {}) {
        bench_files = viewer::benchmark_files();
        bench_rows.clear();
        for (const auto& file : bench_files) bench_rows.push_back(viewer::read_benchmark_summary(file));
        bench_chosen = bench_files.empty() ? -1 : 0;
        for (std::size_t i = 0; i < bench_files.size() && !choose.empty(); ++i)
            if (bench_files[i] == choose) bench_chosen = static_cast<int>(i);
        show_bench_result();
    }
    void show_bench_result() {
        bench_shown.reset();
        bench_graphs.clear();
        bench_part = 0;
        bench_note.clear();
        if (bench_chosen < 0 || bench_chosen >= static_cast<int>(bench_files.size())) return;
        const auto& file = bench_files[static_cast<std::size_t>(bench_chosen)];
        bench_shown = viewer::read_benchmark_json(viewer::benchmark_sibling(file, ".json"));
        if (!bench_shown) bench_shown = bench_rows[static_cast<std::size_t>(bench_chosen)];
        if (bench_shown) bench_graphs.resize(bench_shown->segments.size());
        bench_upload = viewer::read_benchmark_upload(file);
        if (!bench_job) {
            bench_site_note.clear();
            bench_site_failed = false;
        }
    }
    // The chosen result sent to the site, or deleted from it, on a thread
    // of its own (the menu keeps drawing); poll_site() takes the answer.
    void start_site_job(const bool deleting) {
        if (bench_job || bench_chosen < 0 || bench_chosen >= static_cast<int>(bench_files.size())) return;
        // One upload a result: its key would be lost by a second. A delete
        // needs the key on this computer.
        if (deleting != bench_upload.has_value() || (deleting && bench_upload->delete_token.empty())) return;
        auto job = std::make_unique<SiteJob>();
        job->deleting = deleting;
        job->file = bench_files[static_cast<std::size_t>(bench_chosen)];
        SiteJob* raw = job.get();
        if (deleting) {
            raw->thread = std::thread([raw, upload = *bench_upload] {
                raw->answer = viewer::delete_benchmark_upload(upload);
                raw->done = true;
            });
        } else {
            raw->thread = std::thread([raw, site = bench_site, json = viewer::benchmark_sibling(raw->file, ".json"), nick = std::string(bench_nick.data())] {
                raw->answer = viewer::upload_benchmark(site, json, nick);
                raw->done = true;
            });
        }
        bench_job = std::move(job);
        bench_site_note.clear();
        bench_site_failed = false;
    }
    void poll_site() {
        // --upload-benchmark / --delete-benchmark-upload: the newest result.
        if (bench_site_upload_now || bench_site_delete_now) {
            const bool deleting = bench_site_delete_now;
            bench_site_upload_now = bench_site_delete_now = false;
            if (!bench_files.empty()) {
                bench_chosen = 0;
                show_bench_result();
            }
            const bool ab = !deleting && bench_shown && bench_shown->ab;
            const bool stopped = !deleting && bench_shown && bench_shown->interrupted;
            const bool keyless = deleting && bench_upload && bench_upload->delete_token.empty();
            if (bench_files.empty() || deleting != bench_upload.has_value() || ab || stopped || keyless) {
                std::fprintf(stderr, "benchmark site: %s\n",
                             bench_files.empty() ? "no result to send"
                             : ab            ? "the newest result is an A/B run: the site does not take those"
                             : stopped       ? "the newest result is a run stopped before its end: the site does not take those"
                             : keyless       ? "the newest result's delete key is not on this computer"
                             : deleting      ? "the newest result is not on the site"
                                             : "the newest result is on the site already");
                if (bench_site_close) quit = true;
            } else {
                start_site_job(deleting);
            }
        }
        if (!bench_job || !bench_job->done) return;
        bench_job->thread.join();
        const auto job = std::move(bench_job);
        const auto& answer = job->answer;
        bench_site_failed = !answer.ok;
        if (!answer.ok) {
            bench_site_note = viewer::benchmark_site_error_text(answer, job->deleting);
        } else if (job->deleting) {
            viewer::clear_benchmark_upload(job->file);
            bench_site_note = tr("Deleted from the site.");
        } else {
            viewer::write_benchmark_upload(job->file, answer.upload);
            bench_site_note = tr("Sent. The link is in the message for Discord too.");
        }
        const bool shown = bench_chosen >= 0 && bench_chosen < static_cast<int>(bench_files.size()) &&
                           bench_files[static_cast<std::size_t>(bench_chosen)] == job->file;
        if (shown) bench_upload = viewer::read_benchmark_upload(job->file);
        if (bench_site_close) {
            // What a check reads: the answer in one line.
            if (!answer.ok)
                std::fprintf(stderr, "benchmark site: %s failed: %s %s (HTTP %d)\n", job->deleting ? "delete" : "upload", answer.error.c_str(),
                             answer.detail.c_str(), answer.status);
            else if (job->deleting)
                std::fprintf(stdout, "benchmark site: deleted %s\n", answer.upload.id.c_str());
            else
                std::fprintf(stdout, "benchmark site: sent %s %s\n", answer.upload.id.c_str(), answer.upload.url.c_str());
            std::fflush(stdout);
            quit = true;
        }
    }
    // The benchmark's button, the full one's, the A/B run's: other programs
    // on the video card checked first (poll_busy_check starts it).
    void launch_benchmark(const BenchKind kind) {
        if (running() || bench_checking()) return;
        if (bench_ignore_busy) {
            start_benchmark_game(kind);
            return;
        }
        auto job = std::make_unique<BusyJob>();
        job->kind = kind;
        BusyJob* raw = job.get();
        raw->thread = std::thread([raw] {
            raw->check = viewer::check_gpu_busy();
            raw->done = true;
        });
        bench_busy_job = std::move(job);
        status = tr("Checking whether other programs are using the video card (2 s)...");
    }
    [[nodiscard]] bool bench_checking() const noexcept { return bench_busy_job != nullptr || bench_busy_ask.has_value(); }
    void poll_busy_check() {
        if (!bench_busy_job || !bench_busy_job->done) return;
        bench_busy_job->thread.join();
        const auto job = std::move(bench_busy_job);
        status.clear();
        if (!job->check.busy) {
            start_benchmark_game(job->kind);
            return;
        }
        const auto text = viewer::gpu_busy_text(job->check);
        if (bench_close) {
            // --run-benchmark: said and not started.
            std::fprintf(stderr, "%s\n%s\n", viewer::trf("benchmark: not started: %s", text.c_str()).c_str(),
                         tr("benchmark: --benchmark-ignore-busy starts it anyway."));
            bench_refused_busy = true;
            quit = true;
            return;
        }
        bench_busy_ask.emplace(job->kind, job->check);
        status = text;
    }
    void start_benchmark_game(const BenchKind kind) {
        bench_full = kind == BenchKind::full;
        bench_ab = kind == BenchKind::ab;
        launch(Tab::benchmark);
        if (!running() && bench_close) {
            std::fprintf(stderr, "%s\n", viewer::trf("benchmark: not started: %s", status.c_str()).c_str());
            quit = true;
        }
    }
    void draw_busy_popup();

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
            // The paths Track control saved (user_paths/<route>), after the route's own, as the game
            // names them: «user/<file>» (testers 2026-12-24: only PATHS was listed here).
            std::vector<formats::TrainPath> saved;
            std::error_code error;
            const auto folder_of_saved = viewer::user_data_directory() / "user_paths" / from_utf8(routes[static_cast<std::size_t>(route)]);
            if (std::filesystem::is_directory(folder_of_saved, error)) {
                for (const auto& entry : std::filesystem::directory_iterator(folder_of_saved, error)) {
                    if (entry.path().extension() != ".pat") continue;
                    std::ifstream input(entry.path(), std::ios::binary);
                    const std::string bytes((std::istreambuf_iterator<char>(input)), {});
                    auto p = formats::parse_train_path(bytes);
                    if (!p.ok()) continue;
                    p.file = "user/" + utf8(entry.path().stem());
                    saved.push_back(std::move(p));
                }
            }
            std::sort(saved.begin(), saved.end(), [](const formats::TrainPath& a, const formats::TrainPath& b) { return lower(a.file) < lower(b.file); });
            for (auto& p : saved) paths.push_back(std::move(p));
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
        if (which == Tab::benchmark && !editor) {
            // The scene's view (written beside the results), its flight
            // measured; no sound, no vertical sync, no FPS limit: the
            // frames as fast as the computer draws them (docs/benchmark.md).
            // The full one: from the flight's busiest stretch, the RTS
            // renderer first, MSAA 4x and HDR set by the game itself.
            const auto& scene = chosen_bench_scene();
            const auto view = viewer::benchmark_folder() / "scene.view";
            std::string error;
            // The A/B run: the new renderer, from the full one's start.
            const bool own_settings = !bench_full && !bench_ab;
            if (!viewer::save_debug_view(view, viewer::benchmark_view(scene, utf8(root), bench_ab || (own_settings && graphics.experimental), !own_settings),
                                         error))
                return {};
            args.insert(args.end(), {"--view", utf8(view), "--root", utf8(root), "--benchmark", scene.key, utf8(bench_file), "--no-sound",
                                     "--no-vsync", "--fps-limit", "0"});
            // The video card checked here already (or the player chose to start anyway).
            args.push_back("--benchmark-ignore-busy");
            if (bench_ab) {
                args.push_back(bench_ab_study ? "--benchmark-ab-study" : "--benchmark-ab");
                if (bench_ab_height > 0) args.insert(args.end(), {"--benchmark-ab-height", std::to_string(bench_ab_height)});
            } else if (bench_full) {
                args.push_back("--benchmark-full");
            } else {
                if (graphics.msaa != 4) args.insert(args.end(), {"--msaa", std::to_string(graphics.msaa)});
                if (graphics.experimental) args.push_back("--experimental");
                if (graphics.hdr) args.push_back("--hdr");
                if (graphics.hdr && graphics.hdr_output)
                    args.insert(args.end(), {"--hdr-output", "--hdr-paper-white", std::to_string(graphics.hdr_paper_white), "--hdr-peak",
                                             std::to_string(graphics.hdr_peak)});
            }
            if (bench_seconds > 0) args.insert(args.end(), {"--benchmark-seconds", std::to_string(bench_seconds)});
            std::string command;
            for (const auto& a : args) command += (command.empty() ? "" : " ") + quoted(a);
            return command;
        }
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
        // The new renderer as the default the player never changed: the game
        // leaves it off on graphics built into the processor.
        if (graphics.experimental) args.push_back(viewer::renderer_chosen() ? "--experimental" : "--experimental-auto");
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
        if (net_reason == "no-answer") return tr("The server does not answer, try again.");
        if (net_reason == "refused") {
            if (net_detail == "nick") return trf("The nick %s is in use on the server: choose another.", net_nick.c_str());
            if (net_detail == "full") return tr("The server takes no new players: all its places are taken, or it lets nobody new in.");
            if (net_detail == "version") return tr("The server speaks another protocol version (RTS's is 101).");
            if (net_detail == "revision") return tr("The server speaks another revision of openRTS's protocol: the game or the server needs an update.");
            if (net_detail == "rts-on-v2") return tr("The server takes openRTS's protocol 2 alone, not RTS's login.");
            if (net_detail == "console") return tr("The server lets in the dispatcher from another computer only with its dispatcher password, and it has none set.");
            if (net_detail == "password") return tr("The dispatcher password is wrong.");
            return trf("The server refused the login (code %s).", net_detail.c_str());
        }
        if (net_reason == "closed") {
            if (net_detail == "taken-over")
                return tr("Someone logged in under your nick again (another game window or another computer): the server keeps the latest login.");
            if (net_detail == "kicked") return tr("The dispatcher disconnected you from the server.");
            if (net_detail == "stops") return tr("The server was stopped.");
            if (net_detail == "timed-out") return tr("The server heard nothing from the game for too long and closed the connection.");
            if (net_detail == "flooding") return tr("The server disconnected the game: it sent too much at once.");
            return tr("The server closed the connection.");
        }
        // In the game (the scene's "server_gone"): why it ended.
        if (net_reason == "server_gone") {
            if (net_detail == "kicked") return tr("The dispatcher disconnected you from the server.");
            if (net_detail == "flooding") return tr("The server disconnected the game: it sent too much at once.");
            if (net_detail == "stops") return tr("The server was stopped.");
            if (net_detail == "taken-over")
                return tr("Someone logged in under your nick again (another game window or another computer): the server keeps the latest login.");
            return tr("The connection to the server is lost and did not come back in a minute.");
        }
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
        bench_game = which == Tab::benchmark && !editor;
        if (bench_game) bench_file = viewer::new_benchmark_file(bench_full, bench_ab);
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
        status = network_game ? net_message()
               : bench_game && bench_ab
                   ? viewer::trf("The A/B run is running: %d parts of %d s after the loading, the part without MSAA in a second start; "
                                 "about %d min in all; the game closes by itself.",
                                 static_cast<int>(viewer::ab_benchmark_plan().size()), bench_measure_seconds(),
                                 viewer::ab_benchmark_minutes(bench_measure_seconds()))
               : bench_game && bench_full
                   ? viewer::trf("The full benchmark is running: %d parts of %d s after the loading, about %d min in all; the game closes by itself.",
                                 static_cast<int>(viewer::full_benchmark_plan().size()), bench_measure_seconds(),
                                 viewer::full_benchmark_minutes(bench_measure_seconds()))
               : bench_game   ? viewer::trf("The benchmark is running: the scene loads, then the camera flies for %d s and the game closes by itself.",
                                            bench_measure_seconds())
                              : std::string(tr("The game is running. The menu comes back when it is closed."));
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
        add_built_routes();
        // The game's panel or menu may have changed them.
        fps_limit = viewer::clamp_fps_limit(remembered_int("fps_limit", 0));
        volume = std::clamp(remembered_float("volume", 0.5f), 0.0f, 1.0f);
        vsync = remembered_int("launcher_vsync", 1) != 0;
        // The game's menu "Quit the game" closes this menu too; a benchmark's
        // game never does (its end below: a plain "the run was stopped").
        if (code == static_cast<DWORD>(viewer::exit_code::quit_game) && !bench_game) quit = true;
        window_mode = viewer::parse_window_mode(remembered("window_mode").value_or("")).value_or(viewer::WindowMode::windowed);
        load_graphics();
        if (bench_game) {
            bench_game = false;
            std::error_code error;
            const bool written = fs::is_regular_file(bench_file, error);
            if (written) load_bench_results(bench_file);
            const auto end = viewer::benchmark_end(written ? bench_shown : std::nullopt, written, static_cast<unsigned long>(code), bench_close,
                                                   utf8(viewer::user_data_directory()));
            status = end.status;
            if (end.quit) quit = true;
        } else if (cancelled) {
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
    void draw_benchmark(float height);
    void draw_ab_table(const viewer::BenchmarkRun& run);
    template <typename Beside> void draw_bench_site(const Beside& beside);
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
                                      std::string(tr("Benchmark")) + "###benchmark", std::string(tr("Information")) + "###info"};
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
                    const auto label = (p.name.empty() || p.file.starts_with("user/") ? p.file : p.name) + "##" + p.file;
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
            form_row("САВПЭ");
            // Short: the column is narrow; what it does is in the hint below.
            ImGui::Checkbox(tr("timetable window##savpe_maker_on_spawn"), &savpe_maker);
            if (savpe_maker) {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TableNextColumn();
                hint(tr("Electric trains with a САВПЭ (ЭД4М, ЭД2Т and others) and openRTS's САВПЭ: its timetable maker opens once the train stands on its path."));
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
            int language = viewer::ui_language() == viewer::UiLanguage::russian ? 0 : 1;
            const char* languages[] = {"Русский", "English"};
            form_row("Язык / Language");
            if (ImGui::Combo("##language", &language, languages, 2)) {
                viewer::set_ui_language(language == 0 ? viewer::UiLanguage::russian : viewer::UiLanguage::english);
                remember("language", language == 0 ? "ru" : "en");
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
        // MVer: only told; the check is the content's own, openRTS leaves it.
        if (!mver) mver = core::registry_mver();
        if (*mver != true) warning(tr("Windows's registry has no MVer = 1 in RTS's key (or no such key at all, where RTS was never installed): some trains' DLLs then cut traction, keep the main breaker off or stop the diesel. That is their content's own check, and openRTS does not change it: start the game once from the launcher of the build those trains came with."));
#endif
        ImGui::Spacing();
        ImGui::SeparatorText(tr("Sound"));
        if (begin_form("##sound_form", label_width)) {
            form_row(tr("Sound"));
            ImGui::Checkbox("##sound", &sound);
            form_row(tr("Overall sound volume"));
            ImGui::BeginDisabled(!sound);
            viewer::slider_with_input("##volume", &volume, 0.0f, 1.0f, "%.2f", "%.2f");
            // The mixer (remembered at once; the game takes it at its start).
            for (const auto& channel : viewer::mixer_channels()) {
                form_row(tr(channel.label));
                viewer::mixer_slider(channel, nullptr, 0.0f);
            }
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
        // At most about 92 letters wide, in the middle: on a wide screen the
        // sliders ran over the whole window and the loads stood far from
        // their settings (2560 px, 2026-12-19). The panel still scrolls as a
        // whole.
        const float available = ImGui::GetContentRegionAvail().x;
        const float body_width = (std::min)(available, ImGui::GetFontSize() * 92.0f);
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (available - body_width) * 0.5f);
        ImGui::BeginChild("##graphics_body", {body_width, 0.0f}, ImGuiChildFlags_AutoResizeY);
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
                    : tr("A preset sets the costly settings together: the shadows (by rays too), the ambient occlusion, the lamp and cloud shadows, how "
                         "far the world, the grass and the relief are drawn. Anti-aliasing and the look (HDR, exposure, the lamps' strength, the sky "
                         "and the water) stay as they are."));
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
            row_note(tr("The game's API; this menu always takes the automatic one. Automatic: Vulkan, else DirectX 12, else OpenGL (on Intel's integrated graphics DirectX 12 first: several times faster there); drawing by the CPU (about a frame a second) only when none has the video card. Try DirectX 12 if the game does not start or the screen stays black; OpenGL is for old cards, the experimental renderer may not work there."));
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
            row_note(tr("openRTS's own lighting, with the shadows, the ambient occlusion and the lamps below. Off: as RTS draws. On by default; on graphics built into the processor (Intel HD/UHD, AMD Radeon Graphics) only when switched on here, since there it draws about twice as slowly as RTS's way even with the shadows off: at a low frame rate switch it off first."));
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
                disabled_note(tr("to an HDR monitor: DirectX 12 or Vulkan, HDR on in Windows"));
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
            group_row(tr("Light from what is off the screen or hidden (kept in the world)"), Load::negligible,
                      e.ray_bounce && e.ray_bounce_world ? Load::medium : Load::none);
            ImGui::Checkbox("##sky_bounce_world", &e.ray_bounce_world);
            row_note(tr("The light of what the rays meet is kept in cells of the world: a lamp, a lit platform, the sunlit ballast go on lighting what is near them when they are off the screen or behind something, and what was never seen is lit by its cell's own rays. Off: only what the last frame showed throws light."));
            group_row(tr("Reflections by rays: on the screen, then through the scene (PBR)"), Load::negligible,
                      e.ray_bounce && e.ray_reflections ? Load::high : Load::none);
            ImGui::Checkbox("##sky_reflect", &e.ray_reflections);
            row_note(tr("A glossy surface (a car's paint, a polished desk, a wet-looking floor) reflects what is round it, not the sky alone: a ray from each of its pixels goes first along the screen (what the frame shows), then through the scene where the screen has it not (off the screen, behind something). Only with the experimental shading path's PBR and the light thrown back; glass and water keep the sky's reflection."));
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
                group_row(tr("Lamps lit within"), load, load);
                viewer::slider_with_input("##light_range", &g.light_range, 0.0f, 3000.0f, g.light_range < 1.0f ? tr("as RTS") : tr("%.0f m"), "%.0f");
                row_note(tr("Only the lamps of objects this near the camera light the scene; each lamp keeps its own reach and its own Distance. 0: as RTS's MaxLightDistance."));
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
        // openRTS's sky's air (atmosphere_ui.hpp): the colours of the sky and sunsets.
        ImGui::BeginDisabled(!g.native_sky);
        viewer::draw_atmosphere_settings(g.atmosphere);
        ImGui::EndDisabled();

        ImGui::SeparatorText(tr("World"));
        if (begin_group("##world", label_width)) {
            // The game's Esc menu rows (graphics_quality.hpp), till now only
            // there and in the presets: a list of its levels, what the
            // chosen one does under it.
            const auto quality_list = [&g](const char* id, const viewer::QualityRow row) {
                int level = viewer::quality_level(g, row);
                std::vector<const char*> names;
                for (int i = 0; i < viewer::quality_level_count(row); ++i) names.push_back(tr(viewer::quality_level_name(row, i)));
                if (ImGui::Combo(id, &level, names.data(), static_cast<int>(names.size()))) viewer::set_quality_level(g, row, level);
                row_note(tr(viewer::quality_level_about(row, viewer::quality_level(g, row))));
            };
            {
                const int level = viewer::quality_level(g, viewer::QualityRow::draw_distance);
                const Load load = level <= 2 ? Load::medium : level == 3 ? Load::above_medium : Load::high;
                group_row(tr("Draw distance"), load, load);
                quality_list("##draw_distance", viewer::QualityRow::draw_distance);
            }
            {
                const int level = viewer::quality_level(g, viewer::QualityRow::grass);
                group_row(tr("Grass"), level == 0 ? Load::none : level <= 3 ? Load::negligible : Load::medium,
                          level == 0 ? Load::none : level <= 2 ? Load::medium : level <= 4 ? Load::above_medium : Load::high);
                quality_list("##grass", viewer::QualityRow::grass);
            }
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
        ImGui::EndChild();
    }
    ImGui::EndChild();
    if (g != before) viewer::save_graphics_settings(g, before);
}

namespace {
void open_page(const std::string& url);
}

// The chosen result on the benchmark's site (docs/benchmark.md, "The
// site"): what is sent, said beside the button; sent only when it is
// pressed; then its link, copied or opened, and deleted with its key.
template <typename Beside> void Launcher::State::draw_bench_site(const Beside& beside) {
    const std::string host = viewer::benchmark_site_host(bench_upload ? bench_upload->site : bench_site);
    ImGui::SeparatorText(viewer::trf("The site %s", host.c_str()).c_str());
    const bool busy = bench_job != nullptr;
    ImGui::PushTextWrapPos(0.0f);
    if (bench_upload) {
        ImGui::TextUnformatted(viewer::trf("On the site: %s", bench_upload->url.c_str()).c_str());
        ImGui::PopTextWrapPos();
        if (ImGui::Button(tr("Copy the link"))) {
            ImGui::SetClipboardText(bench_upload->url.c_str());
            bench_site_note = tr("The link is copied.");
            bench_site_failed = false;
        }
        beside(tr("Open the page"));
        if (ImGui::Button(tr("Open the page"))) open_page(bench_upload->url);
        if (!bench_upload->delete_token.empty()) {
            beside(tr("Delete from the site"));
            ImGui::BeginDisabled(busy);
            if (ImGui::Button(tr("Delete from the site"))) start_site_job(true);
            ImGui::EndDisabled();
        }
        ImGui::PushTextWrapPos(0.0f);
        if (bench_upload->delete_token.empty())
            ImGui::TextDisabled("%s", tr("Sent from another computer: deleting only there."));
    } else {
        ImGui::TextUnformatted(tr("Sent to the site: the numbers, the computer's parts (processor, video card, memory, Windows), the "
                                  "settings and the frame times' graph in fractions of a second (each one's mean, fastest and slowest "
                                  "frame; the frames themselves stay on this computer). No name unless you type a nick below; the site "
                                  "keeps no IP address. Nothing is sent until you press the button."));
        ImGui::PopTextWrapPos();
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(tr("Nick (not required):"));
        ImGui::SameLine();
        ImGui::SetNextItemWidth((std::min)(260.0f, (std::max)(120.0f, ImGui::GetContentRegionAvail().x)));
        ImGui::BeginDisabled(busy);
        ImGui::InputText("##bench_nick", bench_nick.data(), bench_nick.size());
        ImGui::EndDisabled();
        ImGui::PushTextWrapPos(0.0f);
        const auto shown_nick = viewer::benchmark_site_nick(bench_nick.data());
        ImGui::TextDisabled("%s", shown_nick.empty()
                                      ? tr("Without a nick the page shows none. Letters, digits, spaces, - and _; at most 32.")
                                      : viewer::trf("The page shows: %s (letters, digits, spaces, - and _; at most 32).", shown_nick.c_str()).c_str());
        ImGui::PopTextWrapPos();
        ImGui::BeginDisabled(busy || bench_chosen < 0);
        const auto send = viewer::trf("Send to the site %s", host.c_str());
        if (ImGui::Button(send.c_str())) start_site_job(false);
        ImGui::EndDisabled();
        ImGui::PushTextWrapPos(0.0f);
    }
    if (busy) ImGui::TextDisabled("%s", bench_job->deleting ? tr("Deleting from the site...") : tr("Sending to the site..."));
    if (!bench_site_note.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, bench_site_failed ? ImVec4{1.0f, 0.55f, 0.45f, 1.0f} : ImVec4{0.95f, 0.80f, 0.45f, 1.0f});
        ImGui::TextUnformatted(bench_site_note.c_str());
        ImGui::PopStyleColor();
    }
    ImGui::PopTextWrapPos();
}

// The A/B run's table (docs/benchmark.md): a row a part, its change from
// High; the frame's and the video card's time, each one's difference from
// the baseline; the main pass and its groups (a column each, the baseline's
// costliest first); the draws. Wider than the column: it scrolls sideways.
void Launcher::State::draw_ab_table(const viewer::BenchmarkRun& run) {
    const viewer::BenchmarkResult* base = nullptr;
    for (const auto& part : run.segments)
        if (part.segment == "high") base = &part;
    // The groups seen in any part, the baseline's costliest first.
    std::vector<std::string> groups;
    if (base)
        for (const auto* g : viewer::benchmark_main_groups(*base)) groups.push_back(g->name);
    for (const auto& part : run.segments)
        for (const auto& pass : part.passes)
            if (viewer::benchmark_pass_is_group(pass.name) && std::find(groups.begin(), groups.end(), pass.name) == groups.end())
                groups.push_back(pass.name);
    const auto frame_ms = [](const viewer::BenchmarkResult& r) { return r.frames.fps > 0.0 ? 1000.0 / r.frames.fps : 0.0; };
    const auto difference = [](const double value, const double baseline) {
        if (baseline <= 0.0 || value <= 0.0) return std::string("-");
        return viewer::trf("%+.2f (%+.0f %%)", value - baseline, 100.0 * (value - baseline) / baseline);
    };
    const auto pass_ms = [](const viewer::BenchmarkResult& r, const std::string& name) {
        for (const auto& pass : r.passes)
            if (pass.name == name) return pass.mean_ms;
        return 0.0;
    };
    ImGui::PushTextWrapPos(0.0f);
    disabled_note(tr("Each row: one change from \"High\" (the first row). The differences are from it: less is faster. The main pass "
                     "by its groups where the video card times inside a pass, ms a frame."));
    ImGui::PopTextWrapPos();
    constexpr ImGuiTableFlags flags = ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingFixedFit |
                                      ImGuiTableFlags_ScrollX | ImGuiTableFlags_ScrollY;
    const int columns = 9 + static_cast<int>(groups.size());
    // Every row shown above the sideways scroll bar: a row is the text, its
    // cell padding and the line between rows.
    const auto& style = ImGui::GetStyle();
    const float row = ImGui::GetTextLineHeight() + style.CellPadding.y * 2.0f + 1.0f;
    const float rows = row * static_cast<float>(run.segments.size() + 1) + style.ScrollbarSize + 8.0f;
    if (!ImGui::BeginTable("##bench_ab", columns, flags, {0.0f, rows})) return;
    ImGui::TableSetupScrollFreeze(1, 1);
    ImGui::TableSetupColumn(tr("What changed"));
    ImGui::TableSetupColumn("FPS");
    ImGui::TableSetupColumn(tr("Frame, ms"));
    ImGui::TableSetupColumn(tr("Frame vs High, ms"));
    ImGui::TableSetupColumn(tr("Processor, ms"));
    ImGui::TableSetupColumn(tr("Video card, ms"));
    ImGui::TableSetupColumn(tr("Video card vs High, ms"));
    ImGui::TableSetupColumn(tr("Main pass, ms"));
    for (const auto& group : groups) ImGui::TableSetupColumn(viewer::benchmark_group_shown(group).c_str());
    ImGui::TableSetupColumn(tr("Draws"));
    ImGui::TableHeadersRow();
    for (std::size_t i = 0; i < run.segments.size(); ++i) {
        const auto& part = run.segments[i];
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        const std::string label = viewer::benchmark_segment_short(part) + (part.settle_timed_out ? " *" : "") + "##ab" + std::to_string(i);
        if (ImGui::Selectable(label.c_str(), bench_part == static_cast<int>(i), ImGuiSelectableFlags_SpanAllColumns)) bench_part = static_cast<int>(i);
        ImGui::TableNextColumn();
        ImGui::Text("%.0f", part.frames.fps);
        ImGui::TableNextColumn();
        ImGui::Text("%.2f", frame_ms(part));
        ImGui::TableNextColumn();
        ImGui::TextUnformatted(base && &part != base ? difference(frame_ms(part), frame_ms(*base)).c_str() : "-");
        ImGui::TableNextColumn();
        ImGui::Text("%.2f", part.cpu_ms);
        ImGui::TableNextColumn();
        if (part.gpu_ms > 0.0)
            ImGui::Text("%.2f", part.gpu_ms);
        else
            ImGui::TextUnformatted("-");
        ImGui::TableNextColumn();
        ImGui::TextUnformatted(base && &part != base ? difference(part.gpu_ms, base->gpu_ms).c_str() : "-");
        ImGui::TableNextColumn();
        if (const auto* main = viewer::benchmark_main_pass(part))
            ImGui::Text("%.2f", main->mean_ms);
        else
            ImGui::TextUnformatted("-");
        for (const auto& group : groups) {
            ImGui::TableNextColumn();
            if (const double ms = pass_ms(part, group); ms > 0.0)
                ImGui::Text("%.2f", ms);
            else
                ImGui::TextUnformatted("-");
        }
        ImGui::TableNextColumn();
        ImGui::Text("%.0f", part.draws.draws);
    }
    ImGui::EndTable();
    if (std::any_of(run.segments.begin(), run.segments.end(), [](const auto& part) { return part.settle_timed_out; }))
        disabled_note(tr("*: measured while still loading (the wait at its start ran out)."));
}

// The benchmark (docs/benchmark.md): what it does, the scene, the results
// kept and the chosen one's message for Discord, copied with a button.
void Launcher::State::draw_benchmark(const float height) {
    if (ImGui::BeginChild("##benchmark", {0.0f, height}, panel_flags)) {
        // Wide: what it is, the scene and the results on the left, the
        // chosen result on the right; narrow: one under the other.
        const bool two_columns = ImGui::GetContentRegionAvail().x >= 1000.0f;
        if (two_columns) ImGui::BeginChild("##bench_left", {(std::min)(ImGui::GetContentRegionAvail().x * 0.45f, 560.0f), 0.0f});
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextUnformatted(tr("The benchmark shows how openRTS runs on this computer: the game opens a fixed scene, the camera flies "
                                  "over the station, and the game closes by itself. It runs with the settings of the Graphics tab, "
                                  "without sound, the vertical sync and the FPS limit."));
        ImGui::TextUnformatted(tr("Then press \"Copy for Discord\" and paste the message in our Discord: the numbers, the computer and "
                                  "the settings in one message. Or send the result to the site with its button: the game sends nothing "
                                  "without it."));
        ImGui::PopTextWrapPos();

        ImGui::SeparatorText(tr("Scene"));
        const auto scenes = viewer::benchmark_scenes();
        for (int i = 0; i < static_cast<int>(scenes.size()); ++i) {
            const auto& scene = scenes[static_cast<std::size_t>(i)];
            const bool there = has_route(scene.route);
            const std::string label = std::string(tr(scene.name)) + (there ? "" : viewer::trf(" (no route %s)", scene.route)) + "##scene" + std::to_string(i);
            if (ImGui::RadioButton(label.c_str(), bench_scene == i)) bench_scene = i;
        }
        {
            const auto& scene = chosen_bench_scene();
            // The scene's own line (benchmark.cpp's table: the flight, the time, the season).
            disabled_note(viewer::trf(scene.about, scene.route, scene.seconds, scene.speed * 3.6f).c_str());
            const std::string renderer = graphics.experimental ? tr("the new renderer") : tr("the RTS renderer");
            disabled_note(viewer::trf("Now: %s, MSAA %dx%s. The Graphics tab changes them.", renderer.c_str(), graphics.msaa, graphics.hdr ? ", HDR" : "").c_str());
        }

        // The full benchmark: its button here, what it does under it.
        ImGui::SeparatorText(tr("Full benchmark"));
        {
            const int parts = static_cast<int>(viewer::full_benchmark_plan().size());
            const int seconds = bench_seconds > 0 ? bench_seconds : viewer::full_benchmark_seconds;
            const int full_minutes = viewer::full_benchmark_minutes(seconds, static_cast<std::size_t>(parts));
            ImGui::BeginDisabled(running() || bench_checking() || !benchmark_ready());
            // Its words on two lines where one is wider than the column.
            auto label = viewer::trf("Full benchmark: the old and the new renderer, every preset (about %d min)", full_minutes);
            if (const auto colon = label.find(": ");
                colon != std::string::npos &&
                ImGui::CalcTextSize(label.c_str()).x + ImGui::GetStyle().FramePadding.x * 2.0f > ImGui::GetContentRegionAvail().x)
                label.replace(colon, 2, ":\n");
            if (ImGui::Button(label.c_str())) launch_benchmark(BenchKind::full);
            ImGui::EndDisabled();
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextDisabled("%s", viewer::trf("One start: the RTS renderer, then the new one at each preset from Low to Watt-burning, %d s each, "
                                                  "the same settings on every computer (MSAA 4x, HDR, no TAA or DLSS). Your own settings stay as they are.",
                                                  seconds)
                                          .c_str());
            ImGui::PopTextWrapPos();
        }

        // The A/B run (for the curious): where a frame's time goes.
        ImGui::SeparatorText(tr("A/B run: where the time goes"));
        {
            const int parts = static_cast<int>(viewer::ab_benchmark_plan().size());
            const int seconds = bench_seconds > 0 ? bench_seconds : viewer::ab_benchmark_seconds;
            const int ab_minutes = viewer::ab_benchmark_minutes(seconds, static_cast<std::size_t>(parts));
            ImGui::BeginDisabled(running() || bench_checking() || !benchmark_ready());
            auto label = viewer::trf("A/B run on \"High\": one change a part (about %d min)", ab_minutes);
            if (const auto colon = label.find(": ");
                colon != std::string::npos &&
                ImGui::CalcTextSize(label.c_str()).x + ImGui::GetStyle().FramePadding.x * 2.0f > ImGui::GetContentRegionAvail().x)
                label.replace(colon, 2, ":\n");
            if (ImGui::Button(label.c_str())) launch_benchmark(BenchKind::ab);
            ImGui::EndDisabled();
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextDisabled("%s", viewer::trf("For finding where the time goes, not for comparing computers: the same flight %d times, %d s each, "
                                                  "on \"High\" and with one thing changed each time (no grass, no MSAA, a simple pixel shader, "
                                                  "no texturing, no shadows, no depth pre-pass, drawn at 720p, 1080p, 1440p). The table shows "
                                                  "what each change saves. Not sent to the site.",
                                                  parts, seconds)
                                          .c_str());
            ImGui::PopTextWrapPos();
        }

        ImGui::SeparatorText(tr("Results"));
        if (bench_files.empty()) {
            disabled_note(tr("No results yet: run the benchmark with the button below."));
        } else {
            // The kept results, the newest first: a row chosen shows its
            // message and its graph. A full one's row: its parts' range.
            constexpr ImGuiTableFlags table_flags = ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_ScrollY |
                                                    ImGuiTableFlags_ScrollX | ImGuiTableFlags_SizingFixedFit;
            const float rows_height = ImGui::GetTextLineHeightWithSpacing() * static_cast<float>((std::min)(bench_files.size(), std::size_t{6}) + 1) +
                                      ImGui::GetStyle().ScrollbarSize + 6.0f;
            if (ImGui::BeginTable("##bench_results", 7, table_flags, {0.0f, rows_height})) {
                ImGui::TableSetupScrollFreeze(0, 1);
                ImGui::TableSetupColumn(tr("When"));
                ImGui::TableSetupColumn("FPS");
                ImGui::TableSetupColumn("1% low");
                ImGui::TableSetupColumn("0.1% low");
                ImGui::TableSetupColumn("P99");
                ImGui::TableSetupColumn(tr("Renderer"));
                ImGui::TableSetupColumn(tr("Graphics API"), ImGuiTableColumnFlags_WidthStretch);
                ImGui::TableHeadersRow();
                for (std::size_t i = 0; i < bench_files.size() && i < bench_rows.size(); ++i) {
                    const auto& run = bench_rows[i];
                    if (!run || run->segments.empty()) continue;
                    const auto& first = run->segments.front();
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    const bool chosen = bench_chosen == static_cast<int>(i);
                    const std::string label = (first.date.empty() ? utf8(bench_files[i].stem()) : first.date) + "##bench" + std::to_string(i);
                    if (ImGui::Selectable(label.c_str(), chosen, ImGuiSelectableFlags_SpanAllColumns) && !chosen) {
                        bench_chosen = static_cast<int>(i);
                        show_bench_result();
                    }
                    if (run->full) {
                        // The parts' lowest and highest.
                        double low = first.frames.fps, high = first.frames.fps, low1 = first.frames.low1, high1 = first.frames.low1;
                        for (const auto& part : run->segments) {
                            low = (std::min)(low, part.frames.fps), high = (std::max)(high, part.frames.fps);
                            low1 = (std::min)(low1, part.frames.low1), high1 = (std::max)(high1, part.frames.low1);
                        }
                        ImGui::TableNextColumn();
                        ImGui::Text("%.0f-%.0f", low, high);
                        ImGui::TableNextColumn();
                        ImGui::Text("%.0f-%.0f", low1, high1);
                        ImGui::TableNextColumn();
                        ImGui::TextUnformatted("-");
                        ImGui::TableNextColumn();
                        ImGui::TextUnformatted("-");
                        ImGui::TableNextColumn();
                        std::string parts = run->ab ? viewer::trf("A/B: %d parts", static_cast<int>(run->segments.size()))
                                                    : viewer::trf("full: %d parts", static_cast<int>(run->segments.size()));
                        if (run->interrupted) parts += " " + viewer::trf("(stopped, of %d)", run->planned);
                        ImGui::TextUnformatted(parts.c_str());
                    } else {
                        ImGui::TableNextColumn();
                        ImGui::Text("%.0f", first.frames.fps);
                        ImGui::TableNextColumn();
                        ImGui::Text("%.0f", first.frames.low1);
                        ImGui::TableNextColumn();
                        ImGui::Text("%.0f", first.frames.low01);
                        ImGui::TableNextColumn();
                        ImGui::TextUnformatted(viewer::trf("%.1f ms", first.frames.p99).c_str());
                        ImGui::TableNextColumn();
                        ImGui::TextUnformatted(first.renderer == "new" ? tr("new") : "RTS");
                    }
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(first.api.c_str());
                }
                ImGui::EndTable();
            }
        }
        if (two_columns) {
            ImGui::EndChild();
            ImGui::SameLine();
            ImGui::BeginChild("##bench_right", {0.0f, 0.0f});
        }
        if (bench_shown && !bench_shown->segments.empty()) {
            const auto& run = *bench_shown;
            const auto message = viewer::benchmark_discord_text(run, bench_upload ? std::string_view(bench_upload->url) : std::string_view{});
            // The buttons in a row, on the next line where one does not fit.
            const auto beside = [](const char* label) {
                const auto& style = ImGui::GetStyle();
                const float width = ImGui::CalcTextSize(label).x + style.FramePadding.x * 2.0f;
                if (ImGui::GetItemRectMax().x + style.ItemSpacing.x + width <= ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMax().x)
                    ImGui::SameLine();
            };
            // Measured out of focus too long (benchmark.hpp: focus_unfit):
            // nothing for the channel, the advice instead (testers 2026-12-21).
            const bool unfit = viewer::focus_unfit(run);
            if (unfit) {
                warning((viewer::focus_unfit_text(run) + " " + tr("Restart the measure and do not switch to other windows until it ends.")).c_str());
            }
            ImGui::BeginDisabled(unfit);
            if (ImGui::Button(tr("Copy for Discord"))) {
                ImGui::SetClipboardText(message.c_str());
                bench_note = tr("Copied: paste it in a Discord channel with Ctrl+V.");
            }
            ImGui::EndDisabled();
            beside(tr("Discord: join the server"));
            if (ImGui::Button(tr("Discord: join the server"))) open_page(discord_invite);
#ifdef _WIN32
            beside(tr("Open the results folder"));
            if (ImGui::Button(tr("Open the results folder"))) {
                std::error_code error;
                fs::create_directories(viewer::benchmark_folder(), error);
                ShellExecuteW(nullptr, L"open", viewer::benchmark_folder().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            }
            // The graph's picture beside the result (for posting), when there.
            const auto graph_file = viewer::benchmark_sibling(bench_files[static_cast<std::size_t>(bench_chosen)], "-graph.png");
            std::error_code graph_error;
            if (fs::is_regular_file(graph_file, graph_error)) {
                beside(tr("Open the graph's picture"));
                if (ImGui::Button(tr("Open the graph's picture")))
                    ShellExecuteW(nullptr, L"open", graph_file.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            }
#endif
            if (!bench_note.empty()) disabled_note(bench_note.c_str());
            // Other programs on the video card through the measure (their
            // names shown here only): the most loaded part.
            {
                const viewer::BenchmarkResult* loaded = nullptr;
                for (const auto& part : run.segments)
                    if (viewer::foreign_load_distorts(part.foreign_gpu) && (!loaded || part.foreign_gpu.mean > loaded->foreign_gpu.mean)) loaded = &part;
                if (loaded) {
                    std::string text = std::string(tr(viewer::foreign_load_note)) + " ";
                    if (run.full) text += viewer::benchmark_segment_short(*loaded) + ": ";
                    text += viewer::foreign_load_text(loaded->foreign_gpu, true);
                    warning(text.c_str());
                }
            }
            // The frames held to the monitor by the video card's settings
            // (benchmark.hpp: vsync_capped): the parts held.
            {
                std::string parts;
                const viewer::BenchmarkResult* held = nullptr;
                for (const auto& part : run.segments) {
                    if (!viewer::vsync_capped(part)) continue;
                    if (!held) held = &part;
                    if (run.full) parts += (parts.empty() ? "" : ", ") + viewer::benchmark_segment_short(part);
                }
                if (held) {
                    std::string text = std::string(tr(viewer::vsync_note)) + " " + viewer::trf("The monitor: %d Hz.", held->refresh_hz);
                    if (run.full) text += " " + viewer::trf("The parts held: %s", parts.c_str());
                    warning(text.c_str());
                }
            }
            // The window out of focus (Windows may have slowed it): the
            // ordinary one's numbers, the full one's parts.
            {
                std::string parts;
                const viewer::BenchmarkResult* behind = nullptr;
                for (const auto& part : run.segments) {
                    if (unfit || !viewer::behind_distorts(part)) continue; // unfit: said above
                    if (!behind) behind = &part;
                    if (run.full) parts += (parts.empty() ? "" : ", ") + viewer::benchmark_segment_short(part) + viewer::trf(" %.0f s", part.background_seconds);
                }
                if (behind) {
                    std::string text = std::string(tr(viewer::behind_note)) + " ";
                    text += run.full ? viewer::trf("The parts out of focus: %s", parts.c_str()) : viewer::behind_text(*behind);
                    warning(text.c_str());
                }
            }
            if (run.ab) {
                // The site compares computers: an A/B run is for this one.
                ImGui::SeparatorText(tr("The site"));
                disabled_note(tr("An A/B run is not sent to the site: it compares computers by the ordinary and the full benchmark, "
                                 "an A/B run shows where the time goes on this one."));
            } else if (run.interrupted) {
                ImGui::SeparatorText(tr("The site"));
                disabled_note(tr("A run stopped before its end is not sent to the site: its parts are not the whole run."));
            } else if (unfit) {
                ImGui::SeparatorText(tr("The site"));
                disabled_note(tr("A run measured with its window out of focus for more than a tenth of the measure is not sent to the site."));
            } else {
                draw_bench_site(beside);
            }
            bench_part = std::clamp(bench_part, 0, static_cast<int>(run.segments.size()) - 1);
            if (run.ab) {
                draw_ab_table(run);
            } else if (run.full) {
                // A row a part: the numbers and its costliest pass; a row
                // chosen shows its graph below.
                constexpr ImGuiTableFlags part_flags =
                    ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_ScrollX;
                const float rows = ImGui::GetTextLineHeightWithSpacing() * static_cast<float>(run.segments.size() + 1) + ImGui::GetStyle().ScrollbarSize + 6.0f;
                if (ImGui::BeginTable("##bench_parts", 7, part_flags, {0.0f, rows})) {
                    ImGui::TableSetupColumn(tr("What was measured"));
                    ImGui::TableSetupColumn("FPS");
                    ImGui::TableSetupColumn("1% low");
                    ImGui::TableSetupColumn(tr("Processor, ms"));
                    ImGui::TableSetupColumn(tr("Video card, ms"));
                    ImGui::TableSetupColumn(tr("Video memory"));
                    ImGui::TableSetupColumn(tr("The costliest pass"));
                    ImGui::TableHeadersRow();
                    for (std::size_t i = 0; i < run.segments.size(); ++i) {
                        const auto& part = run.segments[i];
                        ImGui::TableNextRow();
                        ImGui::TableNextColumn();
                        const std::string label = viewer::benchmark_segment_short(part) + "##part" + std::to_string(i);
                        if (ImGui::Selectable(label.c_str(), bench_part == static_cast<int>(i), ImGuiSelectableFlags_SpanAllColumns))
                            bench_part = static_cast<int>(i);
                        ImGui::TableNextColumn();
                        ImGui::Text("%.0f", part.frames.fps);
                        ImGui::TableNextColumn();
                        ImGui::Text("%.0f", part.frames.low1);
                        ImGui::TableNextColumn();
                        ImGui::Text("%.1f", part.cpu_ms);
                        ImGui::TableNextColumn();
                        if (part.gpu_ms > 0.0)
                            ImGui::Text("%.1f", part.gpu_ms);
                        else
                            ImGui::TextUnformatted("-");
                        ImGui::TableNextColumn();
                        ImGui::TextUnformatted(viewer::trf("%.1f GB", static_cast<double>(part.vram_peak_mb) / 1024.0).c_str());
                        ImGui::TableNextColumn();
                        if (const auto top = viewer::benchmark_top_passes(part, 1); part.gpu_timers && !top.empty())
                            ImGui::TextUnformatted(viewer::trf("%s, %.1f ms", tr(top.front()->name.c_str()), top.front()->mean_ms).c_str());
                        else
                            ImGui::TextUnformatted(tr("not timed"));
                    }
                    ImGui::EndTable();
                }
            }
            // The message as it goes (wrapped at its edge) and the graph,
            // each on its tab, the whole place left for it.
            if (ImGui::BeginTabBar("##bench_views")) {
                // The tab chosen from outside, before the tabs say which is open.
                const auto chosen = [&](const int which) { return bench_view_set && bench_view == which ? ImGuiTabItemFlags_SetSelected : 0; };
                const ImGuiTabItemFlags message_flags = chosen(0), graph_flags = chosen(1);
                if (ImGui::BeginTabItem(tr("The message for Discord"), nullptr, message_flags)) {
                    bench_view = 0;
                    if (ImGui::BeginChild("##bench_message", {0.0f, (std::max)(ImGui::GetContentRegionAvail().y, 140.0f)}, ImGuiChildFlags_Borders)) {
                        ImGui::PushTextWrapPos(0.0f);
                        ImGui::TextUnformatted(message.c_str());
                        ImGui::PopTextWrapPos();
                    }
                    ImGui::EndChild();
                    ImGui::EndTabItem();
                }
                if (ImGui::BeginTabItem(tr("The frame times' graph"), nullptr, graph_flags)) {
                    bench_view = 1;
                    const auto& part = run.segments[static_cast<std::size_t>(bench_part)];
                    if (run.full) {
                        ImGui::PushTextWrapPos(0.0f);
                        ImGui::TextUnformatted(viewer::trf("The graph: %s (choose a part in the table)", viewer::benchmark_segment_label(part).c_str()).c_str());
                        ImGui::PopTextWrapPos();
                    }
                    bench_graphs.resize(run.segments.size());
                    const auto size = ImGui::GetContentRegionAvail();
                    viewer::draw_benchmark_graph(part, size.x, (std::max)(size.y, 160.0f), bench_graphs[static_cast<std::size_t>(bench_part)]);
                    ImGui::EndTabItem();
                }
                bench_view_set = false;
                ImGui::EndTabBar();
            }
        }
        if (two_columns) ImGui::EndChild();
    }
    ImGui::EndChild();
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
    if (tab == Tab::benchmark) {
        const auto& scene = chosen_bench_scene();
        ImGui::TextUnformatted(tr(scene.name));
        if (!vfs) {
            disabled_note(tr("Give the RTS folder in Settings."));
        } else if (!has_route(scene.route)) {
            disabled_note(viewer::trf("The route %s is not in the RTS folder.", scene.route).c_str());
        } else {
            disabled_note(viewer::trf("%d s of flight after the loading, with the settings of the Graphics tab", scene.seconds).c_str());
        }
    } else if (tab == Tab::network) {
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
        ImGui::BeginDisabled(busy || bench_checking() || !ready_for(tab));
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4{0.16f, 0.52f, 0.30f, 1.0f});
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4{0.20f, 0.62f, 0.36f, 1.0f});
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4{0.14f, 0.45f, 0.26f, 1.0f});
        const char* label = busy ? tr("The game is running") : tab == Tab::network ? tr("Connect") : tab == Tab::benchmark ? tr("Run the benchmark") : tr("Start");
        if (ImGui::Button(label, {button_width, button_height})) {
            if (tab == Tab::benchmark)
                launch_benchmark(BenchKind::normal);
            else
                launch(tab);
        }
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
    // https://, or a page on this computer (the benchmark's site run for tests).
    if (url.rfind("https://", 0) != 0 && url.rfind("http://127.0.0.1", 0) != 0 && url.rfind("http://localhost", 0) != 0) return;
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

// Other programs on the video card before a benchmark (gpu_busy.hpp):
// which, how much; started anyway, or not.
void Launcher::State::draw_busy_popup() {
    if (bench_busy_ask && !ImGui::IsPopupOpen("##gpu_busy")) ImGui::OpenPopup("##gpu_busy");
    const auto& io = ImGui::GetIO();
    ImGui::SetNextWindowPos({io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f}, ImGuiCond_Always, {0.5f, 0.5f});
    ImGui::SetNextWindowSize({(std::min)(640.0f, io.DisplaySize.x - 40.0f), 0.0f});
    if (!ImGui::BeginPopupModal("##gpu_busy", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove))
        return;
    if (!bench_busy_ask) {
        ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
        return;
    }
    if (auto* large = viewer::large_font()) ImGui::PushFont(large);
    ImGui::TextWrapped("%s", tr("The video card is busy"));
    if (viewer::large_font()) ImGui::PopFont();
    ImGui::Spacing();
    ImGui::TextWrapped("%s", viewer::gpu_busy_text(bench_busy_ask->second).c_str());
    ImGui::Spacing();
    hint(tr("The benchmark would share the video card with them: its numbers would be lower than this computer gives, and they would change "
            "from run to run. Started anyway, the result says how much the other programs took."));
    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();
    const float button_height = ImGui::GetFrameHeight() * 1.3f;
    if (ImGui::Button(tr("Start anyway"), {0.0f, button_height})) {
        const BenchKind kind = bench_busy_ask->first;
        bench_busy_ask.reset();
        status.clear();
        ImGui::CloseCurrentPopup();
        start_benchmark_game(kind);
    }
    ImGui::SameLine();
    if (ImGui::Button(tr("Do not start"), {0.0f, button_height})) {
        bench_busy_ask.reset();
        status = tr("The benchmark was not started: close the programs that use the video card, then press its button again.");
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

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
            open_page("https://github.openrts.dev/releases/tag/" + newest->tag);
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
    state_->load_bench_results();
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
    // An upload or a delete still running: its answer waited for (at most
    // WinHTTP's timeouts).
    if (state_->bench_job && state_->bench_job->thread.joinable()) state_->bench_job->thread.join();
    if (state_->bench_busy_job && state_->bench_busy_job->thread.joinable()) state_->bench_busy_job->thread.join();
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

bool Launcher::wants_close() const { return state_->restart || state_->quit; }

bool Launcher::restarting() const { return state_->restart; }

void Launcher::discord_join(const std::string& secret) { state_->join_from_discord(secret); }

std::optional<viewer::ScenePresence> Launcher::presence() const {
    if (state_->running()) return std::nullopt;
    return viewer::ScenePresence{.details = tr("In the menu")};
}

void Launcher::update(renderer::ModelRenderer&, viewer::ViewerCamera&, const viewer::SceneClock&, const viewer::SceneInput&) {
    state_->poll();
    state_->poll_update();
    state_->start_benchmark_now();
    state_->poll_busy_check();
    state_->poll_site();
}

void Launcher::run_benchmark(const std::string_view kind, const int seconds, const bool close_after) {
    state_->tab = Tab::benchmark;
    state_->select_tab = true;
    state_->bench_seconds = (std::max)(seconds, 0);
    state_->bench_start = kind == "full" ? BenchKind::full : kind == "ab" || kind == "ab-study" ? BenchKind::ab : BenchKind::normal;
    state_->bench_ab_study = kind == "ab-study";
    state_->bench_close = close_after;
}

void Launcher::set_benchmark_seconds(const int seconds) { state_->bench_seconds = (std::max)(seconds, 0); }

void Launcher::set_benchmark_scene(const std::string_view key) {
    const auto scenes = viewer::benchmark_scenes();
    for (std::size_t i = 0; i < scenes.size(); ++i)
        if (key == scenes[i].key) {
            state_->bench_scene = static_cast<int>(i);
            return;
        }
    std::fprintf(stderr, "%s%c", viewer::trf("unknown benchmark scene: %s", std::string(key).c_str()).c_str(), 10);
}

void Launcher::set_benchmark_ignore_busy(const bool on) { state_->bench_ignore_busy = on; }

void Launcher::set_benchmark_ab_height(const int lines) { state_->bench_ab_height = std::clamp(lines, 0, 4320); }

bool Launcher::benchmark_refused_busy() const { return state_->bench_refused_busy; }

void Launcher::set_benchmark_site(const std::string_view address) { state_->bench_site = viewer::benchmark_site_address(address); }

void Launcher::set_benchmark_nick(const std::string_view nick) {
    state_->bench_nick.fill('\0');
    const auto n = (std::min)(nick.size(), state_->bench_nick.size() - 1);
    std::copy_n(nick.data(), n, state_->bench_nick.data());
}

void Launcher::benchmark_site_at_start(const bool upload, const bool remove) {
    state_->tab = Tab::benchmark;
    state_->select_tab = true;
    state_->bench_site_upload_now = upload;
    state_->bench_site_delete_now = remove && !upload;
    state_->bench_site_close = upload || remove;
}

void Launcher::show_benchmark_view(const std::string_view which) {
    state_->bench_view = which == "graph" ? 1 : 0;
    state_->bench_view_set = true;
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
    const bool game_tab = s.tab == Tab::single || s.tab == Tab::network || s.tab == Tab::benchmark;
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
    case Tab::benchmark: s.draw_benchmark(middle); break;
    case Tab::info: s.draw_info(middle); break;
    }
    ImGui::EndDisabled();

    s.draw_update_popup();
    s.draw_whats_new_popup();
    s.draw_busy_popup();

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
