#pragma once

#include <openrts/ec/ab_permission_adapter.hpp>
#include <openrts/ec/nab_permission_adapter.hpp>

#include <functional>
#include <string>
#include <utility>

namespace openrts::ec {

// Bind these callbacks to read-only snapshots of the existing AB and NAB
// state machines. They must not submit commands or mutate either system.
// Empty callbacks and exceptions are converted to control_lost/unknown.
using AbPermissionReader = std::function<ExternalBlockPermission(
    const std::string& stretch_id, std::uint8_t track, BlockDirection direction)>;
using NabPermissionReader = std::function<ExternalBlockPermission(
    const std::string& stretch_id, std::uint8_t track, BlockDirection direction)>;

class CallbackAbPermissionSource final : public AbPermissionSource {
public:
    explicit CallbackAbPermissionSource(AbPermissionReader reader)
        : reader_(std::move(reader)) {}
    [[nodiscard]] ExternalBlockPermission query_ab(
        const std::string& stretch_id, std::uint8_t track, BlockDirection direction) const override {
        if (!reader_) return {ExternalBlockSystem::automatic_block,
                              ExternalPermissionState::control_lost, 0,
                              "Джерело стану АБ не підключене."};
        try {
            auto value = reader_(stretch_id, track, direction);
            if (value.system != ExternalBlockSystem::automatic_block)
                return {ExternalBlockSystem::automatic_block, ExternalPermissionState::unknown,
                        value.revision, "Джерело повернуло не систему АБ."};
            return value;
        } catch (...) {
            return {ExternalBlockSystem::automatic_block, ExternalPermissionState::control_lost, 0,
                    "Помилка читання стану АБ."};
        }
    }
private:
    AbPermissionReader reader_;
};

class CallbackNabPermissionSource final : public NabPermissionSource {
public:
    explicit CallbackNabPermissionSource(NabPermissionReader reader)
        : reader_(std::move(reader)) {}
    [[nodiscard]] ExternalBlockPermission query_nab(
        const std::string& stretch_id, std::uint8_t track, BlockDirection direction) const override {
        if (!reader_) return {ExternalBlockSystem::semi_automatic_block,
                              ExternalPermissionState::control_lost, 0,
                              "Джерело стану НАБ не підключене."};
        try {
            auto value = reader_(stretch_id, track, direction);
            if (value.system != ExternalBlockSystem::semi_automatic_block)
                return {ExternalBlockSystem::semi_automatic_block, ExternalPermissionState::unknown,
                        value.revision, "Джерело повернуло не систему НАБ."};
            return value;
        } catch (...) {
            return {ExternalBlockSystem::semi_automatic_block, ExternalPermissionState::control_lost, 0,
                    "Помилка читання стану НАБ."};
        }
    }
private:
    NabPermissionReader reader_;
};

} // namespace openrts::ec
