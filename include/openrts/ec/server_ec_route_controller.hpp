#pragma once

#include <openrts/ec/server_station_control_port.hpp>
#include <openrts/ec/world_block_permission_provider.hpp>
#include <openrts/signalling/route_line.hpp>

#include <map>
#include <memory>
#include <string>
#include <vector>

namespace openrts::ec {

// Builds EC identifiers from the route's explicit TDB binding and owns one
// RouteExecutor per route. The station executor and block permission reader
// are separate objects with separate responsibilities.
class ServerEcRouteController {
public:
    ServerEcRouteController(server::GameServer& game, simulation::TrackNetwork& network,
                            simulation::SignalSystem& signals,
                            const signalling::RouteLine& line,
                            const signalling::World& block_state);
    ~ServerEcRouteController();
    ServerEcRouteController(const ServerEcRouteController&) = delete;
    ServerEcRouteController& operator=(const ServerEcRouteController&) = delete;

    [[nodiscard]] RouteExecutionStatus request(std::uint32_t route);
    [[nodiscard]] RouteExecutionStatus cancel(std::uint32_t route);
    void tick();
    [[nodiscard]] RouteExecutionStatus status(std::uint32_t route) const;
    [[nodiscard]] bool active() const;

private:
    struct Bindings {
        std::vector<ServerTurnoutBinding> turnouts;
        std::vector<ServerTrackCircuitBinding> tracks;
        std::vector<ServerSignalBinding> signals;
        std::vector<RouteCandidate> routes;
        std::vector<ExternalBlockRequest> external;
    };

    [[nodiscard]] static Bindings make_bindings(const signalling::RouteLine& line,
                                                const simulation::TrackNetwork& network);

    std::unique_ptr<ServerStationControlPort> station_;
    std::unique_ptr<WorldBlockPermissionProvider> permissions_;
    std::vector<RouteCandidate> routes_;
    std::vector<ExternalBlockRequest> external_;
    std::map<std::uint32_t, std::unique_ptr<RouteExecutor>> executors_;
};

} // namespace openrts::ec
