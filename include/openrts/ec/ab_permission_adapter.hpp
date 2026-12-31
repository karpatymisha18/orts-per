#pragma once

#include <openrts/ec/block_system_interface.hpp>

namespace openrts::ec {

// AB publishes only its own stretch/track permission. The EC cannot issue
// consent, change direction, or mutate the AB state machine through this API.
class AbPermissionSource {
public:
    virtual ~AbPermissionSource() = default;
    [[nodiscard]] virtual ExternalBlockPermission query_ab(
        const std::string& stretch_id, std::uint8_t track, BlockDirection direction) const = 0;
};

class AbPermissionAdapter final : public ExternalBlockPermissionProvider {
public:
    explicit AbPermissionAdapter(const AbPermissionSource& source) noexcept : source_(source) {}
    [[nodiscard]] ExternalBlockPermission query(
        const ExternalBlockRequest& request) const override;
private:
    const AbPermissionSource& source_;
};

} // namespace openrts::ec
