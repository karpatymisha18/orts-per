#pragma once

// Simulation-owned state of level crossings. The view only animates barriers,
// lights and bells from this state; camera visibility must not release a crossing.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <openrts/formats/route_world.hpp>
#include <openrts/simulation/track_network.hpp>
#include <openrts/simulation/signals.hpp>

namespace openrts::simulation {

class SpeedLimits;
class Dispatcher;
class Train;

enum class CrossingMode : std::uint8_t { approach = 0, rts = 1 }; // retained for route compatibility

struct CrossingSettings {
    CrossingMode mode = CrossingMode::approach;
    double min_notice = 40.0;
    double notice_base = 45.0;
    double close_delay = 10.0;   // user-configured delay before barriers start closing
    double release_delay = 8.0;  // short release relay delay after the whole train clears
    double min_approach = 50.0;
    double max_approach = 3000.0;
    double fallback_speed = 30.0;
};

enum class CrossingState : std::uint8_t { open = 0, warned = 1, closed = 2 };

struct CrossingInfo {
    std::uint32_t uid{};
    std::optional<TrackPoint> position; // route-local map position, derived from the crossing's rail item
    CrossingState state = CrossingState::open;
    bool warned = false;
    bool closed = false;
    bool occupied = false;
    bool approach_even_occupied = false;
    bool approach_odd_occupied = false;
    bool approach_even_known = false;
    bool approach_odd_known = false;
    bool train_approaching = false;
    bool train_in_signal_zone = false;
    bool route_reserved = false;
    bool protected_by_train = false;
    bool closing_pending = false;
    bool manual = false;
    bool emergency_open = false;
    double close_remaining{};
    double approach_length{};
    double half_width{};
    double barrier_time = 8.0; // legacy diagnostic; actual motion is driven by the route timing
    double barrier_position{}; // 0 fully raised .. 1 fully lowered
    bool barriers_fully_closed = false;
    bool signal_blocked = false; // protective train signals are held at STOP_AND_PROCEED until barriers are fully lowered
    bool signal_controls_available = false;
    bool zg_enabled = false; // ZG interlocking is disabled by default
    std::vector<std::uint32_t> protecting_signal_items; // normal train-signal TDB items protecting this crossing
};

class CrossingSystem {
public:
    explicit CrossingSystem(const TrackNetwork& network, CrossingSettings settings = {});
    void add(const formats::WorldObjectPlacement& crossing);
    void remove(std::uint32_t uid);
    void clear();
    void set_speed_limits(const SpeedLimits* limits);
    // Parity of the route-database signal units: true = even (Ч), false = odd (Н).
    void set_signal_parities(std::unordered_map<std::uint32_t, bool> parities);
    // Rebuild spatial links from normal train signals to the next crossing ahead.
    // Safe to call on clients that only render server-authoritative state.
    void refresh_signal_links(SignalSystem* signals);
    void update(std::span<const Train* const> trains, double elapsed, SignalSystem* signals = nullptr,
                const Dispatcher* dispatcher = nullptr);

    [[nodiscard]] CrossingState state(std::uint32_t road_item) const;
    [[nodiscard]] bool warned(std::uint32_t road_item) const;
    [[nodiscard]] bool closed(std::uint32_t road_item) const;
    [[nodiscard]] double half_width(std::uint32_t road_item) const;
    [[nodiscard]] const CrossingInfo* info(std::uint32_t uid) const;
    // Manual commands are safety-interlocked: opening is refused while a train
    // occupies, approaches, or has a reserved route through the crossing.
    bool set_manual_mode(std::uint32_t uid, bool manual);
    bool manual_close(std::uint32_t uid);
    bool manual_open(std::uint32_t uid);
    // Emergency road release is permitted only before a train enters the
    // physical approach/signal section; any reserved route's protecting
    // signals are held at STOP until the emergency is reset.
    bool emergency_open(std::uint32_t uid);
    bool reset_emergency_mode(std::uint32_t uid);
    // Hold every protecting train signal at STOP until manual_open() releases the crossing.
    bool block_protecting_signals(std::uint32_t uid);
    // Enable/disable the crossing's ZG signal interlocking (road automation remains active).
    bool set_zg_enabled(std::uint32_t uid, bool enabled);
    // Set all signals protecting this crossing to OPEN, automatic block, or manual STOP.
    bool set_protecting_signal_mode(std::uint32_t uid, UnitMode mode);
    // The view reports the animated barrier position back to the simulation;
    // a protecting train signal is not released until the barriers are down.
    void set_barrier_position(std::uint32_t uid, double position);
    [[nodiscard]] std::size_t closed_count() const;
    [[nodiscard]] std::size_t size() const noexcept { return crossings_.size(); }
    [[nodiscard]] std::vector<std::uint32_t> ids() const;
    // Apply the server's authoritative state to a client-side view.
    void apply_server_state(std::uint32_t uid, std::uint8_t state, std::uint8_t flags, std::uint8_t approach_flags,
                            double barrier_position, double close_remaining);

private:
    struct Place {
        std::uint32_t node{};
        double offset{};
    };
    struct Crossing {
        CrossingInfo info;
        std::vector<std::uint32_t> rail_items;
        std::vector<std::uint32_t> road_items;
        std::uint32_t tracks = 1;
        double min_distance = 50.0;
        double crossing_length = 0.0;
        double barrier_travel_time = 5.0;
        bool held = false;
        bool manual_closed = false;
        bool emergency_open = false;
        bool approach_now = false;
        bool approach_even_now = false;
        bool approach_odd_now = false;
        std::int8_t approach_parity[2] = {-1, -1}; // by TDB traversal direction; -1 unknown
        bool moving_approach_now = false;
        bool signal_zone_now = false;
        bool route_reserved_now = false;
        bool occupied_now = false;
        bool signal_demand_now = false;
        bool signal_interlock_pending = false;
        bool manual_signal_block = false;
        double close_elapsed = 0.0;
        double closing_flash_remaining = 0.0;
        double release = 0.0;
        std::vector<std::uint32_t> repeater_objects;
    };

    void recompute(Crossing& crossing);
    void rebuild_max_approach();

    const TrackNetwork& network_;
    CrossingSettings settings_;
    const SpeedLimits* limits_ = nullptr;
    std::unordered_map<std::uint32_t, Place> item_place_;
    std::unordered_map<std::uint32_t, Crossing> crossings_;
    std::unordered_map<std::uint32_t, std::uint32_t> by_road_item_;
    std::unordered_map<std::uint32_t, std::vector<std::uint32_t>> by_rail_item_;
    std::unordered_map<std::uint64_t, float> last_direction_;
    std::unordered_map<std::uint32_t, bool> signal_parities_;
    std::unordered_set<std::uint32_t> flashing_signal_objects_;
    std::unordered_set<std::uint32_t> flashing_repeater_heads_;
    std::unordered_set<std::uint32_t> interlocked_signal_heads_;
    std::unordered_map<std::uint32_t, std::optional<SignalOverride>> saved_signal_overrides_;
    SignalSystem* flash_system_ = nullptr;
    double max_approach_ = 0.0;
};

} // namespace openrts::simulation
