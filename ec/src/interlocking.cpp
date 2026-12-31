#include <openrts/ec/interlocking.hpp>

#include <algorithm>

namespace openrts::ec {
namespace {

const TurnoutView* find_turnout(const StationSnapshot& station, const std::string& id) {
    const auto it = std::find_if(station.turnouts.begin(), station.turnouts.end(),
        [&](const TurnoutView& value) { return value.id == id; });
    return it == station.turnouts.end() ? nullptr : &*it;
}

const TrackCircuitView* find_track(const StationSnapshot& station, const std::string& id) {
    const auto it = std::find_if(station.tracks.begin(), station.tracks.end(),
        [&](const TrackCircuitView& value) { return value.id == id; });
    return it == station.tracks.end() ? nullptr : &*it;
}

} // namespace

RouteEvaluation evaluate_route(const RouteCandidate& route, const StationSnapshot& station) {
    RouteEvaluation result;
    result.interlocking_known = station.interlocking_state_known;
    result.interlocking_healthy = station.interlocking_healthy && !station.panel_fault;
    result.route_unlocked = !route.locked;
    result.conflicts_clear = route.conflicts_clear;
    result.ec_dependencies_ok = route.ec_dependencies_ok;
    result.ab_permission_ok = route.ab_permission == AbPermission::not_required ||
        route.ab_permission == AbPermission::permitted;

    result.turnouts_correct = true;
    for (const auto& requirement : route.turnouts) {
        const auto* turnout = find_turnout(station, requirement.turnout_id);
        if (!turnout || !turnout->controllable || requirement.required == TurnoutPosition::unknown ||
            turnout->actual != requirement.required) {
            result.turnouts_correct = false;
            result.reasons.emplace_back("Стрілка не має потрібного фактичного положення або контролю.");
            break;
        }
    }

    result.track_circuits_free = true;
    for (const auto& id : route.track_circuits) {
        const auto* track = find_track(station, id);
        if (!track || track->state != TrackState::free) {
            result.track_circuits_free = false;
            result.reasons.emplace_back("Колійна ділянка зайнята або немає достовірного контролю.");
            break;
        }
    }

    if (!result.interlocking_known) result.reasons.emplace_back("Немає достовірного стану ЕЦ.");
    if (!result.interlocking_healthy) result.reasons.emplace_back("Несправність або втрата контролю ЕЦ.");
    if (!result.route_unlocked) result.reasons.emplace_back("Маршрут уже замкнений.");
    if (!result.conflicts_clear) result.reasons.emplace_back("Є конфліктний маршрут або заборона блокування.");
    if (!result.ec_dependencies_ok) result.reasons.emplace_back("Не виконані залежності ЕЦ.");
    if (!result.ab_permission_ok) result.reasons.emplace_back("Немає дозволу автоблокування АБ.");

    result.ready = result.reasons.empty();
    return result;
}

} // namespace openrts::ec
