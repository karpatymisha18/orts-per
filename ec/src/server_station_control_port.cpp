#include <openrts/ec/server_station_control_port.hpp>

#include <algorithm>
#include <cmath>
#include <utility>

namespace openrts::ec {
namespace {

TurnoutPosition turnout_position(const simulation::JunctionState* junction,
                                 const ServerTurnoutBinding& binding) {
    if (!junction) return TurnoutPosition::fault;
    if (junction->selected == binding.plus_branch) return TurnoutPosition::plus;
    if (junction->selected == binding.minus_branch) return TurnoutPosition::minus;
    return TurnoutPosition::unknown;
}

SignalAspect ec_aspect(formats::SignalAspect aspect) {
    switch (aspect) {
    case formats::SignalAspect::stop:
    case formats::SignalAspect::stop_and_proceed:
    case formats::SignalAspect::block_obstructed:
    case formats::SignalAspect::failed:
        return SignalAspect::red;
    case formats::SignalAspect::approach_1:
    case formats::SignalAspect::approach_2:
    case formats::SignalAspect::approach_3:
        return SignalAspect::yellow;
    case formats::SignalAspect::clear_1:
    case formats::SignalAspect::clear_2:
        return SignalAspect::green;
    case formats::SignalAspect::restricting:
        return SignalAspect::white;
    }
    return SignalAspect::unknown;
}

std::optional<formats::SignalAspect> simulator_aspect(SignalAspect aspect) {
    switch (aspect) {
    case SignalAspect::red: return formats::SignalAspect::stop;
    case SignalAspect::yellow: return formats::SignalAspect::approach_1;
    case SignalAspect::green: return formats::SignalAspect::clear_1;
    case SignalAspect::white: return formats::SignalAspect::restricting;
    case SignalAspect::unknown:
    case SignalAspect::dark:
        return std::nullopt;
    }
    return std::nullopt;
}

bool overlaps(const ServerTrackSpan& circuit, const server::GameServer::TrainPlace::Span& train) {
    if (circuit.node != train.node) return false;
    return std::max(circuit.low, train.low) <= std::min(circuit.high, train.high);
}

} // namespace

ServerStationControlPort::ServerStationControlPort(
    server::GameServer& game,
    simulation::TrackNetwork& network,
    simulation::SignalSystem& signals,
    std::vector<ServerTurnoutBinding> turnouts,
    std::vector<ServerTrackCircuitBinding> tracks,
    std::vector<ServerSignalBinding> signal_bindings,
    ServerStationHealthProbe health_probe)
    : game_(game), network_(network), signals_(signals),
      turnouts_(std::move(turnouts)), tracks_(std::move(tracks)),
      signal_bindings_(std::move(signal_bindings)), health_probe_(std::move(health_probe)) {}

const ServerTurnoutBinding* ServerStationControlPort::turnout_binding(const std::string& id) const {
    const auto it = std::find_if(turnouts_.begin(), turnouts_.end(),
        [&](const auto& value) { return value.id == id; });
    return it == turnouts_.end() ? nullptr : &*it;
}

const ServerTrackCircuitBinding* ServerStationControlPort::track_binding(const std::string& id) const {
    const auto it = std::find_if(tracks_.begin(), tracks_.end(),
        [&](const auto& value) { return value.id == id; });
    return it == tracks_.end() ? nullptr : &*it;
}

const ServerSignalBinding* ServerStationControlPort::signal_binding(const std::string& id) const {
    const auto it = std::find_if(signal_bindings_.begin(), signal_bindings_.end(),
        [&](const auto& value) { return value.id == id; });
    return it == signal_bindings_.end() ? nullptr : &*it;
}

TrackState ServerStationControlPort::circuit_state(const ServerTrackCircuitBinding& binding) const {
    if (binding.spans.empty()) return TrackState::unknown;
    bool occupied = false;
    for (const auto& train : game_.train_places()) {
        // A silent train has an untrustworthy, stale position. Do not call a
        // circuit free while any such train exists on the server's railway.
        if (train.silent) return TrackState::unknown;
        for (const auto& circuit_span : binding.spans) {
            for (const auto& train_span : train.spans) {
                if (overlaps(circuit_span, train_span)) occupied = true;
            }
        }
    }
    return occupied ? TrackState::occupied : TrackState::free;
}

StationSnapshot ServerStationControlPort::snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    StationSnapshot result;
    const auto health = health_probe_ ? health_probe_() : ServerStationHealth{};
    result.interlocking_state_known = health.known;
    result.interlocking_healthy = health.healthy;
    result.panel_fault = health.panel_fault;

    for (const auto& binding : tracks_) {
        // Diamond crossings are synthetic conflict-lock resources assembled
        // from the same physical spans as ordinary station sections. They
        // must participate in route exclusion, but are not separate track
        // circuits and must never create a second set of three PSB-2 lamps.
        if (binding.id.rfind("@diamond:", 0) == 0) continue;
        TrackCircuitView view;
        view.id = binding.id;
        view.label = binding.label.empty() ? binding.id : binding.label;
        view.state = circuit_state(binding);
        result.tracks.push_back(std::move(view));
    }

    for (const auto& binding : turnouts_) {
        TurnoutView view;
        view.id = binding.id;
        view.label = binding.id;
        view.actual = turnout_position(network_.junction(binding.junction), binding);
        const bool owned_here = std::any_of(locked_routes_.begin(), locked_routes_.end(),
            [&](const auto& route) {
                return std::find(route.second.junctions.begin(), route.second.junctions.end(),
                                 binding.junction) != route.second.junctions.end();
            });
        view.controllable = owned_here || !game_.junction_locked(binding.junction);
        result.turnouts.push_back(std::move(view));
    }

    for (const auto& binding : signal_bindings_) {
        SignalView view;
        view.id = binding.id;
        view.label = binding.label.empty() ? binding.id : binding.label;
        view.selectable_as_start = true;
        view.selectable_as_end = true;
        const auto unit = signals_.unit_of_item(binding.tdb_item);
        view.aspect = unit ? ec_aspect(signals_.unit_aspect(*unit)) : SignalAspect::unknown;
        result.signals.push_back(std::move(view));
    }

    if (!locked_routes_.empty()) result.locked_route_id = locked_routes_.begin()->first;
    for (const auto& [id, route] : locked_routes_) {
        (void)route;
        result.routes.push_back(RouteCandidate{});
        result.routes.back().id = id;
        result.routes.back().locked = true;
    }
    return result;
}

bool ServerStationControlPort::try_lock_route(
    const std::string& route_id,
    const std::vector<TurnoutRequirement>& requirements,
    const std::vector<std::string>& circuits) {
    if (route_id.empty()) return false;
    std::lock_guard<std::mutex> lock(mutex_);
    if (locked_routes_.contains(route_id)) return false;

    LockedRoute lock;
    for (const auto& id : circuits) {
        const auto* binding = track_binding(id);
        if (!binding || circuit_state(*binding) != TrackState::free) return false;
        const auto owner = circuit_owners_.find(id);
        if (owner != circuit_owners_.end() && owner->second != route_id) return false;
        lock.circuits.push_back(id);
    }

    for (const auto& requirement : requirements) {
        const auto* binding = turnout_binding(requirement.turnout_id);
        if (!binding || (requirement.required != TurnoutPosition::plus &&
                         requirement.required != TurnoutPosition::minus)) return false;
        if (game_.junction_locked(binding->junction)) return false;
        const auto* junction = network_.junction(binding->junction);
        if (!junction || junction->occupied || !junction->occupants.empty() ||
            !junction->reservations.empty()) return false;
        if (std::find(lock.junctions.begin(), lock.junctions.end(), binding->junction) ==
            lock.junctions.end()) lock.junctions.push_back(binding->junction);
    }

    std::vector<std::uint32_t> acquired;
    for (const auto node : lock.junctions) {
        std::string error;
        if (!game_.set_junction(node, std::nullopt, true, error)) {
            for (const auto held : acquired) {
                std::string ignored;
                (void)game_.set_junction(held, std::nullopt, false, ignored);
            }
            return false;
        }
        acquired.push_back(node);
    }
    for (const auto& id : lock.circuits) circuit_owners_[id] = route_id;
    locked_routes_.emplace(route_id, std::move(lock));
    return true;
}

bool ServerStationControlPort::command_turnout(const std::string& id, TurnoutPosition position) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto* binding = turnout_binding(id);
    if (!binding) return false;
    const auto owned = std::any_of(locked_routes_.begin(), locked_routes_.end(),
        [&](const auto& route) {
            return std::find(route.second.junctions.begin(), route.second.junctions.end(),
                             binding->junction) != route.second.junctions.end();
        });
    if (!owned) return false;
    std::optional<std::uint32_t> branch;
    if (position == TurnoutPosition::plus) branch = binding->plus_branch;
    else if (position == TurnoutPosition::minus) branch = binding->minus_branch;
    else return false;
    std::string error;
    return game_.set_junction(binding->junction, branch, std::nullopt, error);
}

bool ServerStationControlPort::command_signal(const std::string& id, SignalAspect aspect) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto* binding = signal_binding(id);
    const auto target = simulator_aspect(aspect);
    if (!binding || !target) return false;
    std::string error;
    return game_.set_signal(binding->tdb_item, *target, error);
}

bool ServerStationControlPort::route_circuits_free(const LockedRoute& route) const {
    for (const auto& id : route.circuits) {
        const auto* binding = track_binding(id);
        if (!binding || circuit_state(*binding) != TrackState::free) return false;
    }
    return true;
}

bool ServerStationControlPort::route_junctions_clear(const LockedRoute& route) const {
    for (const auto node : route.junctions) {
        const auto* junction = network_.junction(node);
        if (!junction || junction->occupied || !junction->occupants.empty() ||
            !junction->reservations.empty() || !junction->clearance.empty()) return false;
    }
    return true;
}

bool ServerStationControlPort::can_unlock_route(const std::string& route_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = locked_routes_.find(route_id);
    return it != locked_routes_.end() && route_circuits_free(it->second) &&
           route_junctions_clear(it->second);
}

bool ServerStationControlPort::unlock_route(const std::string& route_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = locked_routes_.find(route_id);
    if (it == locked_routes_.end() || !route_circuits_free(it->second) ||
        !route_junctions_clear(it->second)) return false;
    for (const auto node : it->second.junctions) {
        std::string error;
        if (!game_.set_junction(node, std::nullopt, false, error)) return false;
    }
    for (const auto& id : it->second.circuits) circuit_owners_.erase(id);
    locked_routes_.erase(it);
    return true;
}

} // namespace openrts::ec
