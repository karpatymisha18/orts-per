#include <openrts/ec/route_executor.hpp>

#include <algorithm>
#include <utility>

namespace openrts::ec {
namespace {

bool active(RouteExecutionState state) {
    return state == RouteExecutionState::setting_turnouts ||
           state == RouteExecutionState::awaiting_control ||
           state == RouteExecutionState::established ||
           state == RouteExecutionState::blocked ||
           state == RouteExecutionState::cancel_pending;
}

const TurnoutView* turnout_by_id(const StationSnapshot& snapshot, const std::string& id) {
    const auto it = std::find_if(snapshot.turnouts.begin(), snapshot.turnouts.end(),
        [&](const TurnoutView& value) { return value.id == id; });
    return it == snapshot.turnouts.end() ? nullptr : &*it;
}

const TrackCircuitView* track_by_id(const StationSnapshot& snapshot, const std::string& id) {
    const auto it = std::find_if(snapshot.tracks.begin(), snapshot.tracks.end(),
        [&](const TrackCircuitView& value) { return value.id == id; });
    return it == snapshot.tracks.end() ? nullptr : &*it;
}

} // namespace

RouteExecutor::RouteExecutor(StationControlPort& station) noexcept : station_(station) {}

bool RouteExecutor::permission_ok(const ExternalBlockRequest& request,
                                  const ExternalBlockPermissionProvider& provider,
                                  ExternalBlockPermission& permission,
                                  std::string& reason) const {
    permission = provider.query(request);
    if (permission.system != request.system) {
        reason = "Невідповідність джерела дозволу АБ/НАБ.";
        return false;
    }
    switch (permission.state) {
    case ExternalPermissionState::permitted:
    case ExternalPermissionState::not_required:
        return true;
    case ExternalPermissionState::denied:
        reason = permission.reason.empty() ? "Зовнішня система блокування заборонила маршрут." : permission.reason;
        return false;
    case ExternalPermissionState::control_lost:
        reason = "Втрачено контроль зовнішньої системи блокування.";
        return false;
    case ExternalPermissionState::unknown:
        reason = "Стан зовнішньої системи блокування невідомий.";
        return false;
    }
    reason = "Недопустимий стан зовнішнього дозволу.";
    return false;
}

bool RouteExecutor::local_path_safe(const RouteCandidate& route,
                                    const StationSnapshot& snapshot,
                                    std::string& reason) const {
    if (route.id.empty() || route.start_signal.empty() || route.end_signal.empty() ||
        route.start_aspect == SignalAspect::unknown || route.start_aspect == SignalAspect::red ||
        route.start_aspect == SignalAspect::dark) {
        reason = "Маршрут не має повного ідентифікатора або меж.";
        return false;
    }
    if (!snapshot.interlocking_state_known || !snapshot.interlocking_healthy || snapshot.panel_fault) {
        reason = "Немає достовірного та справного контролю ЕЦ.";
        return false;
    }
    if (route.locked) {
        reason = "Маршрут або його конфлікт уже замкнений.";
        return false;
    }
    if (route.track_circuits.empty()) {
        reason = "Маршрут не має повного прив'язування колійних ділянок.";
        return false;
    }
    if (!route.conflicts_clear || !route.ec_dependencies_ok) {
        reason = "Є конфлікт або не виконані залежності ЕЦ.";
        return false;
    }
    for (const auto& id : route.track_circuits) {
        const auto* track = track_by_id(snapshot, id);
        if (!track || track->state != TrackState::free) {
            reason = "Колійна ділянка зайнята або контроль її стану втрачений.";
            return false;
        }
    }
    for (const auto& requirement : route.turnouts) {
        const auto* turnout = turnout_by_id(snapshot, requirement.turnout_id);
        if (!turnout || !turnout->controllable ||
            requirement.required == TurnoutPosition::unknown ||
            turnout->actual == TurnoutPosition::fault ||
            turnout->actual == TurnoutPosition::moving) {
            reason = "Стрілка несправна, неконтрольована або недоступна для переведення.";
            return false;
        }
    }
    return true;
}

bool RouteExecutor::turnouts_confirmed(const RouteCandidate& route,
                                       const StationSnapshot& snapshot) const {
    for (const auto& requirement : route.turnouts) {
        const auto* turnout = turnout_by_id(snapshot, requirement.turnout_id);
        if (!turnout || !turnout->controllable || turnout->actual != requirement.required) return false;
    }
    return true;
}

bool RouteExecutor::tracks_free(const RouteCandidate& route,
                                const StationSnapshot& snapshot) const {
    for (const auto& id : route.track_circuits) {
        const auto* track = track_by_id(snapshot, id);
        if (!track || track->state != TrackState::free) return false;
    }
    return true;
}

void RouteExecutor::close_signal_locked(const std::string& reason) {
    if (!active_route_.start_signal.empty()) {
        (void)station_.command_signal(active_route_.start_signal, SignalAspect::red);
    }
    status_.signal_open = false;
    status_.detail = reason;
}

RouteExecutionStatus RouteExecutor::request(
    const RouteCandidate& route,
    const ExternalBlockRequest& external_request,
    const ExternalBlockPermissionProvider& permission_provider) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (active(status_.state)) {
        auto rejected = status_;
        rejected.state = RouteExecutionState::rejected;
        rejected.detail = "Інший маршрут ЕЦ ще не скасований або не розімкнений.";
        return rejected;
    }

    const auto snapshot = station_.snapshot();
    std::string reason;
    if (!local_path_safe(route, snapshot, reason)) {
        status_ = {route.id, RouteExecutionState::rejected, false, false, 0, reason};
        return status_;
    }

    ExternalBlockPermission permission;
    if (!permission_ok(external_request, permission_provider, permission, reason)) {
        status_ = {route.id, RouteExecutionState::rejected, false, false, permission.revision, reason};
        return status_;
    }

    if (!station_.try_lock_route(route.id, route.turnouts, route.track_circuits)) {
        status_ = {route.id, RouteExecutionState::rejected, false, false, permission.revision,
                   "ЕЦ не змогла атомарно замкнути маршрут, стрілки та секції."};
        return status_;
    }

    active_route_ = route;
    external_request_ = external_request;
    status_ = {route.id, RouteExecutionState::setting_turnouts, true, false,
               permission.revision, "Маршрут замкнений; виконується встановлення стрілок."};

    for (const auto& requirement : active_route_.turnouts) {
        const auto* turnout = turnout_by_id(snapshot, requirement.turnout_id);
        if (turnout && turnout->actual == requirement.required) continue;
        if (!station_.command_turnout(requirement.turnout_id, requirement.required)) {
            close_signal_locked("Не вдалося подати команду переведення стрілки; маршрут залишено замкненим.");
            status_.state = RouteExecutionState::blocked;
            return status_;
        }
    }
    status_.state = RouteExecutionState::awaiting_control;
    status_.detail = "Очікується фактичний контроль положення стрілок.";
    return status_;
}

RouteExecutionStatus RouteExecutor::tick(
    const ExternalBlockPermissionProvider& permission_provider) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!active(status_.state)) return status_;

    if (status_.state == RouteExecutionState::cancel_pending) {
        if (station_.can_unlock_route(active_route_.id) && station_.unlock_route(active_route_.id)) {
            status_.route_locked = false;
            status_.state = RouteExecutionState::cancelled;
            status_.detail = "Після звільнення секцій маршрут безпечно розімкнений.";
            active_route_ = {};
            external_request_ = {};
        } else {
            status_.signal_open = false;
            status_.detail = "Сигнал залишається закритим; очікується безпечне розмикання маршруту.";
        }
        return status_;
    }

    const auto snapshot = station_.snapshot();
    std::string reason;
    ExternalBlockPermission permission;
    if (!permission_ok(external_request_, permission_provider, permission, reason)) {
        close_signal_locked(reason);
        status_.external_permission_revision = permission.revision;
        status_.state = RouteExecutionState::blocked;
        return status_;
    }
    status_.external_permission_revision = permission.revision;

    // A loss of control latches the signal closed. Restoring the external
    // permission or a track indication alone must never reopen it.
    if (status_.state == RouteExecutionState::blocked) {
        status_.signal_open = false;
        return status_;
    }

    if (!snapshot.interlocking_state_known || !snapshot.interlocking_healthy || snapshot.panel_fault) {
        close_signal_locked("Втрачено достовірний контроль або справність ЕЦ.");
        status_.state = RouteExecutionState::blocked;
        return status_;
    }
    if (!tracks_free(active_route_, snapshot)) {
        close_signal_locked("Зайнята або неконтрольована секція маршруту; сигнал закрито.");
        status_.state = RouteExecutionState::blocked;
        return status_;
    }
    if (!active_route_.conflicts_clear || !active_route_.ec_dependencies_ok) {
        close_signal_locked("Порушено маршрутні залежності або з'явився конфлікт.");
        status_.state = RouteExecutionState::blocked;
        return status_;
    }
    if (!turnouts_confirmed(active_route_, snapshot)) {
        close_signal_locked("Немає фактичного контролю всіх стрілок у потрібному положенні.");
        status_.state = RouteExecutionState::awaiting_control;
        return status_;
    }

    if (!station_.command_signal(active_route_.start_signal, active_route_.start_aspect)) {
        close_signal_locked("Виконавчий пристрій не підтвердив відкриття сигналу.");
        status_.state = RouteExecutionState::blocked;
        return status_;
    }
    status_.signal_open = true;
    status_.state = RouteExecutionState::established;
    status_.detail = "Маршрут замкнений; стрілки та секції підтверджені; сигнал відкритий.";
    return status_;
}

RouteExecutionStatus RouteExecutor::rearm(
    const ExternalBlockPermissionProvider& permission_provider) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (status_.state != RouteExecutionState::blocked) return status_;

    const auto snapshot = station_.snapshot();
    std::string reason;
    if (!local_path_safe(active_route_, snapshot, reason)) {
        status_.detail = reason;
        return status_;
    }
    ExternalBlockPermission permission;
    if (!permission_ok(external_request_, permission_provider, permission, reason)) {
        status_.external_permission_revision = permission.revision;
        status_.detail = reason;
        return status_;
    }
    status_.external_permission_revision = permission.revision;
    status_.state = RouteExecutionState::awaiting_control;
    status_.signal_open = false;
    status_.detail = "ЕЦ повторно озброєна оператором; очікується контроль стрілок перед відкриттям сигналу.";
    return status_;
}

RouteExecutionStatus RouteExecutor::cancel() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!active(status_.state)) return status_;

    close_signal_locked("Сигнал закрито; перевіряється безпечність розмикання маршруту.");
    if (!station_.can_unlock_route(active_route_.id)) {
        status_.state = RouteExecutionState::cancel_pending;
        status_.detail = "Маршрут залишається замкненим до звільнення контрольованих секцій.";
        return status_;
    }
    if (!station_.unlock_route(active_route_.id)) {
        status_.state = RouteExecutionState::cancel_pending;
        status_.detail = "ЕЦ не підтвердила розмикання; замикання збережено.";
        return status_;
    }
    status_.route_locked = false;
    status_.state = RouteExecutionState::cancelled;
    status_.detail = "Сигнал закрито, маршрут безпечно розімкнений.";
    active_route_ = {};
    external_request_ = {};
    return status_;
}

RouteExecutionStatus RouteExecutor::status() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return status_;
}

} // namespace openrts::ec
