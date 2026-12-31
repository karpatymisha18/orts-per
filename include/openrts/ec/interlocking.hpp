#pragma once

#include <openrts/ec/psb2_panel.hpp>

#include <string>
#include <vector>

namespace openrts::ec {

// The EC's route decision is deliberately independent of НАБ relay state.
// AB is an external permission input; the EC consumes only its resolved state.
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
    std::vector<std::string> reasons;
};

[[nodiscard]] RouteEvaluation evaluate_route(const RouteCandidate& route, const StationSnapshot& station);

} // namespace openrts::ec
