#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace openrts::ec {

enum class RouteKind : std::uint8_t { arrival, departure, shunting };
enum class TurnoutPosition : std::uint8_t { unknown, plus, minus, moving, fault };
enum class TrackState : std::uint8_t { unknown, free, occupied, fault };
enum class SignalAspect : std::uint8_t { unknown, red, yellow, green, white, dark };
enum class AbPermission : std::uint8_t { not_required, permitted, denied, unknown };

struct DiagramSegment { float ax = 0.0f, ay = 0.0f, bx = 0.0f, by = 0.0f; };

struct TrackDirectionRequirement {
    std::string turnout_id;
    TurnoutPosition required = TurnoutPosition::unknown;
};

struct TrackCircuitView {
    std::string id;
    std::string label;
    TrackState state = TrackState::unknown;
    // Physical switch proof for the two independent direction repeaters.
    // These are infrastructure/topology bindings, not EC route or lock state.
    std::vector<TrackDirectionRequirement> from_left_turnouts;
    std::vector<TrackDirectionRequirement> from_right_turnouts;
    float x1 = 0.0f;
    float x2 = 1.0f;
    float y = 0.0f;
    std::vector<DiagramSegment> geometry;
    bool draw = true;
};

struct TurnoutRequirement {
    std::string turnout_id;
    TurnoutPosition required = TurnoutPosition::unknown;
};

struct TurnoutView {
    std::string id;
    std::string label;
    TurnoutPosition actual = TurnoutPosition::unknown;
    float x = 0.0f;
    float y = 0.0f;
    DiagramSegment stem, plus, minus;
    bool has_geometry = false;
    bool controllable = true;
};

struct SignalView {
    std::string id;
    std::string label;
    SignalAspect aspect = SignalAspect::unknown;
    bool selectable_as_start = false;
    bool selectable_as_end = false;
    float x = 0.0f;
    float y = 0.0f;
};

struct RouteCandidate {
    std::string id;
    std::string label;
    std::string start_signal;
    std::string end_signal;
    RouteKind kind = RouteKind::arrival;
    SignalAspect start_aspect = SignalAspect::unknown;
    std::vector<TurnoutRequirement> turnouts;
    std::vector<std::string> track_circuits;
    // One or two central white occupancy repeaters; dead-end routes provide one.
    std::vector<std::string> occupancy_lamp_circuits;
    bool conflicts_clear = false;
    bool ec_dependencies_ok = false;
    AbPermission ab_permission = AbPermission::not_required;
    bool locked = false;
};

struct NabEndpointView {
    std::uint32_t stretch = 0;
    std::uint8_t track = 0;
    std::uint16_t station = 0;
    std::string stretch_name, track_name;
    bool consent = false, call = false, departed = false;
    std::uint32_t auxiliary_count = 0;
    bool controllable = false;
};

struct StationSnapshot {
    float diagram_width = 520.0f;
    float diagram_height = 190.0f;
    std::vector<TrackCircuitView> tracks;
    std::vector<TurnoutView> turnouts;
    std::vector<SignalView> signals;
    std::vector<RouteCandidate> routes;
    std::vector<NabEndpointView> nab_endpoints;
    bool interlocking_state_known = false;
    bool interlocking_healthy = false;
    bool panel_fault = false;
    bool artificial_release_allowed = false;
    std::string locked_route_id;
};

enum class PanelCommandKind : std::uint8_t {
    request_route,
    cancel_route,
    throw_turnout_plus,
    throw_turnout_minus,
    artificial_release,
    nab_control
};

struct PanelCommand {
    PanelCommandKind kind = PanelCommandKind::request_route;
    std::string object_id;
    std::string start_signal;
    std::string end_signal;
    RouteKind route_kind = RouteKind::arrival;
    std::uint8_t nab_action = 0;
};

struct PanelState {
    std::string start_signal;
    std::string end_signal;
    std::string selected_route_id;
    RouteKind route_kind = RouteKind::arrival;
    std::vector<PanelCommand> commands;
};

// Draws the independent PSB-2-style station panel. The snapshot must be filled
// from authoritative server state. This function only emits operator intents;
// it never changes infrastructure or interlocking state itself.
void draw_psb2_panel(PanelState& panel, const StationSnapshot& snapshot, bool* open = nullptr, const std::vector<std::string>* station_names = nullptr, int* selected_station = nullptr);

} // namespace openrts::ec
