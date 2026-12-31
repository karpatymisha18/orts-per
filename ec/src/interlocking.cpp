#include <openrts/ec/interlocking.hpp>
#include <algorithm>
namespace openrts::ec {
namespace {
const TurnoutView* find_turnout(const StationSnapshot& station, const std::string& id) {
    const auto it = std::find_if(station.turnouts.begin(), station.turnouts.end(), [&](const TurnoutView& v) { return v.id == id; });
    return it == station.turnouts.end() ? nullptr : &*it;
}
const TrackCircuitView* find_track(const StationSnapshot& station, const std::string& id) {
    const auto it = std::find_if(station.tracks.begin(), station.tracks.end(), [&](const TrackCircuitView& v) { return v.id == id; });
    return it == station.tracks.end() ? nullptr : &*it;
}
RouteEvaluation evaluate_local(const RouteCandidate& route, const StationSnapshot& station) {
    RouteEvaluation r;
    r.interlocking_known = station.interlocking_state_known;
    r.interlocking_healthy = station.interlocking_healthy && !station.panel_fault;
    r.route_unlocked = !route.locked;
    r.conflicts_clear = route.conflicts_clear;
    r.ec_dependencies_ok = route.ec_dependencies_ok;
    r.turnouts_correct = true;
    for (const auto& req : route.turnouts) {
        const auto* sw = find_turnout(station, req.turnout_id);
        if (!sw || !sw->controllable || req.required == TurnoutPosition::unknown || sw->actual != req.required) {
            r.turnouts_correct = false;
            r.reasons.emplace_back("Стрілка не має потрібного фактичного положення або контролю.");
            break;
        }
    }
    r.track_circuits_free = true;
    for (const auto& id : route.track_circuits) {
        const auto* track = find_track(station, id);
        if (!track || track->state != TrackState::free) {
            r.track_circuits_free = false;
            r.reasons.emplace_back("Колійна ділянка зайнята або немає достовірного контролю.");
            break;
        }
    }
    if (!r.interlocking_known) r.reasons.emplace_back("Немає достовірного стану ЕЦ.");
    if (!r.interlocking_healthy) r.reasons.emplace_back("Несправність або втрата контролю ЕЦ.");
    if (!r.route_unlocked) r.reasons.emplace_back("Маршрут уже замкнений.");
    if (!r.conflicts_clear) r.reasons.emplace_back("Є конфліктний маршрут або заборона блокування.");
    if (!r.ec_dependencies_ok) r.reasons.emplace_back("Не виконані залежності ЕЦ.");
    return r;
}
}
RouteEvaluation evaluate_route(const RouteCandidate& route, const StationSnapshot& station) {
    auto r = evaluate_local(route, station);
    r.ab_permission_ok = route.ab_permission == AbPermission::not_required || route.ab_permission == AbPermission::permitted;
    r.external_permission_ok = r.ab_permission_ok;
    if (!r.ab_permission_ok) r.reasons.emplace_back("Немає дозволу автоблокування АБ.");
    r.ready = r.reasons.empty();
    return r;
}
RouteEvaluation evaluate_route(const RouteCandidate& route, const StationSnapshot& station,
                               const ExternalBlockRequest& request, const ExternalBlockPermissionProvider& provider) {
    auto r = evaluate_local(route, station);
    const auto p = provider.query(request);
    const bool matching = p.system == request.system;
    r.external_permission_ok = matching && permission_granted(p);
    r.ab_permission_ok = r.external_permission_ok;
    if (!r.external_permission_ok) {
        switch (p.state) {
        case ExternalPermissionState::denied: r.reasons.emplace_back(p.reason.empty() ? "Зовнішня система блокування заборонила маршрут." : p.reason); break;
        case ExternalPermissionState::control_lost: r.reasons.emplace_back("Втрачено контроль зовнішньої системи блокування."); break;
        case ExternalPermissionState::unknown: r.reasons.emplace_back("Стан зовнішньої системи блокування невідомий."); break;
        case ExternalPermissionState::permitted:
        case ExternalPermissionState::not_required: r.reasons.emplace_back("Відповідь отримана не від тієї системи блокування."); break;
        }
    }
    r.ready = r.reasons.empty();
    return r;
}
} // namespace openrts::ec
