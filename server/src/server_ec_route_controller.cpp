#include <openrts/ec/server_ec_route_controller.hpp>

#include <algorithm>
#include <array>
#include <set>
#include <string>
#include <utility>

namespace openrts::ec {
namespace {

std::string number_id(std::size_t value) { return std::to_string(value); }

std::uint32_t branch_for(const simulation::TrackNetwork& network, std::uint32_t junction,
                         std::uint32_t vector_node) {
    const auto* node = network.node(junction);
    if (!node || node->kind != formats::TrackNodeKind::junction) return 0xFFFFFFFFu;
    for (std::size_t pin = 1; pin < node->pins.size(); ++pin)
        if (node->pins[pin].node == vector_node) return static_cast<std::uint32_t>(pin - 1);
    return 0xFFFFFFFFu;
}

} // namespace

ServerEcRouteController::Bindings ServerEcRouteController::make_bindings(
    const signalling::RouteLine& line, const simulation::TrackNetwork& network) {
    Bindings result;
    const auto& infra = *line.infra;
    const auto& binding = line.binding;

    result.turnouts.reserve(infra.switches.size());
    for (std::size_t i = 0; i < infra.switches.size() && i < binding.switch_junction.size() &&
                            i < binding.switch_ways.size(); ++i) {
        const auto junction = binding.switch_junction[i];
        const auto plus = branch_for(network, junction, binding.switch_ways[i][0]);
        const auto minus = branch_for(network, junction, binding.switch_ways[i][1]);
        if (plus == 0xFFFFFFFFu || minus == 0xFFFFFFFFu) continue;
        result.turnouts.push_back({number_id(i), junction, plus, minus});
    }

    std::map<std::uint32_t, std::vector<ServerTrackSpan>> spans_by_edge;
    for (const auto& [node, spans] : binding.pieces)
        for (const auto& span : spans)
            if (span.edge < infra.edges.size())
                spans_by_edge[span.edge].push_back({node, std::min(span.from, span.to), std::max(span.from, span.to)});

    result.tracks.reserve(infra.sections.size() + infra.crossings.size());
    for (std::size_t si = 0; si < infra.sections.size(); ++si) {
        const auto& section = infra.sections[si];
        ServerTrackCircuitBinding circuit;
        circuit.id = section.key;
        circuit.label = section.name;
        for (const auto edge : section.edges) {
            const auto found = spans_by_edge.find(edge);
            if (found != spans_by_edge.end())
                circuit.spans.insert(circuit.spans.end(), found->second.begin(), found->second.end());
        }
        if (!circuit.spans.empty()) result.tracks.push_back(std::move(circuit));
    }

    // A diamond crossing is a shared conflict resource even though its two
    // physical sides are different sections. Reserve both sides as one EC
    // resource so opposing routes cannot be established simultaneously.
    for (std::size_t ci = 0; ci < infra.crossings.size(); ++ci) {
        ServerTrackCircuitBinding crossing;
        crossing.id = "@diamond:" + number_id(ci);
        crossing.label = "diamond crossing";
        for (const auto& side : infra.crossings[ci].sides)
            for (const auto edge : side) {
                const auto found = spans_by_edge.find(edge);
                if (found != spans_by_edge.end())
                    crossing.spans.insert(crossing.spans.end(), found->second.begin(), found->second.end());
            }
        if (!crossing.spans.empty()) result.tracks.push_back(std::move(crossing));
    }

    for (std::size_t si = 0; si < binding.signal_items.size(); ++si) {
        if (binding.signal_items[si].empty()) continue;
        result.signals.push_back({number_id(si), si < infra.signals.size() ? infra.signals[si].name : number_id(si),
                                  binding.signal_items[si].front()});
    }

    result.routes.reserve(infra.routes.size());
    result.external.reserve(infra.routes.size());
    for (std::size_t ri = 0; ri < infra.routes.size(); ++ri) {
        const auto& route = infra.routes[ri];
        RouteCandidate candidate;
        candidate.id = number_id(ri);
        candidate.label = route.name;
        candidate.start_signal = route.start == signalling::SignalId::none
            ? std::string{} : number_id(signalling::ix(route.start));
        candidate.end_signal = route.end_signal == signalling::SignalId::none
            ? (route.destination == signalling::SectionId::none ? "end:" + candidate.id
                                                                 : "track:" + infra.at(route.destination).key)
            : number_id(signalling::ix(route.end_signal));
        candidate.kind = route.kind == signalling::RouteKind::shunting
            ? RouteKind::shunting
            : route.cls == signalling::RouteClass::departure ? RouteKind::departure : RouteKind::arrival;
        // Until route-specific aspect calculation is bound to the signal
        // configuration, use caution for train routes and restricting for
        // shunting; never synthesize a green aspect.
        candidate.start_aspect = route.kind == signalling::RouteKind::shunting
            ? SignalAspect::white : SignalAspect::yellow;
        candidate.conflicts_clear = true;
        candidate.ec_dependencies_ok = !candidate.start_signal.empty() &&
            std::any_of(result.signals.begin(), result.signals.end(),
                [&](const ServerSignalBinding& s) { return s.id == candidate.start_signal; });

        for (const auto& setting : route.switches) {
            if (setting.sw == signalling::SwitchId::none) { candidate.ec_dependencies_ok = false; continue; }
            const auto id = number_id(signalling::ix(setting.sw));
            const auto found = std::find_if(result.turnouts.begin(), result.turnouts.end(),
                [&](const ServerTurnoutBinding& value) { return value.id == id; });
            if (found == result.turnouts.end()) { candidate.ec_dependencies_ok = false; continue; }
            candidate.turnouts.push_back({id, setting.minus ? TurnoutPosition::minus : TurnoutPosition::plus});
        }

        std::set<std::string> circuit_ids;
        for (const auto section_id : route.sections) {
            if (section_id == signalling::SectionId::none) { candidate.ec_dependencies_ok = false; continue; }
            const auto& section = infra.at(section_id);
            const auto found = std::find_if(result.tracks.begin(), result.tracks.end(),
                [&](const ServerTrackCircuitBinding& value) { return value.id == section.key; });
            if (found == result.tracks.end()) candidate.ec_dependencies_ok = false;
            else circuit_ids.insert(section.key);
        }
        for (std::size_t ci = 0; ci < infra.crossings.size(); ++ci) {
            bool uses_crossing = false;
            for (const auto edge : route.path) {
                if (edge >= infra.edges.size()) continue;
                for (const auto& side : infra.crossings[ci].sides)
                    if (std::find(side.begin(), side.end(), edge) != side.end()) uses_crossing = true;
            }
            if (uses_crossing) {
                const auto id = "@diamond:" + number_id(ci);
                if (std::any_of(result.tracks.begin(), result.tracks.end(),
                    [&](const ServerTrackCircuitBinding& value) { return value.id == id; }))
                    circuit_ids.insert(id);
                else candidate.ec_dependencies_ok = false;
            }
        }
        candidate.track_circuits.assign(circuit_ids.begin(), circuit_ids.end());
        if (candidate.track_circuits.empty()) candidate.ec_dependencies_ok = false;

        ExternalBlockRequest external;
        if (route.cls == signalling::RouteClass::departure && route.stretch != signalling::StretchId::none &&
            signalling::ix(route.stretch) < infra.stretches.size() &&
            route.stretch_track < infra.at(route.stretch).tracks.size()) {
            const auto& track = infra.at(route.stretch).tracks[route.stretch_track];
            external.stretch_id = infra.at(route.stretch).name;
            external.track = route.stretch_track;
            external.direction = route.dir > 0 ? BlockDirection::a_to_b : BlockDirection::b_to_a;
            if (track.block_system == signalling::StretchBlockSystem::automatic)
                external.system = ExternalBlockSystem::automatic_block;
            else if (track.block_system == signalling::StretchBlockSystem::semi_automatic)
                external.system = ExternalBlockSystem::semi_automatic_block;
            else
                candidate.ec_dependencies_ok = false;
        }
        result.routes.push_back(std::move(candidate));
        result.external.push_back(std::move(external));
    }
    return result;
}

ServerEcRouteController::ServerEcRouteController(
    server::GameServer& game, simulation::TrackNetwork& network, simulation::SignalSystem& signals,
    const signalling::RouteLine& line, const signalling::World& block_state) {
    auto bindings = make_bindings(line, network);
    routes_ = std::move(bindings.routes);
    external_ = std::move(bindings.external);
    station_ = std::make_unique<ServerStationControlPort>(
        game, network, signals, std::move(bindings.turnouts), std::move(bindings.tracks),
        std::move(bindings.signals), [&signals] {
            // This is simulator-side software health, not a claim about external relay hardware.
            const bool available = signals.unit_count() != 0;
            return ServerStationHealth{available, available, !available};
        });
    permissions_ = std::make_unique<WorldBlockPermissionProvider>(block_state);
}

ServerEcRouteController::~ServerEcRouteController() = default;

RouteExecutionStatus ServerEcRouteController::request(const std::uint32_t route) {
    if (route >= routes_.size() || route >= external_.size())
        return {{}, RouteExecutionState::rejected, false, false, 0, "Невідомий маршрут ЕЦ."};
    auto& executor = executors_[route];
    if (!executor) executor = std::make_unique<RouteExecutor>(*station_);
    return executor->request(routes_[route], external_[route], *permissions_);
}

RouteExecutionStatus ServerEcRouteController::cancel(const std::uint32_t route) {
    const auto it = executors_.find(route);
    if (it == executors_.end())
        return {{}, RouteExecutionState::rejected, false, false, 0, "Маршрут ЕЦ не був встановлений."};
    return it->second->cancel();
}

void ServerEcRouteController::tick() {
    for (auto& [route, executor] : executors_) {
        (void)route;
        (void)executor->tick(*permissions_);
    }
}

RouteExecutionStatus ServerEcRouteController::status(const std::uint32_t route) const {
    const auto it = executors_.find(route);
    return it == executors_.end() ? RouteExecutionStatus{} : it->second->status();
}

bool ServerEcRouteController::active() const {
    for (const auto& [route, executor] : executors_) {
        (void)route;
        const auto state = executor->status().state;
        if (state == RouteExecutionState::setting_turnouts || state == RouteExecutionState::awaiting_control ||
            state == RouteExecutionState::established || state == RouteExecutionState::blocked ||
            state == RouteExecutionState::cancel_pending) return true;
    }
    return false;
}

} // namespace openrts::ec
