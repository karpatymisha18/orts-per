#include <openrts/simulation/ponab.hpp>
#include <openrts/simulation/train.hpp>

#include <cstdlib>
#include <iostream>
#include <vector>

using namespace openrts::simulation;

int main() {
    int failures = 0;
    const auto check = [&](bool ok, const char* message) {
        if (!ok) { std::cerr << "FAIL: " << message << '\n'; ++failures; }
    };

    openrts::formats::WagonDefinition locomotive;
    locomotive.name = "test-loco";
    locomotive.display_name = "Локомотив";
    locomotive.wheels = 4;
    locomotive.engine = openrts::formats::EngineDefinition{};
    locomotive.engine->num_axles = 4;
    openrts::formats::WagonDefinition wagon;
    wagon.name = "test-wagon";
    wagon.display_name = "Вагон";
    wagon.wheels = 4;
    Train consist({CarSetup{.definition = &locomotive}, CarSetup{.definition = &wagon}});
    const auto physical_units = ponab_units_for_train(consist);
    check(physical_units.size() == 2, "real consist cars become physical units");
    if (physical_units.size() == 2) {
        check(physical_units[0].locomotive_section, "locomotive car is marked as a locomotive section");
        check(physical_units[0].axles == 4, "locomotive axle count comes from Engine NumAxles");
        check(physical_units[0].train_car_index == 0 && physical_units[1].train_car_index == 1,
              "physical units preserve actual consist order and car indices");
        check(!physical_units[1].locomotive_section && physical_units[1].axles == 4,
              "wagon axle count comes from its rolling-stock definition");
    }

    PonabSystem ponab;
    check(ponab.begin_pass(2401, 80.0, {
        {"Локомотив, секція 1", 4, true, 0},
        {"Локомотив, секція 2", 4, true, 1},
        {"Вагон 1", 4, false, 2}
    }), "begin pass with locomotive sections counted as physical units");
    for (std::size_t unit = 0; unit < 3; ++unit) {
        for (std::size_t axle = 0; axle < 4; ++axle) {
            PonabAxleReading reading{.left_temperature_c = 45.0, .right_temperature_c = 44.0,
                                     .left_signal = 100.0, .right_signal = 100.0};
            if (unit == 2 && axle == 1) reading.left_temperature_c = 92.0;
            check(ponab.record_axle(unit, axle, reading), "record axle");
        }
    }
    check(!ponab.record_axle(2, 1, {}), "duplicate axle reading rejected");
    auto report = ponab.finish_pass();
    check(report.has_value(), "report produced");
    if (report) {
        check(report->valid, "complete in-range pass is valid");
        check(report->physical_units == 3, "both locomotive sections count as units");
        check(report->axles_checked == 12, "all axles counted");
        check(report->axle_results.size() == 12, "all axlebox measurements are retained for PTO");
        check(report->axle_results.front().unit_name == "Локомотив, секція 1",
              "PTO readings retain the actual physical unit name");
        check(report->axle_results[9].left_temperature_c == 92.0,
              "PTO readings retain the hot left axlebox temperature");
        check(report->axle_results[9].left_alarm == PonabAlarm::alarm1,
              "PTO readings retain the per-side alarm level");
        check(report->highest_alarm == PonabAlarm::alarm1, "hot bearing creates alarm 1");
        check(report->hot_boxes.size() == 1, "only the hot bearing is reported");
        check(report->hot_boxes.front().unit_from_head == 3, "unit number is counted from train head");
        check(report->hot_boxes.front().side == PonabSide::left, "left/right side is preserved");
        check(report->hot_boxes.front().train_car_index == 2, "hotbox report keeps the actual consist car index");
    }

    check(ponab.begin_pass(2402, 3.0, {{"Вагон", 4, false}}), "slow pass can be collected");
    for (std::size_t axle = 0; axle < 4; ++axle) check(ponab.record_axle(0, axle, {}), "record slow axle");
    report = ponab.finish_pass();
    check(report && !report->valid && report->status == "Недостовірний контроль",
          "out-of-range speed is not reported as healthy");

    check(ponab.begin_pass(2403, 70.0, {{"Вагон", 4, false}}), "third pass begins");
    ponab.set_equipment_ok(false);
    for (std::size_t axle = 0; axle < 4; ++axle) check(ponab.record_axle(0, axle, {}), "record axle with equipment fault");
    report = ponab.finish_pass();
    check(report && !report->valid && !report->equipment_ok, "equipment fault invalidates the pass");

    if (failures) std::cerr << failures << " test(s) failed\n";
    return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
