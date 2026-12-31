#pragma once

#include <openrts/ec/block_system_interface.hpp>

namespace openrts::ec {

// NAB publishes the result of its own relay/consent sequence. EC cannot
// create/cancel consent, set a departure permission, or alter NAB relays.
class NabPermissionSource {
public:
    virtual ~NabPermissionSource() = default;
    [[nodiscard]] virtual ExternalBlockPermission query_nab(
        const std::string& stretch_id, std::uint8_t track, BlockDirection direction) const = 0;
};

class NabPermissionAdapter final : public ExternalBlockPermissionProvider {
public:
    explicit NabPermissionAdapter(const NabPermissionSource& source) noexcept : source_(source) {}
    [[nodiscard]] ExternalBlockPermission query(
        const ExternalBlockRequest& request) const override;
private:
    const NabPermissionSource& source_;
};

} // namespace openrts::ec
