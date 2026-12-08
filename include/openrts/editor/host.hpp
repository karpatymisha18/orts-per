#pragma once

// The map editor's shell (docs/editor.md, stage 1): docked windows round
// the game, the game drawn into the Edit and Play panels, a menu, a
// toolbar (play, pause, stop), a status bar, the Assets window and the
// MCP server. The viewer runs it with --editor through this one class:
// it hands over the game's picture each frame and takes the editor's
// commands; the windows it has itself (the inspector's tree and
// properties, its console, its settings) it makes dockable
// (ui::dockable_next_window).

#include <openrts/mcp/endpoint.hpp>

#include <imgui.h>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>

namespace openrts::core {
class Vfs;
}

namespace openrts::editor {

enum class Tab : std::uint8_t { edit, play };
enum class Tool : std::uint8_t { select, move, rotate, scale, terrain, track, track_objects };
enum class Space : std::uint8_t { local, world };
enum class PivotMode : std::uint8_t { pivot, centre };
enum class SurfaceSnap : std::uint8_t { none, ground, ground_normal, track };

// The preview modes (stage 1.9): the experimental renderer's material
// views (renderer::SceneEffectSettings::material_view), `key` MCP's name.
struct PreviewMode {
    int material_view;
    const char* key;
    const char* name; // English, for tr()
};
[[nodiscard]] std::span<const PreviewMode> preview_modes();

// What the Edit panel's "Show" menu shows over the picture.
struct ShowFlags {
    bool grid = true;
    bool tile_borders = true;
    bool labels = false;   // the junctions' and signals' names (the scene's L)
    bool selection = true; // the chosen object's frame
};

struct Snapping {
    bool on = false;
    float move = 1.0f;    // m
    float rotate = 15.0f; // degrees
    float scale = 0.1f;
    Space space = Space::world;
    PivotMode pivot = PivotMode::pivot;
    SurfaceSnap surface = SurfaceSnap::none;
};

// What the viewer tells the editor each frame.
struct FrameState {
    ImTextureID game_texture = 0; // the game's picture (the last frame drawn)
    float texture_width = 0.0f;
    float texture_height = 0.0f;
    bool loading = false;
    bool paused = false;
    bool session = false;      // a play session runs (after Play)
    float fps = 0.0f;
    std::string route;         // its title
    std::string camera_place;  // where the view is, a line
    std::string selection;     // what the inspector has chosen ("" nothing)
    std::string session_note;  // what Play starts
    std::string preview_note;  // why the preview modes do nothing now ("" they work)
};

// What the editor asks of the viewer, taken once a frame.
struct Commands {
    bool play = false;
    bool pause = false; // pause or go on
    bool stop = false;
    bool focus = false;          // F: the view to the chosen object
    bool deselect = false;       // Esc in Edit: nothing chosen
    bool quit = false;
    bool toggle_labels = false;  // the Show menu's names
};

// The viewer's side of MCP's tools (called on the main thread).
struct Bridge {
    std::function<std::string()> state; // the game's state, a JSON object
    std::function<std::string(int lines, int level, const std::string& filter)> log_tail;
    std::function<void(mcp::Reply)> snapshot; // the next frame's picture of the game, a PNG
    std::function<std::string(const mcp::json5::Value& place)> set_camera; // "" done, else why not
    // A click of the Select tool in the Edit picture at x, y (0..1 from its
    // top left), or (`none`) nothing chosen; "" done, else why not.
    std::function<std::string(double x, double y, bool none)> select;
};

struct Options {
    std::filesystem::path layout_file;   // the windows' places (ImGui's ini)
    std::filesystem::path settings_file; // the editor's settings (JSON5)
    std::string version;                 // openRTS's
    // The MCP server on for this run at this port (0: as the settings
    // say), with this token (empty: the settings'); not saved.
    std::uint16_t mcp_port = 0;
    std::string mcp_token;
    // The installation built routes go to (ROUTES_OPENRTS), and the
    // project opened at start (--project).
    std::filesystem::path installation;
    std::filesystem::path project;
};

class Host {
public:
    explicit Host(Options options);
    ~Host();
    Host(const Host&) = delete;
    Host& operator=(const Host&) = delete;

    // After ImGui::NewFrame: the menu, the toolbar and the status bar, the
    // dock space, the Edit and Play panels with the game's picture; the
    // game's place set for its interface (ui::set_game_view).
    void begin_frame(const FrameState& state);
    // Before ImGui::Render: the editor's own windows (Assets, MCP, help).
    void end_frame(const core::Vfs* vfs);
    // What MCP's thread left for the main thread, run.
    void poll();

    [[nodiscard]] Tab tab() const noexcept;
    void show_tab(Tab tab);
    [[nodiscard]] Tool tool() const noexcept;
    void set_tool(Tool tool) noexcept;
    [[nodiscard]] const ShowFlags& show() const noexcept;
    [[nodiscard]] const Snapping& snapping() const noexcept;
    // The Edit camera's speed factor (the wheel in Edit), 0.05 .. 50.
    [[nodiscard]] float camera_speed() const noexcept;
    void scale_camera_speed(float wheel_steps) noexcept;
    // The preview mode's material view (0: the picture), Edit only.
    [[nodiscard]] int material_view() const noexcept;

    // The game's picture this frame, window pixels.
    [[nodiscard]] ImVec2 game_pos() const noexcept;
    [[nodiscard]] ImVec2 game_size() const noexcept;
    // The size the game's target should have: the panel's once it stayed
    // two frames, or the mouse was let go (meanwhile the last picture is
    // stretched).
    [[nodiscard]] std::uint32_t target_width() const noexcept;
    [[nodiscard]] std::uint32_t target_height() const noexcept;
    // The mouse over the picture, no window over it (last frame).
    [[nodiscard]] bool game_hovered() const noexcept;
    // The picture's panel has the keyboard (last frame), no text typed.
    [[nodiscard]] bool game_focused() const noexcept;
    // A window point inside the picture (input between frames).
    [[nodiscard]] bool over_game(double x, double y) const noexcept;
    // Shift+Space: the game over the whole window.
    [[nodiscard]] bool maximized() const noexcept;

    // Files dropped on the window from Explorer: into the project (on the
    // Assets window: the folder by kind; see docs/editor.md, 2.3).
    void drop_files(const std::vector<std::filesystem::path>& files);

    [[nodiscard]] Commands take_commands();
    void set_bridge(Bridge bridge);
    // "MCP: off" / "MCP: waiting for a client (port N)" / ..., translated.
    [[nodiscard]] std::string mcp_status() const;
    [[nodiscard]] std::uint16_t mcp_port() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// A window point in the picture's normalised device coordinates (x to
// the right, y up, -1 .. 1), or nothing outside it.
struct Ndc {
    float x = 0.0f;
    float y = 0.0f;
};
[[nodiscard]] std::optional<Ndc> to_ndc(float left, float top, float width, float height, double x, double y);

// The steady size of the game's target: the wanted one once it stayed
// `frames_needed` frames (or at once when `settled`: the mouse let go).
class SteadySize {
public:
    // Returns the size to use this frame.
    std::pair<std::uint32_t, std::uint32_t> update(std::uint32_t width, std::uint32_t height, bool settled, int frames_needed = 2);

private:
    std::uint32_t used_width_ = 0, used_height_ = 0;
    std::uint32_t seen_width_ = 0, seen_height_ = 0;
    int same_frames_ = 0;
};

} // namespace openrts::editor
