#pragma once
#include <openrts/ec/psb2_panel.hpp>
#include <openrts/ec/block_system_interface.hpp>
#include <string>
#include <vector>
namespace openrts::ec {
struct RouteEvaluation {
    bool ready = false;
    bool interlocking_known = false;
    bool interlocking_healthy = false;
    bool route_unlocked = false;
    bool conflicts_clear = false;
    bool ec_dependencies_ok = false;
    bool turnouts_correct = false;
    bool track_circuits_free = false;
    bool ab_permission_ok = true;
    bool external_permission_ok = true;
    std::vector<std::string> reasons;
};
[[nodiscard]] RouteEvaluation evaluate_route(const RouteCandidate& route, const StationSnapshot& station);
[[nodiscard]] RouteEvaluation evaluate_route(const RouteCandidate& route, const StationSnapshot& station,
                                              const ExternalBlockRequest& request,
                                              const ExternalBlockPermissionProvider& provider);
} // namespace openrts::ec
