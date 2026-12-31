#pragma once

#include <openrts/ec/block_system_interface.hpp>
#include <openrts/signalling/world.hpp>

namespace openrts::ec {

// Read-only bridge to the signalling world's published field state.
// It never submits commands and never changes AB/NAB relays.
class WorldBlockPermissionProvider final : public ExternalBlockPermissionProvider {
public:
    explicit WorldBlockPermissionProvider(const signalling::World& world) noexcept : world_(world) {}
    [[nodiscard]] ExternalBlockPermission query(const ExternalBlockRequest& request) const override;

private:
    [[nodiscard]] ExternalBlockPermission query_ab(const ExternalBlockRequest& request) const;
    [[nodiscard]] ExternalBlockPermission query_nab(const ExternalBlockRequest& request) const;
    const signalling::World& world_;
};

} // namespace openrts::ec
