#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace openrts::simulation {

class Train;

// A deterministic, train-pass model of the original ПОНАБ-3. The physical
// sensor electronics are represented by axle readings; the report keeps the
// physical-unit numbering (locomotive sections included) separate from cars.
enum class PonabAlarm : std::uint8_t { normal = 0, warning = 1, alarm1 = 2, alarm2 = 3 };
enum class PonabSide : std::uint8_t { left = 0, right = 1 };

struct PonabSettings {
    double min_speed_kmh = 5.0;
    double max_speed_kmh = 160.0;
    double warning_temperature_c = 60.0;
    double alarm1_temperature_c = 85.0;
    double alarm2_temperature_c = 120.0;
    // Relative signal excess over the same side's train baseline, in
    // instrument units. Kept configurable: ПОНАБ-3 is not an absolute
    // thermometer and its recorder scale depends on calibration.
    double warning_signal_delta = 12.0;
    double alarm_signal_delta = 15.0;
};

struct PonabUnitDescription {
    std::string name;
    std::uint8_t axles{};
    bool locomotive_section = false;
    // Index in Train::cars(); every locomotive section represented as a
    // separate CarState remains a separate physical unit.
    std::uint32_t train_car_index = 0xFFFFFFFFu;
};

struct PonabAxleReading {
    double left_temperature_c{};
    double right_temperature_c{};
    double left_signal{};
    double right_signal{};
};

struct PonabHotBox {
    std::uint32_t unit_from_head{}; // physical unit, locomotive sections included
    std::uint32_t axle{};           // axle number within the unit, from 1
    PonabSide side = PonabSide::left;
    double temperature_c{};
    double signal_delta{};
    PonabAlarm alarm = PonabAlarm::normal;
    std::uint32_t train_car_index = 0xFFFFFFFFu;
};

struct PonabAxleResult {
    std::uint32_t unit_from_head{};
    std::uint32_t axle{};
    std::uint32_t train_car_index = 0xFFFFFFFFu;
    std::string unit_name;
    double left_temperature_c{};
    double right_temperature_c{};
    double left_signal_delta{};
    double right_signal_delta{};
    PonabAlarm left_alarm = PonabAlarm::normal;
    PonabAlarm right_alarm = PonabAlarm::normal;
};

struct PonabReport {
    std::uint32_t train_number{};
    double speed_kmh{};
    bool valid{};
    bool equipment_ok = true;
    std::size_t physical_units{};
    std::size_t axles_checked{};
    PonabAlarm highest_alarm = PonabAlarm::normal;
    std::vector<PonabHotBox> hot_boxes;
    // Every measured axle, including normal readings, for the ПТО table.
    std::vector<PonabAxleResult> axle_results;
    std::string status;
};

// Build the detector's physical-unit list from the actual consist. Axle
// counts use the same rolling-stock metadata as train physics; no model-name
// or guessed wagon-type fallback is used.
[[nodiscard]] std::vector<PonabUnitDescription> ponab_units_for_train(const Train& train);

class PonabSystem {
public:
    explicit PonabSystem(PonabSettings settings = {});

    // Starts one passage. Units must be ordered from the train head; include
    // every locomotive section as a separate physical unit.
    bool begin_pass(std::uint32_t train_number, double speed_kmh,
                    std::vector<PonabUnitDescription> units);
    bool begin_pass(const Train& train, std::uint32_t train_number, double speed_kmh);
    // One reading per axle, in physical-unit order. False means an invalid
    // index or a duplicate reading.
    bool record_axle(std::size_t unit, std::size_t axle, const PonabAxleReading& reading);
    // Finishes the pass. Missing readings or out-of-range speed invalidate
    // the result instead of reporting the train as healthy.
    [[nodiscard]] std::optional<PonabReport> finish_pass();
    void set_equipment_ok(bool ok) noexcept { equipment_ok_ = ok; }
    [[nodiscard]] bool active() const noexcept { return active_; }

private:
    struct UnitReadings {
        PonabUnitDescription description;
        std::vector<std::optional<PonabAxleReading>> axles;
    };
    [[nodiscard]] PonabAlarm classify(double temperature, double signal_delta) const noexcept;

    PonabSettings settings_;
    std::uint32_t train_number_{};
    double speed_kmh_{};
    bool active_{};
    bool equipment_ok_ = true;
    std::vector<UnitReadings> units_;
};

} // namespace openrts::simulation
