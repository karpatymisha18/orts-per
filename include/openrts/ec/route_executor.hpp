#pragma once

#include <openrts/ec/block_system_interface.hpp>
#include <openrts/ec/psb2_panel.hpp>

#include <mutex>
#include <string>
#include <vector>

namespace openrts::ec {

// These operations are the EC's own station-side actuator boundary.
// Implementations must address the simulator's physical track/signals directly;
// they must not forward route execution to signalling::World or a block-system
// state machine.
class StationControlPort {
public:
    virtual ~StationControlPort() = default;

    [[nodiscard]] virtual StationSnapshot snapshot() const = 0;
    [[nodiscard]] virtual bool try_lock_route(
        const std::string& route_id,
        const std::vector<TurnoutRequirement>& turnouts,
        const std::vector<std::string>& track_circuits) = 0;
    [[nodiscard]] virtual bool command_turnout(
        const std::string& turnout_id, TurnoutPosition position) = 0;
    [[nodiscard]] virtual bool command_signal(
        const std::string& signal_id, SignalAspect aspect) = 0;
    [[nodiscard]] virtual bool can_unlock_route(const std::string& route_id) const = 0;
    [[nodiscard]] virtual bool unlock_route(const std::string& route_id) = 0;
};

enum class RouteExecutionState : std::uint8_t {
    idle,
    setting_turnouts,
    awaiting_control,
    established,
    blocked,
    cancel_pending,
    cancelled,
    rejected
};

struct RouteExecutionStatus {
    std::string route_id;
    RouteExecutionState state = RouteExecutionState::idle;
    bool route_locked = false;
    bool signal_open = false;
    std::uint64_t external_permission_revision = 0;
    std::string detail;
};

// Owns the EC route lifecycle. AB/NAB are consulted only through the external
// permission contract; they never execute or release a station route.
class RouteExecutor {
public:
    explicit RouteExecutor(StationControlPort& station) noexcept;
    RouteExecutor(const RouteExecutor&) = delete;
    RouteExecutor& operator=(const RouteExecutor&) = delete;

    [[nodiscard]] RouteExecutionStatus request(
        const RouteCandidate& route,
        const ExternalBlockRequest& external_request,
        const ExternalBlockPermissionProvider& permission_provider);

    [[nodiscard]] RouteExecutionStatus tick(
        const ExternalBlockPermissionProvider& permission_provider);

    // A blocked route is latched closed. Re-arming is an explicit operator action.
    [[nodiscard]] RouteExecutionStatus rearm(
        const ExternalBlockPermissionProvider& permission_provider);

    [[nodiscard]] RouteExecutionStatus cancel();

    [[nodiscard]] RouteExecutionStatus status() const;

private:
    [[nodiscard]] bool permission_ok(
        const ExternalBlockRequest& request,
        const ExternalBlockPermissionProvider& provider,
        ExternalBlockPermission& permission,
        std::string& reason) const;
    [[nodiscard]] bool local_path_safe(
        const RouteCandidate& route,
        const StationSnapshot& snapshot,
        std::string& reason) const;
    [[nodiscard]] bool turnouts_confirmed(
        const RouteCandidate& route,
        const StationSnapshot& snapshot) const;
    [[nodiscard]] bool tracks_free(
        const RouteCandidate& route,
        const StationSnapshot& snapshot) const;
    void close_signal_locked(const std::string& reason);

    StationControlPort& station_;
    mutable std::mutex mutex_;
    RouteCandidate active_route_;
    ExternalBlockRequest external_request_;
    RouteExecutionStatus status_;
};

} // namespace openrts::ec
