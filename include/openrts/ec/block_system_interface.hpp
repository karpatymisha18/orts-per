#pragma once
#include <cstdint>
#include <string>
namespace openrts::ec {
enum class ExternalBlockSystem : std::uint8_t { none, automatic_block, semi_automatic_block };
enum class ExternalPermissionState : std::uint8_t { not_required, permitted, denied, control_lost, unknown };
enum class BlockDirection : std::uint8_t { unknown, a_to_b, b_to_a };
struct ExternalBlockRequest {
    ExternalBlockSystem system = ExternalBlockSystem::none;
    std::string stretch_id;
    std::uint8_t track = 0;
    BlockDirection direction = BlockDirection::unknown;
};
struct ExternalBlockPermission {
    ExternalBlockSystem system = ExternalBlockSystem::none;
    ExternalPermissionState state = ExternalPermissionState::unknown;
    std::uint64_t revision = 0;
    std::string reason;
};
// Implemented by the AB/NAB adapter, never by EC. Missing or stale data is not permission.
class ExternalBlockPermissionProvider {
public:
    virtual ~ExternalBlockPermissionProvider() = default;
    [[nodiscard]] virtual ExternalBlockPermission query(const ExternalBlockRequest& request) const = 0;
};
[[nodiscard]] constexpr bool permission_granted(const ExternalBlockPermission& permission) noexcept {
    return permission.state == ExternalPermissionState::permitted ||
           permission.state == ExternalPermissionState::not_required;
}
} // namespace openrts::ec
