#pragma once

// Level crossings (world LevelCr objects): CrossingSystem owns the logic;
// on an OpenRTS network client the server snapshot is authoritative. This view
// renders gates, lights and bells and routes dispatcher commands to the server.

#include <cstdint>
#include <future>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>

#include <glm/vec3.hpp>

#include <openrts/audio/sound_bank.hpp>
#include <openrts/audio/sound_instance.hpp>
#include <openrts/core/vfs.hpp>
#include <openrts/formats/route_world.hpp>
#include <openrts/net/play.hpp>
#include <openrts/renderer/model_library.hpp>
#include <openrts/renderer/model_renderer.hpp>
#include <openrts/renderer/route_streamer.hpp>
#include <openrts/simulation/crossings.hpp>
#include <openrts/simulation/track_network.hpp>
#include <openrts/simulation/train.hpp>
#include <openrts/trackmap/track_map.hpp>

namespace openrts::viewer {

class NetSession;

class CrossingView {
public:
    CrossingView(std::shared_ptr<const core::Vfs> vfs, core::VirtualPath route, const simulation::TrackNetwork* network);
    ~CrossingView();
    CrossingView(const CrossingView&) = delete;
    CrossingView& operator=(const CrossingView&) = delete;

    // Each frame: streamed crossing visuals plus simulation-owned approach
    // sections. `limits` determines the route-specific approach length.
    void update(float elapsed, const std::vector<renderer::StreamedInstance>& visible,
                const std::vector<const simulation::Train*>& trains, const glm::vec3& listener, audio::VoiceSink* sink,
                float gain = 1.0f, const simulation::SpeedLimits* limits = nullptr,
                simulation::SignalSystem* signals = nullptr, const simulation::Dispatcher* dispatcher = nullptr,
                NetSession* net = nullptr);
    void stop_sound(audio::VoiceSink& sink);
    // Overrides local prediction with the server-owned crossing snapshot.
    void apply_server_states(std::span<const net::CrossingWireState> states);
    // The gates' and lights' frames of a crossing's shape (nullopt: not a crossing).
    [[nodiscard]] std::optional<std::vector<renderer::NodeAdjustment>> adjustments(const renderer::StreamedInstance& instance,
                                                                                    renderer::ModelLibrary& library);
    // A road database item's state for the cars: 0 open, 1 warned, 2 closed.
    [[nodiscard]] std::uint8_t road_state(std::uint32_t road_item) const;
    [[nodiscard]] float crossing_half_width(std::uint32_t road_item) const;
    // R-rrcros_lighters are separate Static objects: associate each with its nearest LevelCr and
    // stay visible at rest while open; animate while warning, closed, or gates move.
    [[nodiscard]] std::optional<bool> crossing_lighter_active(const renderer::StreamedInstance& instance) const;
    [[nodiscard]] std::size_t crossings() const noexcept { return crossings_.size(); }
    [[nodiscard]] std::size_t closed() const noexcept;
    // Permanent X markers: white open, yellow warning/movement, red fully closed.
    [[nodiscard]] std::vector<trackmap::MapMark> map_markers() const;
    void draw_panel(bool* open = nullptr);

private:
    using Key = std::tuple<std::int32_t, std::int32_t, std::uint32_t>; // world tile, UiD
    using TileKey = std::pair<std::int32_t, std::int32_t>;
    struct Crossing {
        formats::WorldObjectPlacement object;
        glm::vec3 position{};
        bool closed = false;
        bool warned = false;
        float gates = 0.0f;  // 0 open .. 1 closed
        float lights = 0.0f; // 0 .. 1, swinging while warned
        bool lights_rising = true;
        std::unique_ptr<audio::SoundInstance> sound;
        std::vector<std::uint32_t> triggers; // for the next sound update
        bool seen = false;
    };

    [[nodiscard]] const formats::WorldObjectPlacement* world_object(const Key& key);
    void start_sound(Crossing& crossing);

    std::shared_ptr<const core::Vfs> vfs_;
    core::VirtualPath route_;
    const simulation::TrackNetwork* network_;
    std::unique_ptr<simulation::CrossingSystem> crossings_sim_;
    NetSession* net_ = nullptr; // non-owning; commands go to the authoritative server console
    std::map<Key, Crossing> crossings_;
    std::map<TileKey, std::future<formats::WorldTile>> loading_;
    std::map<TileKey, formats::WorldTile> tiles_;
    std::vector<std::string> event_log_; // latest crossing state transitions shown in the control window
    audio::SoundBank bank_;
    std::shared_ptr<const formats::SoundScript> bell_;
    core::VirtualPath bell_path_;
    bool bell_looked_up_ = false;
};

} // namespace openrts::viewer
