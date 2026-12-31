#include <openrts/ec/interlocking.hpp>

#include <cstdio>
#include <string>

namespace {
int failures = 0;

void check(bool condition, const char* message) {
    if (condition) return;
    std::fprintf(stderr, "FAIL: %s\n", message);
    ++failures;
}

openrts::ec::StationSnapshot station() {
    using namespace openrts::ec;
    StationSnapshot value;
    value.interlocking_state_known = true;
    value.interlocking_healthy = true;
    value.turnouts.push_back({"5", "5", TurnoutPosition::plus, 0, 0, {}, {}, {}, false, true});
    value.tracks.push_back({"I/1", "I/1", TrackState::free});
    return value;
}

openrts::ec::RouteCandidate route() {
    using namespace openrts::ec;
    RouteCandidate value;
    value.id = "route-1";
    value.turnouts.push_back({"5", TurnoutPosition::plus});
    value.track_circuits.push_back("I/1");
    value.conflicts_clear = true;
    value.ec_dependencies_ok = true;
    return value;
}
} // namespace

int main() {
    using namespace openrts::ec;

    auto live = station();
    auto candidate = route();
    check(evaluate_route(candidate, live).ready, "free path and confirmed turnout make route ready");

    live.turnouts[0].actual = TurnoutPosition::minus;
    check(!evaluate_route(candidate, live).ready, "wrong actual turnout position prevents readiness");

    live = station();
    live.tracks[0].state = TrackState::unknown;
    check(!evaluate_route(candidate, live).ready, "unknown track circuit is not treated as free");

    live = station();
    candidate = route();
    candidate.ab_permission = AbPermission::unknown;
    check(!evaluate_route(candidate, live).ready, "unknown AB permission prevents readiness");
    candidate.ab_permission = AbPermission::denied;
    check(!evaluate_route(candidate, live).ready, "denied AB permission prevents readiness");
    candidate.ab_permission = AbPermission::permitted;
    check(evaluate_route(candidate, live).ready, "positive AB permission satisfies the external dependency");

    live = station();
    candidate = route();
    candidate.locked = true;
    check(!evaluate_route(candidate, live).ready, "already locked route is not ready for a new request");

    live = station();
    live.interlocking_healthy = false;
    check(!evaluate_route(route(), live).ready, "unhealthy interlocking prevents readiness");

    return failures == 0 ? 0 : 1;
}
