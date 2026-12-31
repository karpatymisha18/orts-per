#include <openrts/ec/world_block_permission_provider.hpp>

#include <algorithm>
#include <string>
#include <utility>

namespace openrts::ec {
namespace {

ExternalBlockPermission answer(ExternalBlockSystem system, ExternalPermissionState state,
                               std::uint64_t revision, std::string reason = {}) {
    return {system, state, revision, std::move(reason)};
}

bool direction_matches(const BlockDirection requested, const std::int8_t actual) {
    if (requested == BlockDirection::a_to_b) return actual > 0;
    if (requested == BlockDirection::b_to_a) return actual < 0;
    return false;
}

bool section_free(const signalling::State& state, const signalling::SectionId id) {
    if (id == signalling::SectionId::none || signalling::ix(id) >= state.sections.size()) return false;
    return state.sections[signalling::ix(id)].occupancy == signalling::Occupancy::free &&
           !state.sections[signalling::ix(id)].blocked && !state.sections[signalling::ix(id)].closed;
}

} // namespace

ExternalBlockPermission WorldBlockPermissionProvider::query(const ExternalBlockRequest& request) const {
    switch (request.system) {
    case ExternalBlockSystem::automatic_block: return query_ab(request);
    case ExternalBlockSystem::semi_automatic_block: return query_nab(request);
    case ExternalBlockSystem::none:
        return answer(ExternalBlockSystem::none, ExternalPermissionState::not_required,
                      world_.state().epoch);
    }
    return answer(request.system, ExternalPermissionState::unknown, world_.state().epoch,
                  "Невідомий тип зовнішнього блокування.");
}

ExternalBlockPermission WorldBlockPermissionProvider::query_ab(const ExternalBlockRequest& request) const {
    const auto& infra = world_.infrastructure();
    const auto& state = world_.state();
    for (std::size_t si = 0; si < infra.stretches.size(); ++si) {
        const auto& stretch = infra.stretches[si];
        if (stretch.name != request.stretch_id) continue;
        if (request.track >= stretch.tracks.size() || si >= state.stretches.size() ||
            request.track >= state.stretches[si].size())
            return answer(request.system, ExternalPermissionState::unknown, state.epoch,
                          "Немає фактичного стану колії перегону АБ.");
        const auto& track = stretch.tracks[request.track];
        const auto& live = state.stretches[si][request.track];
        if (track.block_system != signalling::StretchBlockSystem::automatic ||
            track.automatic_signal_count == 0)
            return answer(request.system, ExternalPermissionState::unknown, state.epoch,
                          "Перегін не має підтвердженої конфігурації АБ.");
        if (!direction_matches(request.direction, live.dir))
            return answer(request.system, ExternalPermissionState::denied, state.epoch,
                          "Напрямок АБ не відповідає запитаному маршруту.");
        if (track.sections.empty())
            return answer(request.system, ExternalPermissionState::unknown, state.epoch,
                          "У АБ не прив'язані блокові ділянки.");
        const auto first = request.direction == BlockDirection::a_to_b
            ? track.sections.front() : track.sections.back();
        if (!section_free(state, first))
            return answer(request.system, ExternalPermissionState::denied, state.epoch,
                          "Перша блок-ділянка АБ зайнята, закрита або без контролю.");

        for (const auto signal_id : track.signals) {
            if (signal_id == signalling::SignalId::none || signalling::ix(signal_id) >= infra.signals.size() ||
                signalling::ix(signal_id) >= state.signals.size()) continue;
            const auto& signal = infra.at(signal_id);
            if (signal.kind != signalling::SignalKind::block || signal.dir != live.dir) continue;
            if (signalling::train_aspect(state.signals[signalling::ix(signal_id)].shown))
                return answer(request.system, ExternalPermissionState::permitted, state.epoch);
            return answer(request.system, ExternalPermissionState::denied, state.epoch,
                          "Блок-сигнал АБ не має дозволяючого показання.");
        }
        return answer(request.system, ExternalPermissionState::unknown, state.epoch,
                      "Не знайдено фактичного блок-сигналу АБ у потрібному напрямку.");
    }
    return answer(request.system, ExternalPermissionState::unknown, state.epoch,
                  "Перегін АБ не знайдений у схемі ЕЦ.");
}

ExternalBlockPermission WorldBlockPermissionProvider::query_nab(const ExternalBlockRequest& request) const {
    const auto& infra = world_.infrastructure();
    const auto& state = world_.state();
    for (std::size_t si = 0; si < infra.stretches.size(); ++si) {
        const auto& stretch = infra.stretches[si];
        if (stretch.name != request.stretch_id) continue;
        if (request.track >= stretch.tracks.size() || si >= state.stretches.size() ||
            request.track >= state.stretches[si].size())
            return answer(request.system, ExternalPermissionState::unknown, state.epoch,
                          "Немає фактичного стану колії перегону НАБ.");
        const auto& track = stretch.tracks[request.track];
        const auto& live = state.stretches[si][request.track];
        if (track.block_system != signalling::StretchBlockSystem::semi_automatic)
            return answer(request.system, ExternalPermissionState::unknown, state.epoch,
                          "Перегін не налаштований як НАБ.");
        if (request.direction == BlockDirection::unknown)
            return answer(request.system, ExternalPermissionState::unknown, state.epoch,
                          "Для НАБ не задано напрямок маршруту.");
        if (request.direction == BlockDirection::unknown)
            return answer(request.system, ExternalPermissionState::unknown, state.epoch,
                          "Для НАБ не задано напрямок маршруту.");
        const bool consent = request.direction == BlockDirection::a_to_b
            ? live.nab_consent_a_to_b : live.nab_consent_b_to_a;
        const bool already_departed = request.direction == BlockDirection::a_to_b
            ? live.nab_departed_a_to_b : live.nab_departed_b_to_a;
        if (!consent || already_departed)
            return answer(request.system, ExternalPermissionState::denied, state.epoch,
                          already_departed
                              ? "На перегоні вже діє відправлення НАБ у цьому напрямку."
                              : "Немає фактичної згоди сусідньої станції НАБ у потрібному напрямку.");
        if (track.sections.empty())
            return answer(request.system, ExternalPermissionState::unknown, state.epoch,
                          "У НАБ не прив'язані колійні ділянки перегону.");
        const auto first = request.direction == BlockDirection::a_to_b
            ? track.sections.front() : track.sections.back();
        if (!section_free(state, first))
            return answer(request.system, ExternalPermissionState::denied, state.epoch,
                          "Перша ділянка НАБ зайнята, закрита або без контролю.");
        return answer(request.system, ExternalPermissionState::permitted, state.epoch);
    }
    return answer(request.system, ExternalPermissionState::unknown, state.epoch,
                  "Перегін НАБ не знайдений у схемі ЕЦ.");
}

} // namespace openrts::ec
