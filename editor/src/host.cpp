#include <openrts/editor/host.hpp>

#include "assets_window.hpp"
#include "project_work.hpp"

#include <openrts/core/json5.hpp>
#include <openrts/mcp/http_server.hpp>
#include <openrts/ui/game_view.hpp>
#include <openrts/ui/text.hpp>

#include <imgui_internal.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fstream>
#include <iostream>
#include <mutex>
#include <random>
#include <sstream>

namespace openrts::editor {

namespace json5 = core::json5;
using ui::tr;
using ui::trf;

namespace {

constexpr const char* edit_window = "###editor_edit";
constexpr const char* play_window = "###editor_play";
constexpr const char* assets_window = "###editor_assets";
constexpr const char* mcp_window = "###editor_mcp";
constexpr std::uint16_t default_mcp_port = 47615;

constexpr PreviewMode modes[] = {
    {0, "final", "The picture"},
    {10, "lighting", "Lighting only (grey)"},
    {1, "base_colour", "Base colour"},
    {2, "roughness", "Roughness"},
    {3, "metallic", "Metallic"},
    {4, "normals", "Normals"},
    {5, "occlusion", "Occlusion (the map's and GTAO's)"},
    {6, "emission", "Emission"},
    {7, "ray_sun", "Rays: the sun's shadows"},
    {8, "ray_lamps", "Rays: the lamps' shadows"},
    {9, "ray_owner", "Rays: whose pixel"},
};

// The tools: their labels (English, for tr()), their names for MCP, their keys.
constexpr const char* tool_names[] = {"Selection", "Moving", "Turning", "Scaling", "Ground", "Track laying", "Track objects"};
constexpr const char* tool_ids[] = {"select", "move", "rotate", "scale", "terrain", "track", "track_objects"};
constexpr const char* tool_keys[] = {"Q", "W", "E", "R", "T", "Y", "U"};

[[nodiscard]] std::string random_token() {
    std::random_device device;
    std::string token;
    static constexpr char hex[] = "0123456789abcdef";
    for (int i = 0; i < 32; ++i) token += hex[device() % 16];
    return token;
}

enum class Icon { play, pause, stop };

// A button with an icon drawn in its left part and its label beside it.
bool icon_button(const char* label, const Icon icon, const bool lit = false, const bool enabled = true) {
    const float side = ImGui::GetFontSize();
    ImGui::BeginDisabled(!enabled);
    if (lit) ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
    const std::string text = std::string("     ") + label;
    const bool pressed = ImGui::Button(text.c_str());
    if (lit) ImGui::PopStyleColor();
    const ImVec2 min = ImGui::GetItemRectMin();
    const ImVec2 max = ImGui::GetItemRectMax();
    auto* list = ImGui::GetWindowDrawList();
    const ImU32 colour = ImGui::GetColorU32(enabled ? ImGuiCol_Text : ImGuiCol_TextDisabled);
    const float x = min.x + ImGui::GetStyle().FramePadding.x + 1.0f;
    const float cy = (min.y + max.y) * 0.5f;
    const float h = side * 0.38f;
    switch (icon) {
    case Icon::play: list->AddTriangleFilled({x, cy - h}, {x, cy + h}, {x + h * 1.7f, cy}, colour); break;
    case Icon::pause:
        list->AddRectFilled({x, cy - h}, {x + h * 0.55f, cy + h}, colour);
        list->AddRectFilled({x + h * 1.05f, cy - h}, {x + h * 1.6f, cy + h}, colour);
        break;
    case Icon::stop: list->AddRectFilled({x, cy - h}, {x + h * 1.6f, cy + h}, colour); break;
    }
    ImGui::EndDisabled();
    return pressed && enabled;
}

// A toggle drawn as a button, lit when on.
bool toggle_button(const char* label, const bool on, const bool enabled = true) {
    ImGui::BeginDisabled(!enabled);
    if (on) ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
    const bool pressed = ImGui::Button(label);
    if (on) ImGui::PopStyleColor();
    ImGui::EndDisabled();
    return pressed && enabled;
}

[[nodiscard]] json5::Value number(const double value) {
    return mcp::number_value(value);
}

[[nodiscard]] double number_of(const json5::Value* value, const double otherwise) {
    return value && value->is_number() ? value->number : otherwise;
}

[[nodiscard]] bool bool_of(const json5::Value* value, const bool otherwise) {
    return value && value->is_boolean() ? value->boolean : otherwise;
}

} // namespace

std::span<const PreviewMode> preview_modes() {
    return modes;
}

std::optional<Ndc> to_ndc(const float left, const float top, const float width, const float height, const double x, const double y) {
    if (width <= 0.0f || height <= 0.0f) return std::nullopt;
    if (x < left || y < top || x >= left + width || y >= top + height) return std::nullopt;
    return Ndc{static_cast<float>((x - left) / width * 2.0 - 1.0), static_cast<float>(1.0 - (y - top) / height * 2.0)};
}

std::pair<std::uint32_t, std::uint32_t> SteadySize::update(const std::uint32_t width, const std::uint32_t height, const bool settled,
                                                          const int frames_needed) {
    if (width != seen_width_ || height != seen_height_) {
        seen_width_ = width;
        seen_height_ = height;
        same_frames_ = 0;
    } else {
        ++same_frames_;
    }
    if (used_width_ == 0 || used_height_ == 0 || settled || same_frames_ >= frames_needed) {
        used_width_ = width;
        used_height_ = height;
    }
    return {used_width_, used_height_};
}

struct Host::Impl {
    Options options;
    std::string layout_text; // ImGui's ini file name (UTF-8)
    Tab tab = Tab::edit;
    std::optional<Tab> wanted_tab;
    bool wanted_map = false; // the Map tab (the viewer's window "###editor_map") to the front
    Tool tool = Tool::select;
    ShowFlags show;
    Snapping snap;
    float camera_speed = 1.0f;
    int material_view = 0;
    bool maximized = false;
    bool reset_layout = false;
    ImVec2 game_pos{}, game_size{};
    SteadySize steady;
    std::uint32_t target_width = 0, target_height = 0;
    bool game_hovered = false;
    bool game_focused = false;
    Commands commands;
    FrameState frame;
    ImGuiID dock_id = 0;
    ImGuiID dock_class = 0;
    // Windows shown.
    bool assets_open = true;
    bool mcp_open = false;
    bool help_open = false;
    AssetsBrowser assets;
    ProjectWork project;
    // File > New / Open project.
    bool new_open = false, open_open = false;
    char new_name[128]{}, new_id[64]{}, new_folder[512]{}, open_folder[512]{};
    std::string project_error;

    // MCP.
    struct McpSettings {
        bool enabled = false;
        std::uint16_t port = default_mcp_port;
        std::string token;
        bool read_only = false;
    } mcp;
    McpSettings mcp_saved; // as the file had it, kept when this run's were given (Options::mcp_port)
    std::unique_ptr<mcp::Endpoint> endpoint;
    mcp::HttpServer server;
    std::string mcp_error;
    bool show_token = false;
    int port_text = default_mcp_port;
    std::mutex jobs_mutex;
    std::deque<std::function<void()>> jobs;
    Bridge bridge;

    void load_settings() {
        std::ifstream in(options.settings_file, std::ios::binary);
        if (in) {
            std::stringstream text;
            text << in.rdbuf();
            const auto parsed = json5::parse(text.str());
            if (parsed.ok() && parsed.value->is_object()) {
                const auto& v = *parsed.value;
                camera_speed = std::clamp(static_cast<float>(number_of(v.find("camera_speed"), 1.0)), 0.05f, 50.0f);
                tool = static_cast<Tool>(std::clamp(static_cast<int>(number_of(v.find("tool"), 0)), 0, 3));
                if (const auto* s = v.find("show"); s && s->is_object()) {
                    show.grid = bool_of(s->find("grid"), show.grid);
                    show.tile_borders = bool_of(s->find("tile_borders"), show.tile_borders);
                    show.selection = bool_of(s->find("selection"), show.selection);
                }
                if (const auto* s = v.find("snap"); s && s->is_object()) {
                    snap.on = bool_of(s->find("on"), snap.on);
                    snap.move = static_cast<float>(number_of(s->find("move"), snap.move));
                    snap.rotate = static_cast<float>(number_of(s->find("rotate"), snap.rotate));
                    snap.scale = static_cast<float>(number_of(s->find("scale"), snap.scale));
                    snap.space = static_cast<Space>(std::clamp(static_cast<int>(number_of(s->find("space"), 1)), 0, 1));
                    snap.pivot = static_cast<PivotMode>(std::clamp(static_cast<int>(number_of(s->find("pivot"), 0)), 0, 1));
                    snap.surface = static_cast<SurfaceSnap>(std::clamp(static_cast<int>(number_of(s->find("surface"), 0)), 0, 3));
                }
                if (const auto* m = v.find("mcp"); m && m->is_object()) {
                    mcp.enabled = bool_of(m->find("enabled"), false);
                    mcp.port = static_cast<std::uint16_t>(std::clamp(static_cast<int>(number_of(m->find("port"), default_mcp_port)), 1024, 65535));
                    if (const auto* t = m->find("token"); t && t->is_string()) mcp.token = t->string;
                    mcp.read_only = bool_of(m->find("read_only"), false);
                }
                assets_open = bool_of(v.find("assets_open"), assets_open);
                if (const auto* r = v.find("recent_projects"); r && r->is_array())
                    for (const auto& item : r->items)
                        if (item.is_string()) project.recent.push_back(item.string);
                mcp_open = bool_of(v.find("mcp_open"), mcp_open);
            }
        }
        if (mcp.token.size() < 16) mcp.token = random_token();
        mcp_saved = mcp;
        if (options.mcp_port != 0) {
            mcp.enabled = true;
            mcp.port = options.mcp_port;
            if (!options.mcp_token.empty()) mcp.token = options.mcp_token;
        }
        port_text = mcp.port;
    }

    void save_settings() const {
        std::ofstream out(options.settings_file, std::ios::binary);
        if (!out) return;
        const McpSettings& mcp = options.mcp_port != 0 ? mcp_saved : this->mcp;
        out << "// The map editor's settings (openRTS, docs/editor.md). The MCP token is a password: keep it to yourself.\n"
            << "{\n"
            << "  camera_speed: " << json5::number(camera_speed, true) << ",\n"
            << "  tool: " << static_cast<int>(tool) << ",\n"
            << "  show: {grid: " << (show.grid ? "true" : "false") << ", tile_borders: " << (show.tile_borders ? "true" : "false")
            << ", selection: " << (show.selection ? "true" : "false") << "},\n"
            << "  snap: {on: " << (snap.on ? "true" : "false") << ", move: " << json5::number(snap.move, true)
            << ", rotate: " << json5::number(snap.rotate, true) << ", scale: " << json5::number(snap.scale, true)
            << ", space: " << static_cast<int>(snap.space) << ", pivot: " << static_cast<int>(snap.pivot)
            << ", surface: " << static_cast<int>(snap.surface) << "},\n"
            << "  mcp: {enabled: " << (mcp.enabled ? "true" : "false") << ", port: " << mcp.port << ", token: " << json5::quote(mcp.token)
            << ", read_only: " << (mcp.read_only ? "true" : "false") << "},\n"
            << "  assets_open: " << (assets_open ? "true" : "false") << ",\n"
            << "  mcp_open: " << (mcp_open ? "true" : "false") << ",\n"
            << "  recent_projects: [" << [&] {
                   std::string list;
                   for (std::size_t i = 0; i < project.recent.size(); ++i) list += (i ? ", " : "") + json5::quote(project.recent[i]);
                   return list;
               }() << "],\n"
            << "}\n";
    }

    // MCP

    void post(std::function<void()> job) {
        const std::lock_guard lock(jobs_mutex);
        jobs.push_back(std::move(job));
    }

    void make_endpoint() {
        mcp::ServerInfo info{
            .version = options.version,
            .instructions =
                "openRTS map editor (a train simulator's map editor running inside the game). Tools show the editor's and the game's "
                "state, the log, a snapshot of the game's view, move the Edit camera (route coordinates: tile_x, tile_z, metres in "
                "the 2048 m tile, MSTS axes, y up), switch preview modes, and play, pause or stop the game session. Object, terrain "
                "and track editing tools come with the editor's later stages.",
        };
        endpoint = std::make_unique<mcp::Endpoint>(info, mcp.token, mcp.port);
        endpoint->set_post([this](std::function<void()> job) { post(std::move(job)); });
        endpoint->set_read_only(mcp.read_only);
        using mcp::enum_schema;
        using mcp::object_schema;
        using mcp::typed_schema;

        endpoint->add_tool({
            .name = "editor_state",
            .title = "Editor state",
            .description = "The editor's state: the active tab (edit or play), the tool, the preview mode, whether a play session runs or is "
                           "paused, and the game's state (route, camera place in route coordinates, the inspector's selection, FPS).",
            .input_schema = object_schema({}),
            .call = [this](const json5::Value&, const mcp::Reply& reply) { reply(mcp::text_result(state_json())); },
        });
        endpoint->add_tool({
            .name = "log_tail",
            .title = "Game log",
            .description = "The last lines of the game's log (what its console shows), oldest first.",
            .input_schema = object_schema({{"lines", typed_schema("integer", "How many lines (1..500, default 50).")},
                                           {"level", enum_schema({"all", "warnings", "errors"}, "Which lines: all (default), warnings and errors, errors.")},
                                           {"filter", typed_schema("string", "Only lines containing this text (case-insensitive).")}}),
            .call =
                [this](const json5::Value& args, const mcp::Reply& reply) {
                    if (!bridge.log_tail) return reply(mcp::text_result("no log here", true));
                    const int lines = std::clamp(static_cast<int>(number_of(args.find("lines"), 50)), 1, 500);
                    const auto* level = args.find("level");
                    const int which = level && level->is_string() ? (level->string == "errors" ? 2 : level->string == "warnings" ? 1 : 0) : 0;
                    const auto* filter = args.find("filter");
                    reply(mcp::text_result(bridge.log_tail(lines, which, filter && filter->is_string() ? filter->string : std::string{})));
                },
        });
        endpoint->add_tool({
            .name = "snapshot",
            .title = "Snapshot of the view",
            .description = "A PNG of the game's view as the active tab (Edit or Play) shows it, taken from the next frame drawn, "
                           "without the editor's windows.",
            .input_schema = object_schema({}),
            .call =
                [this](const json5::Value&, const mcp::Reply& reply) {
                    if (!bridge.snapshot) return reply(mcp::text_result("no picture here", true));
                    bridge.snapshot(reply);
                },
        });
        endpoint->add_tool({
            .name = "set_camera",
            .title = "Move the Edit camera",
            .description = "Puts the Edit tab's camera at a route place (and switches to the Edit tab). tile_x and tile_z name the "
                           "2048 m tile; x, y, z are metres in it (MSTS axes: x east, y up, z north). yaw and pitch in degrees "
                           "(yaw 0 looks north, 90 east; pitch positive looks down).",
            .input_schema = object_schema({{"tile_x", typed_schema("integer", "The tile's X.")},
                                           {"tile_z", typed_schema("integer", "The tile's Z.")},
                                           {"x", typed_schema("number", "Metres east in the tile (-1024..1024).")},
                                           {"y", typed_schema("number", "Height, metres.")},
                                           {"z", typed_schema("number", "Metres north in the tile (-1024..1024).")},
                                           {"yaw", typed_schema("number", "Degrees, 0 north, 90 east.")},
                                           {"pitch", typed_schema("number", "Degrees, positive looks down.")}},
                                          {"tile_x", "tile_z", "x", "y", "z"}),
            .changes = true,
            .call =
                [this](const json5::Value& args, const mcp::Reply& reply) {
                    if (!bridge.set_camera) return reply(mcp::text_result("no camera here", true));
                    wanted_tab = Tab::edit;
                    const auto error = bridge.set_camera(args);
                    reply(error.empty() ? mcp::text_result("the Edit camera moved") : mcp::text_result(error, true));
                },
        });
        {
            std::vector<std::string> keys;
            for (const auto& m : modes) keys.emplace_back(m.key);
            endpoint->add_tool({
                .name = "set_preview",
                .title = "Preview mode",
                .description = "The Edit tab's preview mode: the final picture, lighting only, or a part of the materials (base colour, "
                               "roughness, metallic, normals, occlusion, emission) or the ray-traced shadows' masks. The material views "
                               "work in the experimental renderer with the HDR frame.",
                .input_schema = object_schema({{"mode", enum_schema(keys, "The mode.")}}, {"mode"}),
                .changes = true,
                .call =
                    [this](const json5::Value& args, const mcp::Reply& reply) {
                        const auto* mode = args.find("mode");
                        for (const auto& m : modes) {
                            if (mode && mode->is_string() && mode->string == m.key) {
                                material_view = m.material_view;
                                wanted_tab = Tab::edit;
                                // Said when the frame cannot show it (no new renderer: OpenGL); in
                                // the old one the view turns the new one on.
                                if (m.material_view != 0 && !frame.preview_note.empty())
                                    return reply(mcp::text_result(std::string("preview: ") + m.key
                                                                  + " (not shown: the new renderer is needed, and it does not "
                                                                    "run on OpenGL)"));
                                return reply(mcp::text_result(std::string("preview: ") + m.key));
                            }
                        }
                        reply(mcp::text_result("unknown mode", true));
                    },
            });
        }
        endpoint->add_tool({
            .name = "play_control",
            .title = "Play, pause, stop",
            .description = "play: starts the play session (the trains, the clock, the scenario) from where it was saved at the last "
                           "play and shows the Play tab; pause: pauses or resumes it; stop: ends it, puts the trains and the clock back "
                           "as they were at play, shows the Edit tab.",
            .input_schema = object_schema({{"action", enum_schema({"play", "pause", "stop"}, "What to do.")}}, {"action"}),
            .changes = true,
            .call =
                [this](const json5::Value& args, const mcp::Reply& reply) {
                    const auto* action = args.find("action");
                    const std::string what = action && action->is_string() ? action->string : std::string{};
                    // Not while the route loads: Play would be dropped.
                    if (frame.loading && what != "stop")
                        return reply(mcp::text_result("the route is still loading: try again once editor_state says loaded", true));
                    if (what == "play") commands.play = true;
                    else if (what == "pause") commands.pause = true;
                    else if (what == "stop") commands.stop = true;
                    else return reply(mcp::text_result("unknown action", true));
                    reply(mcp::text_result("asked: " + what + " (done with the next frame)"));
                },
        });
        endpoint->add_tool({
            .name = "switch_tab",
            .title = "Switch tab",
            .description = "Shows the Edit tab (the editor's camera, the world paused), the Play tab (the game's camera) or the "
                           "Map tab (the route's track map, a view only; a double click there moves the Edit camera).",
            .input_schema = object_schema({{"tab", enum_schema({"edit", "play", "map"}, "Which tab.")}}, {"tab"}),
            .changes = true,
            .call =
                [this](const json5::Value& args, const mcp::Reply& reply) {
                    const auto* which = args.find("tab");
                    if (!which || !which->is_string() || (which->string != "edit" && which->string != "play" && which->string != "map"))
                        return reply(mcp::text_result("tab: edit, play or map", true));
                    if (which->string == "map") wanted_map = true;
                    else wanted_tab = which->string == "play" ? Tab::play : Tab::edit;
                    reply(mcp::text_result("tab: " + which->string));
                },
        });
        endpoint->add_tool({
            .name = "select",
            .title = "Choose an object",
            .description = "Chooses what a click of the Select tool at x, y in the Edit picture meets (0..1 from its top left; "
                           "switches to the Edit tab), or nothing without x and y. The next frame's editor_state says what is chosen.",
            .input_schema = object_schema({{"x", typed_schema("number", "0 the picture's left edge, 1 its right.")},
                                           {"y", typed_schema("number", "0 its top edge, 1 its bottom.")}}),
            .changes = true,
            .call =
                [this](const json5::Value& args, const mcp::Reply& reply) {
                    if (!bridge.select) return reply(mcp::text_result("nothing to choose here", true));
                    const auto* x = args.find("x");
                    const auto* y = args.find("y");
                    const bool none = !x && !y;
                    if (!none && (!x || !y || !x->is_number() || !y->is_number() || x->number < 0.0 || x->number > 1.0
                                  || y->number < 0.0 || y->number > 1.0))
                        return reply(mcp::text_result("x and y: numbers 0..1, both or neither", true));
                    wanted_tab = Tab::edit;
                    const auto error = bridge.select(none ? 0.0 : x->number, none ? 0.0 : y->number, none);
                    reply(error.empty() ? mcp::text_result(none ? "nothing chosen" : "clicked: editor_state says what is chosen")
                                        : mcp::text_result(error, true));
                },
        });
        endpoint->add_tool({
            .name = "set_tool",
            .title = "Choose the Edit tool",
            .description = "The Edit tab's tool: select, move or rotate (move and rotate work the chosen lamp's gizmo until objects "
                           "move, stage 3), scale.",
            .input_schema = object_schema({{"tool", enum_schema({"select", "move", "rotate", "scale"}, "The tool.")}}, {"tool"}),
            .changes = true,
            .call =
                [this](const json5::Value& args, const mcp::Reply& reply) {
                    const auto* which = args.find("tool");
                    if (which && which->is_string())
                        for (int i = 0; i < 4; ++i)
                            if (which->string == tool_ids[i]) {
                                tool = static_cast<Tool>(i);
                                return reply(mcp::text_result("tool: " + which->string));
                            }
                    reply(mcp::text_result("tool: select, move, rotate or scale", true));
                },
        });
        endpoint->add_resource({
            .uri = "openrts://editor/state",
            .name = "Editor state",
            .description = "The editor's and the game's state (as the editor_state tool).",
            .mime_type = "application/json",
            .read = [this] { return state_json(); },
        });
        endpoint->add_resource({
            .uri = "openrts://editor/log",
            .name = "Game log",
            .description = "The last 200 lines of the game's log.",
            .mime_type = "text/plain",
            .read = [this] { return bridge.log_tail ? bridge.log_tail(200, 0, {}) : std::string{}; },
        });
    }

    void apply_mcp() {
        server.stop();
        endpoint.reset();
        mcp_error.clear();
        if (!mcp.enabled) return;
        make_endpoint();
        std::string error;
        if (!server.start(mcp.port, [this](const mcp::HttpRequest& r) { return endpoint->handle(r); }, error)) {
            mcp_error = error;
            std::cout << trf("MCP: the server did not start: %s", error.c_str()) << std::endl;
            return;
        }
        endpoint->set_port(server.port());
        std::cout << trf("MCP: the editor's server waits on http://127.0.0.1:%u/mcp", static_cast<unsigned>(server.port())) << std::endl;
    }

    [[nodiscard]] std::string state_json() const {
        auto state = mcp::object_value({
            {"tab", mcp::string_value(tab == Tab::edit ? "edit" : "play")},
            {"tool", mcp::string_value(tool_ids[static_cast<int>(tool)])},
            {"preview", mcp::string_value([&] {
                 for (const auto& m : modes)
                     if (m.material_view == material_view) return std::string(m.key);
                 return std::string("final");
             }())},
            {"session", mcp::boolean_value(frame.session)},
            {"paused", mcp::boolean_value(frame.paused)},
            {"loading", mcp::boolean_value(frame.loading)},
            {"maximized", mcp::boolean_value(maximized)},
            {"view_size", mcp::array_value({number(target_width), number(target_height)})},
            {"camera_speed", number(camera_speed)},
        });
        if (bridge.state) {
            const auto game = json5::parse(bridge.state());
            if (game.ok()) mcp::set_member(state, "game", *game.value);
        }
        return json5::write(state, {.strict = true});
    }

    // The windows' default places (stage 1.1): the tree on the left, the
    // inspector and the settings on the right, the log and the assets
    // below, Edit and Play in the middle.
    void build_layout(const ImGuiViewport* viewport) {
        ImGui::DockBuilderRemoveNode(dock_id);
        ImGui::DockBuilderAddNode(dock_id, ImGuiDockNodeFlags_DockSpace);
        ImGui::DockBuilderSetNodeSize(dock_id, viewport->WorkSize);
        ImGuiID centre = dock_id;
        const ImGuiID left = ImGui::DockBuilderSplitNode(centre, ImGuiDir_Left, 0.19f, nullptr, &centre);
        const ImGuiID right = ImGui::DockBuilderSplitNode(centre, ImGuiDir_Right, 0.27f, nullptr, &centre);
        const ImGuiID bottom = ImGui::DockBuilderSplitNode(centre, ImGuiDir_Down, 0.27f, nullptr, &centre);
        ImGui::DockBuilderDockWindow(edit_window, centre);
        ImGui::DockBuilderDockWindow(play_window, centre);
        ImGui::DockBuilderDockWindow("###editor_map", centre); // the viewer's track map (track_control.cpp)
        ImGui::DockBuilderDockWindow("###inspector_tree", left);
        ImGui::DockBuilderDockWindow("###inspector_properties", right);
        ImGui::DockBuilderDockWindow("###viewer", right);
        ImGui::DockBuilderDockWindow("###console", bottom);
        ImGui::DockBuilderDockWindow(assets_window, bottom);
        ImGui::DockBuilderDockWindow(mcp_window, bottom);
        ImGui::DockBuilderFinish(dock_id);
        wanted_tab = Tab::edit;
    }

    void menu_bar() {
        if (!ImGui::BeginMainMenuBar()) return;
        if (ImGui::BeginMenu(tr("File"))) {
            if (ImGui::MenuItem(tr("New project..."))) new_open = true;
            if (ImGui::MenuItem(tr("Open project..."))) open_open = true;
            if (ImGui::BeginMenu(tr("Recent projects"), !project.recent.empty())) {
                std::optional<std::string> chosen;
                for (const auto& r : project.recent)
                    if (ImGui::MenuItem(r.c_str())) chosen = r;
                ImGui::EndMenu();
                if (chosen) open_project(*chosen);
            }
            if (ImGui::MenuItem(tr("Close the project"), nullptr, false, project.project().has_value())) project.close();
            ImGui::MenuItem(tr("Convert an RTS route (stage 2)"), nullptr, false, false);
            ImGui::Separator();
            if (ImGui::MenuItem(tr("Save the windows' layout"))) ImGui::SaveIniSettingsToDisk(layout_text.c_str());
            ImGui::Separator();
            if (ImGui::MenuItem(tr("Quit"))) commands.quit = true;
            ImGui::EndMenu();
        }
        if (ImGui::BeginMenu(tr("Edit"))) {
            ImGui::MenuItem(tr("Undo (stage 3)"), "Ctrl+Z", false, false);
            ImGui::MenuItem(tr("Redo (stage 3)"), "Ctrl+Y", false, false);
            ImGui::Separator();
            if (ImGui::MenuItem(tr("Choose nothing"), "Esc", false, tab == Tab::edit && !frame.selection.empty())) commands.deselect = true;
            ImGui::EndMenu();
        }
        if (ImGui::BeginMenu(tr("View"))) {
            if (ImGui::MenuItem(tr("Edit tab"), nullptr, tab == Tab::edit)) wanted_tab = Tab::edit;
            if (ImGui::MenuItem(tr("Play tab"), nullptr, tab == Tab::play)) wanted_tab = Tab::play;
            if (ImGui::MenuItem(tr("Map tab"))) wanted_map = true;
            if (ImGui::MenuItem(tr("The game over the whole window"), "Shift+Space", maximized)) maximized = !maximized;
            ImGui::Separator();
            ImGui::MenuItem(tr("Assets"), nullptr, &assets_open);
            ImGui::MenuItem(tr("MCP server"), nullptr, &mcp_open);
            ImGui::Separator();
            if (ImGui::MenuItem(tr("Reset the windows' layout"))) reset_layout = true;
            ImGui::EndMenu();
        }
        if (ImGui::BeginMenu(tr("Tools"))) {
            for (int i = 0; i < 7; ++i) {
                const bool ready = i < 4;
                const std::string name = std::string(tr(tool_names[i])) + (ready ? "" : tr(" (a later stage)"));
                if (ImGui::MenuItem(name.c_str(), tool_keys[i], tool == static_cast<Tool>(i), ready)) tool = static_cast<Tool>(i);
            }
            ImGui::EndMenu();
        }
        if (ImGui::BeginMenu(tr("Route"))) {
            if (ImGui::MenuItem(tr("Build"), "Ctrl+B", false, project.project() && !project.building())) project.build();
            if (ImGui::MenuItem(tr("Build everything again"), nullptr, false, project.project() && !project.building())) project.build({}, true);
            if (ImGui::MenuItem(tr("Pack the built route (.zip)"), nullptr, false, project.project() && !project.building())) pack();
            ImGui::MenuItem(tr("Build when a file changes"), nullptr, &project.auto_build, project.project().has_value());
            ImGui::EndMenu();
        }
        if (ImGui::BeginMenu(tr("Game"))) {
            if (ImGui::MenuItem(frame.session ? tr("Stop") : tr("Play"), "Ctrl+P")) (frame.session ? commands.stop : commands.play) = true;
            if (ImGui::MenuItem(frame.paused ? tr("Go on") : tr("Pause"), nullptr, false, frame.session)) commands.pause = true;
            ImGui::EndMenu();
        }
        if (ImGui::BeginMenu(tr("Help"))) {
            if (ImGui::MenuItem(tr("The editor's keys and mouse"))) help_open = true;
            ImGui::EndMenu();
        }
        ImGui::EndMainMenuBar();
    }

    void toolbar(ImGuiViewport* viewport) {
        const float height = ImGui::GetFrameHeight() + ImGui::GetStyle().WindowPadding.y * 2.0f;
        const auto flags = ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoSavedSettings;
        if (ImGui::BeginViewportSideBar("##editor_toolbar", viewport, ImGuiDir_Up, height, flags)) {
            if (icon_button(frame.session ? tr("Playing") : tr("Play"), Icon::play, frame.session && !frame.paused, !frame.session || frame.paused)) {
                if (frame.session) commands.pause = true;
                else commands.play = true;
            }
            ImGui::SameLine();
            if (icon_button(frame.paused && frame.session ? tr("Paused") : tr("Pause"), Icon::pause, frame.paused && frame.session, frame.session))
                commands.pause = true;
            ImGui::SameLine();
            if (icon_button(tr("Stop"), Icon::stop, false, frame.session)) commands.stop = true;
            ImGui::SameLine();
            ImGui::TextDisabled("|");
            ImGui::SameLine();
            ImGui::TextUnformatted(frame.session_note.empty() ? tr("Play runs the trains, the clock and the scenario; Stop puts them back") : frame.session_note.c_str());
            ImGui::SameLine();
            ImGui::TextDisabled("|");
            ImGui::SameLine();
            ImGui::BeginDisabled(!project.project() || project.building());
            if (ImGui::Button(project.building() ? tr("Building...") : tr("Build"))) project.build();
            ImGui::EndDisabled();
        }
        ImGui::End();
    }

    void status_bar(ImGuiViewport* viewport) {
        const float height = ImGui::GetFrameHeight();
        const auto flags = ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_MenuBar;
        if (ImGui::BeginViewportSideBar("##editor_status", viewport, ImGuiDir_Down, height, flags)) {
            if (ImGui::BeginMenuBar()) {
                ImGui::TextUnformatted(frame.route.c_str());
                ImGui::TextDisabled("|");
                ImGui::TextUnformatted(tab == Tab::edit ? tr("Edit tab") : tr("Play tab"));
                ImGui::TextDisabled("|");
                ImGui::TextUnformatted(frame.camera_place.c_str());
                ImGui::TextDisabled("|");
                ImGui::TextUnformatted(frame.selection.empty() ? tr("nothing chosen") : trf("chosen: %s", frame.selection.c_str()).c_str());
                ImGui::TextDisabled("|");
                ImGui::TextUnformatted(project.status().c_str());
                ImGui::TextDisabled("|");
                ImGui::TextUnformatted(status_mcp().c_str());
                ImGui::TextDisabled("|");
                // The editor's windows' rate (the game's picture has its own, in its corner).
                ImGui::TextUnformatted(trf("editor %.0f FPS", static_cast<double>(frame.fps)).c_str());
                ImGui::EndMenuBar();
            }
        }
        ImGui::End();
    }

    [[nodiscard]] std::string status_mcp() const {
        if (!mcp.enabled) return tr("MCP: off");
        if (!mcp_error.empty()) return trf("MCP: %s", mcp_error.c_str());
        if (!endpoint) return tr("MCP: off");
        const auto client = endpoint->client();
        if (client.empty() || endpoint->requests() == 0) return trf("MCP: waiting for a client (port %u)", static_cast<unsigned>(server.port()));
        return trf("MCP: %s (port %u)", client.c_str(), static_cast<unsigned>(server.port()));
    }

    // The Edit panel's bar: the tools, the snapping, the menus.
    // The Edit panel's bar from `left` (the panel's x, its content's
    // coordinates): its buttons in rows, the next row when one does not fit
    // (2026-12-05: a narrow panel cut the last ones off).
    void edit_bar(const float left) {
        const ImGuiStyle& style = ImGui::GetStyle();
        const float edge = ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMax().x - style.ItemSpacing.x;
        bool first = true;
        // Before an item `width` wide: beside the last one when it fits, else a row lower.
        const auto flow = [&](const float width) {
            if (first) {
                first = false;
                return;
            }
            if (ImGui::GetItemRectMax().x + style.ItemSpacing.x + width <= edge) {
                ImGui::SameLine();
            } else {
                ImGui::SetCursorPosX(left);
            }
        };
        const auto button_width = [&](const char* label) { return ImGui::CalcTextSize(label, nullptr, true).x + style.FramePadding.x * 2.0f; };
        // A "|" between groups, only inside a row.
        const auto divider = [&] {
            const float width = ImGui::CalcTextSize("|").x;
            if (!first && ImGui::GetItemRectMax().x + style.ItemSpacing.x + width <= edge) {
                ImGui::SameLine();
                ImGui::TextDisabled("|");
            }
        };

        for (int i = 0; i < 7; ++i) {
            const bool ready = i < 4;
            const std::string label = std::string(tr(tool_names[i])) + " " + tool_keys[i] + "##tool" + std::to_string(i);
            flow(button_width(label.c_str()));
            if (toggle_button(label.c_str(), tool == static_cast<Tool>(i), ready)) tool = static_cast<Tool>(i);
        }
        divider();
        const char* space_label = snap.space == Space::local ? tr("Local##space") : tr("World##space");
        flow(button_width(space_label));
        if (toggle_button(space_label, false)) snap.space = snap.space == Space::local ? Space::world : Space::local;
        const char* pivot_label = snap.pivot == PivotMode::pivot ? tr("Pivot##pivot") : tr("Centre##pivot");
        flow(button_width(pivot_label));
        if (toggle_button(pivot_label, false)) snap.pivot = snap.pivot == PivotMode::pivot ? PivotMode::centre : PivotMode::pivot;
        const char* snap_label = snap.on ? tr("Snapping: on") : tr("Snapping: off");
        flow(button_width(snap_label));
        if (toggle_button(snap_label, snap.on)) snap.on = !snap.on;
        const char* steps_label = tr("Snap ...##snap_menu");
        flow(button_width(steps_label));
        if (ImGui::Button(steps_label)) ImGui::OpenPopup("##snap_popup");
        if (ImGui::BeginPopup("##snap_popup")) {
            ImGui::SetNextItemWidth(120.0f);
            ImGui::DragFloat(tr("Move step, m"), &snap.move, 0.05f, 0.01f, 100.0f, "%.2f");
            ImGui::SetNextItemWidth(120.0f);
            ImGui::DragFloat(tr("Turn step, degrees"), &snap.rotate, 0.5f, 1.0f, 90.0f, "%.1f");
            ImGui::SetNextItemWidth(120.0f);
            ImGui::DragFloat(tr("Scale step"), &snap.scale, 0.01f, 0.01f, 1.0f, "%.2f");
            const char* surfaces[] = {tr("not to a surface"), tr("to the ground"), tr("to the ground, along its normal"), tr("to the track")};
            ImGui::SetNextItemWidth(220.0f);
            int surface = static_cast<int>(snap.surface);
            if (ImGui::Combo(tr("Put onto"), &surface, surfaces, 4)) snap.surface = static_cast<SurfaceSnap>(surface);
            ImGui::TextDisabled("%s", tr("(objects are moved from stage 3)"));
            ImGui::EndPopup();
        }
        divider();
        const char* mode_name = tr("The picture");
        for (const auto& m : modes)
            if (m.material_view == material_view) mode_name = tr(m.name);
        const std::string view_label = std::string(tr("View: ")) + mode_name + " ...##view_menu";
        flow(button_width(view_label.c_str()));
        if (ImGui::Button(view_label.c_str())) ImGui::OpenPopup("##view_popup");
        if (ImGui::BeginPopup("##view_popup")) {
            for (const auto& m : modes) {
                if (ImGui::MenuItem(tr(m.name), nullptr, material_view == m.material_view)) material_view = m.material_view;
            }
            if (!frame.preview_note.empty()) {
                ImGui::Separator();
                ImGui::TextDisabled("%s", frame.preview_note.c_str());
            }
            ImGui::EndPopup();
        }
        const char* show_label = tr("Show ...##show_menu");
        flow(button_width(show_label));
        if (ImGui::Button(show_label)) ImGui::OpenPopup("##show_popup");
        if (ImGui::BeginPopup("##show_popup")) {
            ImGui::MenuItem(tr("Grid"), nullptr, &show.grid);
            ImGui::MenuItem(tr("Tile borders"), nullptr, &show.tile_borders);
            ImGui::MenuItem(tr("The chosen object's frame"), nullptr, &show.selection);
            if (ImGui::MenuItem(tr("Junction and signal names (L)"), nullptr, &show.labels)) commands.toggle_labels = true;
            ImGui::EndPopup();
        }
        const std::string camera_label = trf("Camera: speed x%.2f", static_cast<double>(camera_speed)) + " ...##camera_menu";
        flow(button_width(camera_label.c_str()));
        if (ImGui::Button(camera_label.c_str())) ImGui::OpenPopup("##camera_popup");
        if (ImGui::BeginPopup("##camera_popup")) {
            ImGui::SetNextItemWidth(200.0f);
            ImGui::SliderFloat(tr("Speed (the wheel in Edit)"), &camera_speed, 0.05f, 50.0f, "x%.2f", ImGuiSliderFlags_Logarithmic);
            if (ImGui::MenuItem(tr("To the chosen object"), "F", false, !frame.selection.empty())) commands.focus = true;
            ImGui::TextDisabled("%s", tr("Saved views: Ctrl+F6 saves one (debug_views)"));
            ImGui::EndPopup();
        }
    }

    // The Edit or Play panel: its bar (Edit) and the game's picture.
    void game_panel(const Tab which, const char* name) {
        // No padding and no border: the picture to the panel's edges, none
        // of its pixels under the window's border line.
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0.0f, 0.0f});
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
        ImGuiWindowClass window_class;
        window_class.ClassId = dock_class;
        window_class.DockingAllowUnclassed = false;
        ImGui::SetNextWindowClass(&window_class);
        if (wanted_tab == which) ImGui::SetNextWindowFocus();
        const bool shown = ImGui::Begin(name, nullptr, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoCollapse);
        ImGui::PopStyleVar(2);
        if (shown) {
            // The visible one is the tab; side by side, the focused one.
            const bool focused = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
            if (wanted_tab == which || focused || !other_visible(which)) tab = which;
            if (which == Tab::edit) {
                // From the content's start: SetCursorPos counts from the
                // window's top, its tab bar included (the bar hid under it).
                const ImVec2 start = ImGui::GetCursorStartPos();
                const float left = start.x + ImGui::GetStyle().ItemSpacing.x;
                ImGui::SetCursorPos({left, start.y + ImGui::GetStyle().ItemSpacing.y * 0.5f});
                edit_bar(left);
                ImGui::SetCursorPosX(start.x);
                ImGui::SetCursorPosY(ImGui::GetCursorPosY() + ImGui::GetStyle().ItemSpacing.y * 0.5f);
            }
            if (tab == which) {
                picture(focused);
            } else {
                ImGui::TextDisabled("%s", tr("The other tab is active: click here to switch."));
                if (ImGui::IsWindowHovered() && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) wanted_tab = which;
            }
        }
        visible_[static_cast<int>(which)] = shown;
        ImGui::End();
    }

    [[nodiscard]] bool other_visible(const Tab which) const { return visible_[which == Tab::edit ? 1 : 0]; }

    // The game's picture in the window being drawn, its rectangle kept.
    void picture(const bool focused) {
        ImVec2 at = ImGui::GetCursorScreenPos();
        at = {std::floor(at.x), std::floor(at.y)};
        ImVec2 size = ImGui::GetContentRegionAvail();
        size = {std::floor((std::max)(size.x, 16.0f)), std::floor((std::max)(size.y, 16.0f))};
        // A button over the whole picture: the panel's window does not move
        // with a drag there, and a button held keeps the mouse the game's
        // though the cursor leaves the picture.
        ImGui::SetCursorScreenPos(at);
        ImGui::InvisibleButton("##game_picture", size,
                               ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonRight | ImGuiButtonFlags_MouseButtonMiddle);
        const bool held = ImGui::IsItemActive();
        game_hovered = ImGui::IsItemHovered() || held;
        // The picture 1:1 (its corners on whole pixels): the textures' pixels as drawn.
        if (frame.game_texture) ImGui::GetWindowDrawList()->AddImage(frame.game_texture, at, {at.x + size.x, at.y + size.y});
        game_focused = focused || held;
        game_pos = at;
        game_size = size;
        // In the framebuffer's pixels (a display scaled by the system).
        const auto scale = ImGui::GetIO().DisplayFramebufferScale;
        const auto wanted_w = static_cast<std::uint32_t>(std::lround(size.x * (scale.x > 0.0f ? scale.x : 1.0f)));
        const auto wanted_h = static_cast<std::uint32_t>(std::lround(size.y * (scale.y > 0.0f ? scale.y : 1.0f)));
        const bool settled = !ImGui::IsMouseDown(ImGuiMouseButton_Left);
        const auto [w, h] = steady.update(wanted_w, wanted_h, settled);
        target_width = w;
        target_height = h;
        ui::set_game_view({.pos = at, .size = size}, ImGui::GetWindowDrawList());
    }

    void maximized_panel(ImGuiViewport* viewport) {
        ImGui::SetNextWindowPos(viewport->WorkPos);
        ImGui::SetNextWindowSize(viewport->WorkSize);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0.0f, 0.0f});
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
        ImGui::Begin("##editor_maximized", nullptr,
                     ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoDocking
                         | ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoScrollWithMouse);
        ImGui::PopStyleVar(2);
        picture(ImGui::IsWindowFocused());
        ImGui::End();
    }

    void open_project(const std::string& folder) {
        std::string error;
        if (project.open(std::filesystem::path(std::u8string(folder.begin(), folder.end())), error)) {
            project_error.clear();
            save_settings();
            if (project.auto_build) project.build();
        } else {
            project_error = error;
        }
    }

    void pack() {
        std::string error;
        if (project::pack_built_route(project.output(), error)) project.log.push_back(trf("packed: %s.zip", utf8_path(project.output()).c_str()));
        else project.log.push_back(trf("packing: %s", error.c_str()));
    }

    static std::string utf8_path(const std::filesystem::path& path) {
        const auto text = path.u8string();
        return std::string(text.begin(), text.end());
    }

    // File > New project / Open project.
    void project_dialogs() {
        if (std::exchange(new_open, false)) {
            if (!new_folder[0]) {
                const auto base = utf8_path(project::default_projects_folder());
                std::snprintf(new_folder, sizeof new_folder, "%s", base.c_str());
            }
            project_error.clear();
            ImGui::OpenPopup("###new_project");
        }
        if (std::exchange(open_open, false)) {
            project_error.clear();
            ImGui::OpenPopup("###open_project");
        }
        const std::string new_title = std::string(tr("New project")) + "###new_project";
        if (ImGui::BeginPopupModal(new_title.c_str(), nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::TextUnformatted(tr("A project is a folder of sources; Build makes a route of it in ROUTES_OPENRTS."));
            ImGui::InputText(tr("Name"), new_name, sizeof new_name);
            ImGui::InputText(tr("Route id (a folder name: letters, digits, _ -)"), new_id, sizeof new_id);
            ImGui::InputText(tr("Into the folder"), new_folder, sizeof new_folder);
            const std::string id = new_id;
            const auto folder = std::filesystem::path(std::u8string(new_folder, new_folder + std::strlen(new_folder))) / std::filesystem::path(std::u8string(id.begin(), id.end()));
            ImGui::TextDisabled("%s", trf("the project: %s", utf8_path(folder).c_str()).c_str());
            if (!id.empty() && !project::valid_route_id(id)) ImGui::TextColored({1.0f, 0.45f, 0.4f, 1.0f}, "%s", tr("the id is not a valid folder name"));
            if (!project_error.empty()) ImGui::TextColored({1.0f, 0.45f, 0.4f, 1.0f}, "%s", project_error.c_str());
            ImGui::BeginDisabled(!project::valid_route_id(id));
            if (ImGui::Button(tr("Make"))) {
                std::string error;
                if (project.create(folder, new_name[0] ? new_name : id, id, error)) {
                    project_error.clear();
                    save_settings();
                    ImGui::CloseCurrentPopup();
                } else {
                    project_error = error;
                }
            }
            ImGui::EndDisabled();
            ImGui::SameLine();
            if (ImGui::Button(tr("Cancel"))) ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
        }
        const std::string open_title = std::string(tr("Open project")) + "###open_project";
        if (ImGui::BeginPopupModal(open_title.c_str(), nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::TextUnformatted(tr("The project's folder (the one with project.json5):"));
            ImGui::SetNextItemWidth(520.0f);
            ImGui::InputText("##open_folder", open_folder, sizeof open_folder);
            for (const auto& r : project.recent)
                if (ImGui::Selectable(r.c_str())) std::snprintf(open_folder, sizeof open_folder, "%s", r.c_str());
            if (!project_error.empty()) ImGui::TextColored({1.0f, 0.45f, 0.4f, 1.0f}, "%s", project_error.c_str());
            if (ImGui::Button(tr("Open"))) {
                open_project(open_folder);
                if (project_error.empty()) ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (ImGui::Button(tr("Cancel"))) ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
        }
        project.draw_dialogs();
    }

    void shortcuts() {
        const auto& io = ImGui::GetIO();
        if (io.WantTextInput) return;
        if (ImGui::Shortcut(ImGuiMod_Ctrl | ImGuiKey_P, ImGuiInputFlags_RouteGlobal)) (frame.session ? commands.stop : commands.play) = true;
        if (ImGui::Shortcut(ImGuiMod_Shift | ImGuiKey_Space, ImGuiInputFlags_RouteGlobal)) maximized = !maximized;
        if (ImGui::Shortcut(ImGuiMod_Ctrl | ImGuiKey_B, ImGuiInputFlags_RouteGlobal) && project.project()) project.build();
        // Esc in Edit: the choice dropped, whichever of its windows has the
        // keys (an open menu or popup takes it first, to close).
        if (tab == Tab::edit && !frame.selection.empty() && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId)
            && ImGui::IsKeyPressed(ImGuiKey_Escape, false))
            commands.deselect = true;
        // The tools and F: in Edit, over the picture, the view not being
        // turned (then W A S D Q E fly it).
        if (tab != Tab::edit || !game_focused || ImGui::IsMouseDown(ImGuiMouseButton_Right) || io.KeyCtrl || io.KeyAlt) return;
        static constexpr ImGuiKey keys[] = {ImGuiKey_Q, ImGuiKey_W, ImGuiKey_E, ImGuiKey_R};
        for (int i = 0; i < 4; ++i)
            if (ImGui::IsKeyPressed(keys[i], false)) tool = static_cast<Tool>(i);
        if (ImGui::IsKeyPressed(ImGuiKey_F, false) && !frame.selection.empty()) commands.focus = true;
    }

    void mcp_panel() {
        ui::dockable_next_window();
        ImGui::SetNextWindowSize({560.0f, 300.0f}, ImGuiCond_FirstUseEver);
        const std::string title = std::string(tr("MCP server")) + mcp_window;
        if (!ImGui::Begin(title.c_str(), &mcp_open)) {
            ImGui::End();
            return;
        }
        ImGui::TextWrapped("%s", tr("An AI client (Claude Code and others) works the editor through the Model Context Protocol: it sees the "
                                    "state, the log and the view, moves the camera, plays and stops. Only this computer can reach it, and "
                                    "only with the token."));
        bool changed = false;
        if (ImGui::Checkbox(tr("The server is on"), &mcp.enabled)) changed = true;
        ImGui::SetNextItemWidth(120.0f);
        if (ImGui::InputInt(tr("Port (127.0.0.1)"), &port_text, 0, 0, ImGuiInputTextFlags_EnterReturnsTrue)) {
            port_text = std::clamp(port_text, 1024, 65535);
            mcp.port = static_cast<std::uint16_t>(port_text);
            changed = true;
        }
        if (ImGui::Checkbox(tr("Read only: the client sees, changes nothing"), &mcp.read_only)) changed = true;
        ImGui::TextUnformatted(tr("Token:"));
        ImGui::SameLine();
        ImGui::TextUnformatted(show_token ? mcp.token.c_str() : "********************************");
        ImGui::SameLine();
        if (ImGui::SmallButton(show_token ? tr("Hide") : tr("Show it"))) show_token = !show_token;
        ImGui::SameLine();
        if (ImGui::SmallButton(tr("New token"))) {
            mcp.token = random_token();
            changed = true;
        }
        const auto port = server.running() ? server.port() : mcp.port;
        const std::string command = "claude mcp add --transport http openrts http://127.0.0.1:" + std::to_string(port)
                                    + "/mcp --header \"Authorization: Bearer " + mcp.token + "\"";
        if (ImGui::Button(tr("Copy the command for Claude Code"))) ImGui::SetClipboardText(command.c_str());
        ImGui::SameLine();
        ImGui::TextDisabled("%s", tr("(it holds the token)"));
        ImGui::Separator();
        ImGui::TextUnformatted(status_mcp().c_str());
        if (endpoint) ImGui::Text(tr("requests answered: %llu"), static_cast<unsigned long long>(endpoint->requests()));
        if (changed) {
            apply_mcp();
            save_settings();
        }
        ImGui::End();
    }

    void help_panel() {
        ImGui::SetNextWindowSize({620.0f, 380.0f}, ImGuiCond_FirstUseEver);
        if (!ImGui::Begin(tr("The editor's keys and mouse###editor_help"), &help_open)) {
            ImGui::End();
            return;
        }
        const char* lines[] = {
            "Edit: the right button held turns the view, W A S D fly, Q E down and up, Shift faster",
            "Edit: the wheel sets the camera's speed; Alt and the left button orbit; the middle button moves the view sideways",
            "Edit: a click in the world chooses an object (the hierarchy and the inspector show it); F flies to it",
            "Edit: Q W E R choose the tool (select, move, rotate, scale: objects move from stage 3)",
            "Ctrl+P: play / stop; Shift+Space: the game over the whole window",
            "Play: the game's own keys while its panel has the keyboard (click the picture)",
            "Stop puts the trains, the clock and the scenario back as they were at Play",
        };
        for (const char* line : lines) ImGui::BulletText("%s", tr(line));
        ImGui::End();
    }

    bool visible_[2] = {true, true};
};

Host::Host(Options options) : impl_(std::make_unique<Impl>()) {
    impl_->options = std::move(options);
    const auto text = impl_->options.layout_file.u8string();
    impl_->layout_text.assign(text.begin(), text.end());
    impl_->load_settings();
    impl_->project.set_installation(impl_->options.installation);
    impl_->project.set_version(impl_->options.version);
    if (!impl_->options.project.empty()) impl_->open_project(Impl::utf8_path(impl_->options.project));
    impl_->dock_class = ImHashStr("openrts_editor");
    ui::set_dock_class(impl_->dock_class);
    impl_->apply_mcp();
}

Host::~Host() {
    impl_->server.stop();
    impl_->save_settings();
    ui::set_dock_class(0);
    ui::clear_game_view();
}

void Host::begin_frame(const FrameState& state) {
    auto& impl = *impl_;
    impl.frame = state;
    ImGuiViewport* viewport = ImGui::GetMainViewport();
    impl.menu_bar();
    impl.toolbar(viewport);
    impl.status_bar(viewport);
    impl.dock_id = ImHashStr("openrts_editor_dock");
    if (impl.reset_layout || !ImGui::DockBuilderGetNode(impl.dock_id)) {
        impl.build_layout(viewport);
        impl.reset_layout = false;
    }
    ImGuiWindowClass window_class;
    window_class.ClassId = impl.dock_class;
    window_class.DockingAllowUnclassed = false;
    ImGui::DockSpaceOverViewport(impl.dock_id, viewport, impl.maximized ? ImGuiDockNodeFlags_KeepAliveOnly : 0, &window_class);
    impl.game_hovered = false;
    if (impl.maximized) {
        impl.maximized_panel(viewport);
    } else {
        // The edit panel first: as tabs of one node only the shown one draws.
        const std::string edit = std::string(tr("Edit (the world)")) + edit_window;
        const std::string play = std::string(tr("Play (the game)")) + play_window;
        impl.game_panel(Tab::edit, edit.c_str());
        impl.game_panel(Tab::play, play.c_str());
    }
    impl.wanted_tab.reset();
    if (std::exchange(impl.wanted_map, false)) ImGui::SetWindowFocus("###editor_map");
    impl.shortcuts();
}

void Host::end_frame(const core::Vfs* vfs) {
    auto& impl = *impl_;
    impl.project_dialogs();
    impl.project.update();
    if (impl.maximized) return;
    if (impl.assets_open) {
        ui::dockable_next_window();
        const std::string title = std::string(tr("Assets")) + assets_window;
        draw_assets_window(title.c_str(), &impl.assets_open, impl.assets, vfs, &impl.project);
    }
    if (impl.mcp_open) impl.mcp_panel();
    if (impl.help_open) impl.help_panel();
}

void Host::drop_files(const std::vector<std::filesystem::path>& files) {
    impl_->project.drop(files, {});
    impl_->assets_open = true;
}

void Host::poll() {
    std::deque<std::function<void()>> jobs;
    {
        const std::lock_guard lock(impl_->jobs_mutex);
        jobs.swap(impl_->jobs);
    }
    for (auto& job : jobs) job();
}

Tab Host::tab() const noexcept {
    return impl_->tab;
}

void Host::show_tab(const Tab tab) {
    impl_->wanted_tab = tab;
    impl_->tab = tab;
}

Tool Host::tool() const noexcept {
    return impl_->tool;
}

void Host::set_tool(const Tool tool) noexcept {
    impl_->tool = tool;
}

const ShowFlags& Host::show() const noexcept {
    return impl_->show;
}

const Snapping& Host::snapping() const noexcept {
    return impl_->snap;
}

float Host::camera_speed() const noexcept {
    return impl_->camera_speed;
}

void Host::scale_camera_speed(const float wheel_steps) noexcept {
    impl_->camera_speed = std::clamp(impl_->camera_speed * std::pow(1.25f, wheel_steps), 0.05f, 50.0f);
}

int Host::material_view() const noexcept {
    return impl_->tab == Tab::edit ? impl_->material_view : 0;
}

ImVec2 Host::game_pos() const noexcept {
    return impl_->game_pos;
}

ImVec2 Host::game_size() const noexcept {
    return impl_->game_size;
}

std::uint32_t Host::target_width() const noexcept {
    return impl_->target_width;
}

std::uint32_t Host::target_height() const noexcept {
    return impl_->target_height;
}

bool Host::game_hovered() const noexcept {
    return impl_->game_hovered;
}

bool Host::game_focused() const noexcept {
    return impl_->game_focused;
}

bool Host::over_game(const double x, const double y) const noexcept {
    return to_ndc(impl_->game_pos.x, impl_->game_pos.y, impl_->game_size.x, impl_->game_size.y, x, y).has_value();
}

bool Host::maximized() const noexcept {
    return impl_->maximized;
}

Commands Host::take_commands() {
    return std::exchange(impl_->commands, {});
}

void Host::set_bridge(Bridge bridge) {
    impl_->bridge = std::move(bridge);
}

std::string Host::mcp_status() const {
    return impl_->status_mcp();
}

std::uint16_t Host::mcp_port() const {
    return impl_->server.running() ? impl_->server.port() : 0;
}

} // namespace openrts::editor
