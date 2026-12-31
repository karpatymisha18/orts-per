#pragma once

#include <openrts/ec/route_executor.hpp>
#include <openrts/server/game_server.hpp>
#include <openrts/simulation/signals.hpp>
#include <openrts/simulation/track_network.hpp>

#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace openrts::ec {

// Explicit bindings keep EC identifiers independent of TDB node/item numbers.
// Track-circuit spans are measured in metres along the vector node.
struct ServerTurnoutBinding {
    std::string id;
    std::uint32_t junction = 0;
    std::uint32_t plus_branch = 0;
    std::uint32_t minus_branch = 0;
};

struct ServerTrackSpan {
    std::uint32_t node = 0;
    double low = 0.0;
    double high = 0.0;
};

struct ServerTrackCircuitBinding {
    std::string id;
    std::string label;
    std::vector<ServerTrackSpan> spans;
};

struct ServerSignalBinding {
    std::string id;
    std::string label;
    std::uint32_t tdb_item = 0;
};

// A health probe must report the actual EC/panel health. The adapter deliberately
// fails closed when no probe is supplied; mere availability of GameServer is
// not proof that the interlocking is healthy.
struct ServerStationHealth {
    bool known = false;
    bool healthy = false;
    bool panel_fault = true;
};

using ServerStationHealthProbe = std::function<ServerStationHealth()>;

class ServerStationControlPort final : public StationControlPort {
public:
    ServerStationControlPort(
        server::GameServer& game,
        simulation::TrackNetwork& network,
        simulation::SignalSystem& signals,
        std::vector<ServerTurnoutBinding> turnouts,
        std::vector<ServerTrackCircuitBinding> tracks,
        std::vector<ServerSignalBinding> signal_bindings,
        ServerStationHealthProbe health_probe);

    [[nodiscard]] StationSnapshot snapshot() const override;
    [[nodiscard]] bool try_lock_route(
        const std::string& route_id,
        const std::vector<TurnoutRequirement>& turnouts,
        const std::vector<std::string>& track_circuits) override;
    [[nodiscard]] bool command_turnout(
        const std::string& turnout_id, TurnoutPosition position) override;
    [[nodiscard]] bool command_signal(
        const std::string& signal_id, SignalAspect aspect) override;
    [[nodiscard]] bool can_unlock_route(const std::string& route_id) const override;
    [[nodiscard]] bool unlock_route(const std::string& route_id) override;

private:
    struct LockedRoute {
        std::vector<std::uint32_t> junctions;
        std::vector<std::string> circuits;
    };

    [[nodiscard]] const ServerTurnoutBinding* turnout_binding(const std::string& id) const;
    [[nodiscard]] const ServerTrackCircuitBinding* track_binding(const std::string& id) const;
    [[nodiscard]] const ServerSignalBinding* signal_binding(const std::string& id) const;
    [[nodiscard]] TrackState circuit_state(const ServerTrackCircuitBinding& binding) const;
    [[nodiscard]] bool route_circuits_free(const LockedRoute& route) const;
    [[nodiscard]] bool route_junctions_clear(const LockedRoute& route) const;

    server::GameServer& game_;
    simulation::TrackNetwork& network_;
    simulation::SignalSystem& signals_;
    std::vector<ServerTurnoutBinding> turnouts_;
    std::vector<ServerTrackCircuitBinding> tracks_;
    std::vector<ServerSignalBinding> signal_bindings_;
    ServerStationHealthProbe health_probe_;
    mutable std::mutex mutex_;
    std::map<std::string, LockedRoute> locked_routes_;
    std::map<std::string, std::string> circuit_owners_;
};

} // namespace openrts::ec
