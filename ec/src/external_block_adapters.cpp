#include <openrts/ec/ab_permission_adapter.hpp>
#include <openrts/ec/nab_permission_adapter.hpp>

namespace openrts::ec {

ExternalBlockPermission AbPermissionAdapter::query(const ExternalBlockRequest& request) const {
    if (request.system != ExternalBlockSystem::automatic_block) {
        return {ExternalBlockSystem::automatic_block, ExternalPermissionState::denied, 0,
                "Адаптер АБ відхилив запит, адресований іншій системі."};
    }
    auto result = source_.query_ab(request.stretch_id, request.track, request.direction);
    result.system = ExternalBlockSystem::automatic_block;
    return result;
}

ExternalBlockPermission NabPermissionAdapter::query(const ExternalBlockRequest& request) const {
    if (request.system != ExternalBlockSystem::semi_automatic_block) {
        return {ExternalBlockSystem::semi_automatic_block, ExternalPermissionState::denied, 0,
                "Адаптер НАБ відхилив запит, адресований іншій системі."};
    }
    auto result = source_.query_nab(request.stretch_id, request.track, request.direction);
    result.system = ExternalBlockSystem::semi_automatic_block;
    return result;
}

} // namespace openrts::ec
