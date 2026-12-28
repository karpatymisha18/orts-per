#include <openrts/simulation/ponab.hpp>
#include <openrts/simulation/train.hpp>

#include <algorithm>
#include <cmath>
#include <utility>

namespace openrts::simulation {

std::vector<PonabUnitDescription> ponab_units_for_train(const Train& train) {
    std::vector<PonabUnitDescription> units;
    const auto& cars = train.cars();
    units.reserve(cars.size());
    for (std::size_t i = 0; i < cars.size(); ++i) {
        const auto& car = cars[i];
        if (!car.definition) return {};
        const auto& definition = *car.definition;
        const std::uint32_t axle_count =
            definition.engine && definition.engine->num_axles > 0
                ? definition.engine->num_axles
                : static_cast<std::uint32_t>(definition.wheels);
        if (axle_count == 0 || axle_count > 255) return {};
        const auto& label = definition.display_name.empty() ? definition.name : definition.display_name;
        if (label.empty()) return {};
        units.push_back({label, static_cast<std::uint8_t>(axle_count),
                         definition.engine.has_value(), static_cast<std::uint32_t>(i)});
    }
    return units;
}

PonabSystem::PonabSystem(PonabSettings settings) : settings_(settings) {
    settings_.min_speed_kmh = (std::max)(0.0, settings_.min_speed_kmh);
    settings_.max_speed_kmh = (std::max)(settings_.min_speed_kmh, settings_.max_speed_kmh);
    settings_.warning_temperature_c = (std::max)(0.0, settings_.warning_temperature_c);
    settings_.alarm1_temperature_c = (std::max)(settings_.warning_temperature_c, settings_.alarm1_temperature_c);
    settings_.alarm2_temperature_c = (std::max)(settings_.alarm1_temperature_c, settings_.alarm2_temperature_c);
    settings_.warning_signal_delta = (std::max)(0.0, settings_.warning_signal_delta);
    settings_.alarm_signal_delta = (std::max)(settings_.warning_signal_delta, settings_.alarm_signal_delta);
}

bool PonabSystem::begin_pass(const std::uint32_t train_number, const double speed_kmh,
                             std::vector<PonabUnitDescription> units) {
    if (active_ || train_number == 0 || units.empty() || !std::isfinite(speed_kmh)) return false;
    for (const auto& unit : units) {
        if (unit.axles == 0) return false;
    }
    train_number_ = train_number;
    speed_kmh_ = std::abs(speed_kmh);
    equipment_ok_ = true;
    units_.clear();
    units_.reserve(units.size());
    for (auto& unit : units) {
        UnitReadings readings;
        readings.description = std::move(unit);
        readings.axles.resize(readings.description.axles);
        units_.push_back(std::move(readings));
    }
    active_ = true;
    return true;
}

bool PonabSystem::begin_pass(const Train& train, const std::uint32_t train_number, const double speed_kmh) {
    auto units = ponab_units_for_train(train);
    return !units.empty() && begin_pass(train_number, speed_kmh, std::move(units));
}

bool PonabSystem::record_axle(const std::size_t unit, const std::size_t axle, const PonabAxleReading& reading) {
    if (!active_ || unit >= units_.size() || axle >= units_[unit].axles.size()) return false;
    if (!std::isfinite(reading.left_temperature_c) || !std::isfinite(reading.right_temperature_c) ||
        !std::isfinite(reading.left_signal) || !std::isfinite(reading.right_signal)) {
        equipment_ok_ = false;
        return false;
    }
    auto& target = units_[unit].axles[axle];
    if (target) return false;
    target = reading;
    return true;
}

PonabAlarm PonabSystem::classify(const double temperature, const double signal_delta) const noexcept {
    if (temperature >= settings_.alarm2_temperature_c || signal_delta >= settings_.alarm_signal_delta)
        return PonabAlarm::alarm2;
    if (temperature >= settings_.alarm1_temperature_c || signal_delta >= settings_.warning_signal_delta)
        return PonabAlarm::alarm1;
    if (temperature >= settings_.warning_temperature_c) return PonabAlarm::warning;
    return PonabAlarm::normal;
}

std::optional<PonabReport> PonabSystem::finish_pass() {
    if (!active_) return std::nullopt;
    PonabReport report;
    report.train_number = train_number_;
    report.speed_kmh = speed_kmh_;
    report.physical_units = units_.size();
    report.equipment_ok = equipment_ok_;
    report.valid = equipment_ok_ && speed_kmh_ >= settings_.min_speed_kmh &&
                   speed_kmh_ <= settings_.max_speed_kmh;
    for (const auto& unit : units_) {
        for (const auto& axle : unit.axles) {
            if (!axle) report.valid = false;
            else ++report.axles_checked;
        }
    }

    if (report.valid) {
        for (std::size_t u = 0; u < units_.size(); ++u) {
            const auto& readings = units_[u].axles;
            double left_sum = 0.0, right_sum = 0.0;
            for (const auto& reading : readings) {
                left_sum += reading->left_signal;
                right_sum += reading->right_signal;
            }
            const double left_baseline = left_sum / static_cast<double>(readings.size());
            const double right_baseline = right_sum / static_cast<double>(readings.size());
            for (std::size_t a = 0; a < readings.size(); ++a) {
                const auto& reading = *readings[a];
                const double left_delta = reading.left_signal - left_baseline;
                const double right_delta = reading.right_signal - right_baseline;
                const auto left_alarm = classify(reading.left_temperature_c, left_delta);
                const auto right_alarm = classify(reading.right_temperature_c, right_delta);
                report.axle_results.push_back({static_cast<std::uint32_t>(u + 1), static_cast<std::uint32_t>(a + 1),
                    units_[u].description.train_car_index, units_[u].description.name,
                    reading.left_temperature_c, reading.right_temperature_c, left_delta, right_delta,
                    left_alarm, right_alarm});
                if (left_alarm != PonabAlarm::normal) {
                    report.hot_boxes.push_back({static_cast<std::uint32_t>(u + 1),
                        static_cast<std::uint32_t>(a + 1), PonabSide::left,
                        reading.left_temperature_c, left_delta, left_alarm, units_[u].description.train_car_index});
                    report.highest_alarm = (std::max)(report.highest_alarm, left_alarm);
                }
                if (right_alarm != PonabAlarm::normal) {
                    report.hot_boxes.push_back({static_cast<std::uint32_t>(u + 1),
                        static_cast<std::uint32_t>(a + 1), PonabSide::right,
                        reading.right_temperature_c, right_delta, right_alarm, units_[u].description.train_car_index});
                    report.highest_alarm = (std::max)(report.highest_alarm, right_alarm);
                }
            }
        }
    }
    if (!report.equipment_ok) report.status = "Несправність апаратури";
    else if (!report.valid) report.status = "Недостовірний контроль";
    else if (report.highest_alarm == PonabAlarm::normal) report.status = "Норма";
    else if (report.highest_alarm == PonabAlarm::warning) report.status = "Тривога-0";
    else if (report.highest_alarm == PonabAlarm::alarm1) report.status = "Тривога-1";
    else report.status = "Тривога-2";

    active_ = false;
    units_.clear();
    return report;
}

} // namespace openrts::simulation
