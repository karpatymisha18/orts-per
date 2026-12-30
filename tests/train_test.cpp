// Trains: RTS value units, wagon parsing, brakes with and without distributor
// stability, and the train ends staying a train length apart at a buffer stop.
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <array>
#include <vector>

#include <openrts/formats/rolling_stock.hpp>
#include <openrts/simulation/joint_items.hpp>
#include <openrts/simulation/brake_shoes.hpp>
#include <openrts/simulation/distributor.hpp>
#include <openrts/simulation/draft_gear.hpp>
#include <openrts/simulation/stock_rules.hpp>
#include <openrts/simulation/track_network.hpp>
#include <openrts/simulation/train.hpp>
#include <openrts/simulation/dispatcher.hpp>
#include <openrts/simulation/speed_limits.hpp>
#include <openrts/simulation/train_run.hpp>
#include <openrts/simulation/pneumatic_devices.hpp>
#include <openrts/pneumatics/params.hpp>

namespace {

using namespace openrts;

int failures = 0;

void check(const bool condition, const std::string& what) {
    if (!condition) {
        std::cerr << "FAIL: " << what << '\n';
        ++failures;
    }
}

bool near(const double a, const double b, const double tolerance) { return std::abs(a - b) < tolerance; }

const std::string common = R"(
    Size ( 3m 4m 20m )
    WheelRadius ( 0.6m )
    NumWheels ( 4 )
    Coupling ( Type ( Automatic ) Spring ( Stiffness ( 1e6 1e6 ) Damping ( 1e6 1e6 ) Break ( 1e7 1e7 ) r0 ( 0.1m 0.1m ) ) )
    Friction ( 1000 1 0 0 1 )
    Adheasion ( 0.2 0.3 2 0 )
    BrakeEquipmentType ( "Triple_valve, Auxilary_reservoir" )
    BrakeSystemType ( "Air_single_pipe" )
    MaxBrakeForce ( 100kN )
    TripleValveRatio ( 2.5 )
    MaxReleaseRate ( 20 )
    MaxApplicationRate ( 30 )
    MaxAuxilaryChargingRate ( 2 )
    BrakeCylinderPressureForMaxBrakeBrakeForce ( 55 )
    DerailBufferForce ( 732kN )
)";

const std::string engine_text = "Wagon ( loco\n Type ( Engine )\n Mass ( 100t )\n" + common + R"()
Engine ( loco
    Type ( Electric )
    MaxPower ( 3000kW )
    MaxForce ( 300kN )
    MaxVelocity ( 100km/h )
    AirBrakesMainResVolume ( 30 )
    EngineControllers ( Throttle ( 0 1 0.1 0 NumNotches ( 10 ) ) )
))";

const std::string wagon_text = "Wagon ( car\n Type ( Freight )\n Mass ( 80t )\n" + common + ")";

void test_units() {
    check(near(formats::rts_quantity_value("100kn"), 100000.0, 1e-6), "kN");
    check(near(formats::rts_quantity_value("60mph"), 60.0 * 1609.0 / 3600.0, 1e-6), "mph");
    check(near(formats::rts_quantity_value("72km/h"), 20.0, 1e-6), "km/h");
    check(near(formats::rts_quantity_value("2mw"), 2e6, 1e-3), "MW");
}

// The same stock with electro-pneumatic brakes.
std::string with_ep(std::string text) {
    const std::string from = R"(BrakeSystemType ( "Air_single_pipe" ))";
    text.replace(text.find(from), from.size(), R"(BrakeSystemType ( "Air_single_pipe, Electro-pneumatic" ))");
    return text;
}

struct Stock {
    explicit Stock(const bool ep = false)
        : engine(formats::parse_wagon(ep ? with_ep(engine_text) : engine_text)),
          wagon(formats::parse_wagon(ep ? with_ep(wagon_text) : wagon_text)) {}

    formats::WagonDefinition engine;
    formats::WagonDefinition wagon;

    [[nodiscard]] std::vector<simulation::CarSetup> cars(std::size_t wagons) const {
        std::vector<simulation::CarSetup> result{{.definition = &engine}};
        for (std::size_t i = 0; i < wagons; ++i) result.push_back({.definition = &wagon});
        return result;
    }
};

void test_parse(const Stock& stock) {
    check(stock.engine.ok() && stock.wagon.ok(), "stock parses");
    check(stock.engine.engine.has_value() && !stock.wagon.engine.has_value(), "engine block");
    check(near(stock.engine.mass, 100000.0, 1e-3), "mass in tonnes");
    check(near(stock.engine.length, 20.0, 1e-6), "size");
    check(stock.engine.brakes.system & 1, "single pipe");
    check(near(stock.engine.brakes.triple_valve_ratio, 2.5, 1e-6), "triple valve ratio");
    check(near(stock.engine.brakes.cylinder_pressure_for_max_force, 55.0 / 14.69, 1e-3), "psi to atm");
    check(stock.engine.engine && near(stock.engine.engine->max_force, 300000.0, 1e-3), "max force");
}

struct Run {
    std::unique_ptr<simulation::TrackNetwork> network = simulation::straight_test_track(3000.0);
    simulation::Train train;
    std::shared_ptr<simulation::DriverHandles> driver;
    float max_cylinder = 0.0f;

    Run(const Stock& stock, const simulation::TrainSettings settings, const double front, const std::size_t wagons = 10)
        : train(stock.cars(wagons), settings) {
        std::string error;
        check(train.place(*network, 1, front, true, &error), "placed: " + error);
        driver = simulation::attach_keyboard_driver(train);
        check(driver != nullptr, "keyboard driver");
    }

    void run(const double seconds) {
        for (int i = 0; i < static_cast<int>(seconds / simulation::train_step); ++i) {
            train.step();
            for (const auto& car : train.cars()) max_cylinder = (std::max)(max_cylinder, car.cylinder);
        }
    }
};

// The keyboard driver's 395 valve (the ВЛ10к DLL's) on the RTS triple valve.
void test_brakes(const Stock& stock) {
    using Handle = simulation::DriverHandles::BrakeHandle;
    const auto report = [](const char* what, const Run& r) {
        std::cerr << "  " << what << ": UR " << r.driver->equalising << ", head pipe " << r.train.cars().front().pipe
                  << ", last pipe " << r.train.cars().back().pipe << ", last cylinder " << r.train.cars().back().cylinder
                  << ", max cylinder so far " << r.max_cylinder << '\n';
    };
    // Charged and in II: nothing applies.
    {
        Run r(stock, {}, 1000.0);
        r.run(300.0);
        report("II 300 s", r);
        check(r.max_cylinder < 0.05f, "II keeps the train released");
        check(near(r.train.cars().back().pipe, r.driver->charging_pressure, 0.15), "II holds the charging pressure");
        // V for 3 s (the УР −0.6), then III: every car applies.
        r.driver->brake = Handle::service;
        r.run(3.0);
        r.driver->brake = Handle::lap;
        r.run(20.0);
        report("V 3 s, III 20 s", r);
        float least = 99.0f;
        for (const auto& car : r.train.cars()) least = (std::min)(least, car.cylinder);
        check(least > 0.3f, "a service step applies every car");
        // Back to II: the valve releases the train.
        r.driver->brake = Handle::running;
        r.run(120.0);
        report("II 120 s", r);
        float most = 0.0f;
        for (const auto& car : r.train.cars()) most = (std::max)(most, car.cylinder);
        check(most < 0.05f, "II releases after a service step");
    }
    // Overcharge: I held 10 s, then II until the stabiliser has removed it.
    {
        Run r(stock, {}, 1000.0);
        r.run(60.0);
        r.driver->brake = Handle::charge;
        r.run(10.0);
        report("I 10 s", r);
        check(r.driver->equalising > r.driver->charging_pressure + 1.0f, "I overcharges the equalising reservoir");
        r.driver->brake = Handle::running;
        r.max_cylinder = 0.0f;
        r.run(900.0);
        report("II 900 s", r);
        // As in RTS with this DLL: the stabiliser only works while the pipe
        // is below the УР (air drawn by the reservoirs; RTS has no pipe leak),
        // so the overcharge stays once they are charged, and nothing applies.
        check(r.max_cylinder < 0.05f, "an overcharge does not apply the brakes");
        // A service step from the overcharge applies, II releases it.
        r.driver->brake = Handle::service;
        r.run(4.0);
        r.driver->brake = Handle::lap;
        r.run(20.0);
        report("V 4 s, III 20 s", r);
        check(r.train.cars().back().cylinder > 0.3f, "a service step from an overcharge applies");
        r.driver->brake = Handle::running;
        r.run(180.0);
        report("II 180 s", r);
        float most = 0.0f;
        for (const auto& car : r.train.cars()) most = (std::max)(most, car.cylinder);
        check(most < 0.05f, "II releases after a step from an overcharge");
    }
    // VI: emergency.
    {
        Run r(stock, {}, 1000.0);
        r.run(60.0);
        r.driver->brake = Handle::emergency;
        r.run(30.0);
        report("VI 30 s", r);
        check(r.train.cars().back().cylinder > 2.0f, "VI applies fully");
    }
}

// Driven into the end of the track, the leading end stops and the trailing
// end must not keep moving.
void test_buffer_stop(const Stock& stock) {
    Run r(stock, {}, 2900.0);
    r.driver->reverser = 1;
    r.driver->throttle = r.driver->notches;
    r.run(60.0);
    auto walker = *r.train.rear_end();
    walker.move(r.train.length());
    const auto front = *r.train.front_end();
    check(walker.node() == front.node() && near(walker.offset(), front.offset(), 0.05),
          "train ends stay a train length apart at the end of the track");
}

// Changing ends: the old rear becomes the front, facing the other way, the
// cars keep their places, and driving ahead moves towards the old rear.
// The body on its springs: driving over a straight track, the rail joints
// knock it up and down, hunting sways it sideways, acceleration nods it;
// all stays within centimetres, as in RTS.
// 1000 m of straight track along +z, then a 60 m radius 90 degree curve.
std::unique_ptr<simulation::TrackNetwork> curved_test_track() {
    const std::string sections = "SIMISA@@@@@@@@@@JINX0T0t______\nTrackSections ( 2\n"
                                 "    TrackSection ( 1 SectionSize ( 1.5 500 ) )\n"
                                 "    TrackSection ( 2 SectionSize ( 1.5 0 ) SectionCurve ( 60 90 ) )\n)\nTrackShapes ( 0 )\n";
    const std::string database = "SIMISA@@@@@@@@@@JINX0T0t______\nTrackDB ( Serial ( 1 ) TrackNodes ( 3\n"
                                 "TrackNode ( 1 TrVectorNode ( TrVectorSections ( 3 "
                                 "1 0 0 0 0 1 1 00 0 0 0 0 0 0 0 0 "
                                 "1 0 0 0 0 1 1 00 0 0 0 0 500 0 0 0 "
                                 "2 0 0 0 0 1 1 00 0 0 0 0 1000 0 0 0 "
                                 ") ) TrPins ( 1 1 TrPin ( 2 1 ) TrPin ( 3 1 ) ) )\n"
                                 "TrackNode ( 2 TrEndNode ( 0 ) UiD ( 0 0 0 0 0 0 0 0 0 0 0 0 ) TrPins ( 1 0 TrPin ( 1 1 ) ) )\n"
                                 "TrackNode ( 3 TrEndNode ( 0 ) UiD ( 0 0 0 0 0 0 0 0 0 0 0 0 ) TrPins ( 1 0 TrPin ( 1 0 ) ) )\n"
                                 ") TrItemTable ( 0\n) )\n";
    auto library = formats::parse_track_sections(sections);
    auto db = formats::parse_track_database(database);
    if (!library.ok() || !db.ok()) return nullptr;
    return std::make_unique<simulation::TrackNetwork>(std::move(db), std::move(library));
}

// Too fast into a tight curve: a car overturns outwards (RTS 0x580B30), its
// roll grows to 0.1 + 0.04 |v|, and past 0.8 rad it lies down with its hoses
// torn off, so the train loses its air.
void test_overturn(const Stock& stock) {
    auto network = curved_test_track();
    check(network != nullptr, "curved test track builds");
    if (!network) return;
    simulation::Train train(stock.cars(3));
    std::string error;
    check(train.place(*network, 1, 960.0, true, &error), "placed before the curve: " + error);
    train.add_velocity(25.0f);
    bool derailed = false;
    bool broke = false;
    float most = 0.0f;
    bool fallen = false;
    for (int i = 0; i < static_cast<int>(8.0 / simulation::train_step); ++i) {
        train.step();
        for (const auto& event : train.take_events()) {
            derailed = derailed || event.kind == simulation::TrainEventKind::derailment;
            broke = broke || event.kind == simulation::TrainEventKind::coupler_break;
        }
        for (const auto& car : train.cars()) {
            most = (std::max)(most, std::abs(car.tilt));
            fallen = fallen || car.fallen;
        }
    }
    std::cerr << "  overturn: most roll " << most << " rad, speed " << train.speed() << '\n';
    check(derailed, "overspeed in a tight curve derails");
    // RTS 0x581694: past 0.9 rad a coupler is damaged, the train stays one
    // (a derailed VL80 stayed one train in the live capture).
    check(!broke, "a derailment cuts no coupler: the train stays one");
    check(most > 0.8f && fallen, "the car rolls past 0.8 rad and lies down");
    bool torn = false;
    for (const auto& car : train.cars()) torn = torn || (car.fallen && (car.pipe_ends & simulation::pipe_hose_front) != 0);
    check(torn, "a fallen car's hoses are torn off");
}

// Off the end of the track the leading car derails and slides on along
// its heading until its friction stops it (RTS 0x5059A8, sliding branch).
void test_slide_off(const Stock& stock) {
    Run r(stock, {}, 2950.0);
    r.driver->reverser = 1;
    r.driver->throttle = r.driver->notches;
    bool derailed = false;
    for (int i = 0; i < static_cast<int>(40.0 / simulation::train_step) && !derailed; ++i) {
        r.train.step();
        for (const auto& event : r.train.take_events()) derailed = derailed || event.kind == simulation::TrainEventKind::derailment;
    }
    check(derailed, "running off the end of the track derails");
    const auto& lead = r.train.cars().front();
    check(lead.derail == simulation::DerailKind::sliding, "the leading car slides off");
    r.driver->throttle = 0;
    for (int i = 0; i < static_cast<int>(10.0 / simulation::train_step); ++i) r.train.step();
    check(r.train.cars().front().slide > 0.2f && r.train.cars().front().slide_speed == 0.0f,
          "the slid car comes to rest a little way on");
    check(r.train.cars().front().slide_origin_set, "the place it left the track is kept");
    std::size_t folded = 0;
    for (const auto& car : r.train.cars()) folded += car.derail == simulation::DerailKind::sliding && car.yaw != 0.0f;
    std::cerr << "  slide off: lead slid " << r.train.cars().front().slide << " m, " << folded << " cars folded\n";
    check(folded > 0, "the cars behind run into it and fold");
}

// A hit on a car on the rails: below DerailBufferForce the body takes the
// shove, above it the car comes off (RTS 0x589A14).
void test_hit(const Stock& stock) {
    Run r(stock, {}, 1500.0);
    const float along[3] = {0.0f, 0.0f, 1.0f};
    r.train.hit(2, 100000.0f, along, 0.1f);
    check(r.train.cars()[2].derail == simulation::DerailKind::none && r.train.cars()[2].body[2] > 0.0f,
          "a light hit shoves the body");
    r.train.hit(2, 2000000.0f, along, 0.1f);
    check(r.train.cars()[2].derail == simulation::DerailKind::sliding, "a hard hit derails the car");
}

// Derailment off (TrainSettings::derailment, 2026-12-20: the players'
// setting for routes whose limits do not match their curves): the overspeed
// into the tight curve of test_overturn, far above the cars' derail speed
// (m v² / R over DerailRailForce), then on to the track's end, and a hard
// hit: every car stays on the rails, upright; the train stops at the end.
// Turned on again (Train::set_derailment), a hard hit derails as before.
void test_no_derailment(const Stock& stock) {
    auto network = curved_test_track();
    check(network != nullptr, "no derailment: the curved test track builds");
    if (!network) return;
    simulation::TrainSettings settings;
    settings.derailment = false;
    simulation::Train train(stock.cars(3), settings);
    std::string error;
    check(train.place(*network, 1, 960.0, true, &error), "no derailment: placed before the curve: " + error);
    train.add_velocity(25.0f);
    // The lowest speed at which a car of the train comes off on R 60 m.
    double derail_speed = 1.0e9;
    for (const auto& car : train.cars())
        derail_speed = (std::min)(derail_speed, std::sqrt(static_cast<double>(car.definition->derail_rail_force) * 60.0 / car.definition->mass));
    bool derailed = false;
    double fastest_in_curve = 0.0;
    float most = 0.0f;
    bool end = false;
    for (int i = 0; i < static_cast<int>(10.0 / simulation::train_step); ++i) {
        train.step();
        for (const auto& event : train.take_events()) {
            derailed = derailed || event.kind == simulation::TrainEventKind::derailment;
            end = end || event.kind == simulation::TrainEventKind::end_of_track;
        }
        for (const auto& car : train.cars()) {
            most = (std::max)(most, std::abs(car.tilt));
            if (car.radius != 0.0f) fastest_in_curve = (std::max)(fastest_in_curve, static_cast<double>(std::abs(car.velocity)));
        }
    }
    std::cerr << "  no derailment: derail speed " << derail_speed << " m/s, " << fastest_in_curve << " m/s in the curve, most roll " << most
              << " rad\n";
    check(fastest_in_curve > 1.5 * derail_speed, "no derailment: the curve taken far above the derail speed");
    check(!derailed && !train.derailed(), "no derailment: no car comes off in the curve nor at the track's end");
    check(most < 0.05f, "no derailment: no car rolls over");
    check(end && std::abs(train.speed()) < 0.01, "no derailment: the train stops at the track's end");
    const float along[3] = {0.0f, 0.0f, 1.0f};
    train.hit(1, 2.0e7f, along, 0.1f);
    check(!train.cars()[1].derailed, "no derailment: a hard hit leaves the car on the rails");
    check(!train.settings().derailment, "no derailment: the setting kept");
    train.set_derailment(true);
    train.hit(1, 2.0e7f, along, 0.1f);
    check(train.cars()[1].derail == simulation::DerailKind::sliding, "derailment turned on again: a hard hit derails");
}

void test_sway(const Stock& stock) {
    Run r(stock, {}, 1500.0);
    r.driver->reverser = 1;
    r.driver->throttle = r.driver->notches;
    float lateral = 0.0f, vertical = 0.0f, longitudinal = 0.0f;
    std::size_t joints = 0;
    for (int i = 0; i < static_cast<int>(60.0 / simulation::train_step); ++i) {
        r.train.step();
        for (const auto& event : r.train.take_events()) joints += event.kind == simulation::TrainEventKind::joint;
        const auto& car = r.train.cars()[3];
        lateral = (std::max)(lateral, std::abs(car.body[0]));
        vertical = (std::max)(vertical, std::abs(car.body[1]));
        longitudinal = (std::max)(longitudinal, std::abs(car.body[2]));
    }
    std::cerr << "  sway: lateral " << lateral << " vertical " << vertical << " longitudinal " << longitudinal
              << " m, " << joints << " joint events, speed " << r.train.speed() << '\n';
    check(joints > 10, "rail joints every 50 m give joint events");
    check(vertical > 0.001f && vertical < 0.2f, "rail joints knock the body within centimetres");
    check(lateral > 0.0f && lateral < 0.2f, "hunting sways the body sideways");
    check(longitudinal > 0.0f && longitudinal < 0.2f, "acceleration nods the body");
}

// The way a train travels (leading_end: the signals, speed posts and ALSN
// ahead) after a stop: its couplers ease and the front creeps back a little.
// Each such step made the rear the lead: the signals ahead ran as the other
// end's, closed under a path, the ALSN read К, until the train moved on
// (testers 2026-11-18). A real move back turns it.
// A saved game (Train::save_state / restore_state): a train saved while it
// runs and brakes, put back into a new one placed elsewhere, goes on exactly
// as the first: the same place, speed, pipe and cylinders, step by step.
void test_save_restore(const Stock& stock, const simulation::BrakeModel model, const bool auto_mode = false, const bool physical = false) {
    simulation::TrainSettings settings;
    settings.freight_auto_mode = auto_mode; // the 265А-1's line and damper saved too
    settings.physical_air = physical;        // the network's whole state saved
    Run a(stock, settings, 1500.0);
    a.train.set_brake_model(model);
    a.driver->reverser = 1;
    a.driver->throttle = a.driver->notches;
    a.run(20.0);
    a.driver->throttle = 0;
    a.driver->brake = simulation::DriverHandles::BrakeHandle::service;
    a.run(3.0);
    a.driver->brake = simulation::DriverHandles::BrakeHandle::lap;
    a.run(2.0);
    simulation::StateWriter saved;
    a.train.save_state(saved);

    Run b(stock, settings, 900.0);
    b.train.set_brake_model(model);
    b.train.restore_state(simulation::StateReader(saved.text()));
    check(b.driver->brake == simulation::DriverHandles::BrakeHandle::lap && b.driver->reverser == 1,
          "restored: the driver's handles");
    check(std::abs(b.train.speed() - a.train.speed()) < 1e-6, "restored: the speed");
    check(b.train.front_end() && a.train.front_end() && b.train.front_end()->node() == a.train.front_end()->node()
              && std::abs(b.train.front_end()->offset() - a.train.front_end()->offset()) < 1e-9,
          "restored: the front where it was");
    double worst = 0.0;
    float worst_air = 0.0f;
    for (int i = 0; i < static_cast<int>(30.0 / simulation::train_step); ++i) {
        if (i == static_cast<int>(10.0 / simulation::train_step)) {
            a.driver->brake = b.driver->brake = simulation::DriverHandles::BrakeHandle::running;
        }
        a.train.step();
        b.train.step();
        worst = (std::max)(worst, std::abs(a.train.front_end()->offset() - b.train.front_end()->offset()));
        for (std::size_t k = 0; k < a.train.cars().size(); ++k) {
            worst_air = (std::max)({worst_air, std::abs(a.train.cars()[k].pipe - b.train.cars()[k].pipe),
                                    std::abs(a.train.cars()[k].cylinder - b.train.cars()[k].cylinder)});
        }
    }
    const char* name = model == simulation::BrakeModel::realistic
                           ? (physical ? "physical air" : auto_mode ? "realistic air, auto mode" : "realistic air")
                           : "RTS air";
    std::cerr << "  save and restore (" << name << "): front apart at most " << worst * 1000.0 << " mm, air " << worst_air << " atm"
              << std::endl;
    check(worst < 1e-3, std::string("restored (") + name + "): it runs on as the saved one, within a millimetre");
    check(worst_air < 1e-3f, std::string("restored (") + name + "): its air the same");
}

// Each module saves its own block (cars as entities, step 4): "k<car>.<name>
// <version>" and its keys under it. A save from before blocks still gives
// the handles back; a block of another version, or another module's, is
// left out and the module keeps its starting state.
void test_module_blocks(const Stock& stock) {
    using Handle = simulation::DriverHandles::BrakeHandle;
    Run a(stock, {}, 1500.0);
    a.driver->reverser = 1;
    a.driver->brake = Handle::lap;
    simulation::StateWriter saved;
    a.train.save_state(saved);
    const std::string text = saved.text();
    std::size_t car = 0;
    while (car < a.train.cars().size() && !a.train.module(car)) ++car;
    const auto key = "k" + std::to_string(car) + ".keyboard";
    check(text.find(key + " 1\n") != std::string::npos && text.find(key + ".handles ") != std::string::npos,
          "a module's block: its name, version, keys");

    const auto restored = [&](const std::string& with) {
        Run b(stock, {}, 1500.0);
        b.train.restore_state(simulation::StateReader(with));
        return b.driver->brake == Handle::lap && b.driver->reverser == 1;
    };
    check(restored(text), "the block restores the handles");

    std::string old, other;
    std::istringstream lines(text);
    for (std::string line; std::getline(lines, line);) {
        if (line.rfind(key + " ", 0) == 0) {
            other += key + " 7\n";
            continue;
        }
        other += line + "\n";
        if (line.rfind("modules ", 0) == 0) continue;
        if (line.rfind(key + ".", 0) == 0) line.erase(key.size() - std::string("keyboard").size(), std::string("keyboard.").size());
        old += line + "\n";
    }
    check(old.find(".keyboard") == std::string::npos && restored(old), "a save from before blocks: the handles back");
    check(!restored(other), "a block of another version is left out");

    struct Other final : simulation::CarModule {
        [[nodiscard]] std::string_view name() const override { return "other"; }
        void step(double, const simulation::EngineInputs&, simulation::EngineDemands&) override {}
        void restore(const simulation::StateReader&, std::string_view) override { read = true; }
        bool read = false;
    };
    Run c(stock, {}, 1500.0);
    auto module = std::make_unique<Other>();
    auto* seen = module.get();
    c.train.set_module(car, std::move(module));
    c.train.restore_state(simulation::StateReader(text));
    check(!seen->read, "another module's block is not read");
}

// A state of a train with other cars (a network game's state kept from
// before a coupling) is not put over this one: its ends stay where it was
// placed, its speed as it was.
void test_restore_other_consist(const Stock& stock) {
    Run a(stock, {}, 1500.0, 2);
    a.driver->reverser = 1;
    a.driver->throttle = a.driver->notches;
    a.run(10.0);
    simulation::StateWriter saved;
    a.train.save_state(saved);

    Run b(stock, {}, 900.0, 10);
    const auto front = b.train.front_end();
    const auto rear = b.train.rear_end();
    b.train.restore_state(simulation::StateReader(saved.text()));
    const auto front_after = b.train.front_end();
    const auto rear_after = b.train.rear_end();
    check(front && rear && front_after && rear_after && std::abs(front_after->offset() - front->offset()) < 1e-9
              && std::abs(rear_after->offset() - rear->offset()) < 1e-9,
          "another consist's state: the ends stay");
    check(std::abs(b.train.speed()) < 1e-9, "another consist's state: the speed stays");
}

// A network game's state put back (restore_state `place` false, 2026-12-12):
// the cab's handles and the air come back, the train stays where it stands
// and as it moves (the server's copy), its chocks as they are.
void test_restore_without_place(const Stock& stock) {
    Run a(stock, {}, 1500.0, 2);
    a.driver->reverser = 1;
    a.driver->throttle = a.driver->notches;
    a.run(10.0);
    simulation::StateWriter saved;
    a.train.save_state(saved);

    Run b(stock, {}, 900.0, 2);
    const auto front = b.train.front_end();
    const auto rear = b.train.rear_end();
    b.train.restore_state(simulation::StateReader(saved.text()), false);
    const auto front_after = b.train.front_end();
    const auto rear_after = b.train.rear_end();
    check(front && rear && front_after && rear_after && std::abs(front_after->offset() - front->offset()) < 1e-9
              && std::abs(rear_after->offset() - rear->offset()) < 1e-9,
          "a state put back without its place: the ends stay");
    check(std::abs(b.train.speed()) < 1e-9, "a state put back without its place: the speed stays");
    check(b.driver->reverser == 1 && b.driver->throttle == b.driver->notches, "a state put back without its place: the handles come back");

    Run c(stock, {}, 900.0, 2);
    c.train.restore_state(simulation::StateReader(saved.text()));
    const auto front_placed = c.train.front_end();
    check(front_placed && a.train.front_end() && std::abs(front_placed->offset() - a.train.front_end()->offset()) < 1e-6,
          "a saved game's state: the train where it was");
}

// The brakes' condition (docs/train.md "Brake condition"): drawn per car
// from the seed, worse with a lower condition, kept by a save; the pipe
// left in III loses more the worse; the pressing follows the rigging and
// the factor.
// Air set on a train (another player's state taken over the network, a
// train put down): under the realistic air the 483s' РК with it, not the
// one its model kept (2026-12-23: a РК left at 5.0 with the air set at 4.6
// braked the car on the next step).
void test_set_air_realistic(const Stock& stock) {
    simulation::TrainSettings settings;
    settings.brake_model = simulation::BrakeModel::realistic;
    simulation::Train train(stock.cars(5), settings);
    const auto network = simulation::straight_test_track(3000.0);
    std::string error;
    check(train.place(*network, 1, 1500.0, true, &error), "set_air: placed: " + error);
    const auto set_all = [&](const float p) {
        for (std::size_t i = 0; i < train.cars().size(); ++i)
            train.set_air(i, {.pipe = p, .charging_pipe = 0.0f, .cylinder = 0.0f, .auxiliary = p, .control = p, .main_reservoir = 8.0f});
    };
    set_all(5.0f);
    for (int i = 0; i < 30; ++i) train.step();
    set_all(4.6f);
    float most = 0.0f, control = 0.0f;
    for (int i = 0; i < 300; ++i) {
        train.step();
        for (std::size_t k = 1; k < train.cars().size(); ++k) most = (std::max)(most, train.cars()[k].cylinder);
    }
    control = train.cars().back().control;
    check(most < 0.05f && std::abs(control - 4.6f) < 0.1f,
          "air set under the realistic air: the 483s take its РК and stay released (cylinder " + std::to_string(most) + ", РК " +
              std::to_string(control) + ")");
}

void test_brake_condition(const Stock& stock) {
    using Handle = simulation::DriverHandles::BrakeHandle;
    simulation::TrainSettings settings;
    settings.brake_model = simulation::BrakeModel::realistic;
    const auto mean = [](const simulation::Train& train, float simulation::BrakeWear::*field) {
        double sum = 0.0;
        for (const auto& car : train.cars()) sum += car.wear.*field;
        return sum / static_cast<double>(train.cars().size());
    };
    const auto spread = [](const simulation::Train& train, float simulation::BrakeWear::*field) {
        float least = 9.0f, most = 0.0f;
        for (const auto& car : train.cars()) {
            least = (std::min)(least, car.wear.*field);
            most = (std::max)(most, car.wear.*field);
        }
        return most - least;
    };
    simulation::Train fresh(stock.cars(10), settings), worn(stock.cars(10), settings), again(stock.cars(10), settings);
    for (const auto& car : fresh.cars()) check(car.wear == simulation::BrakeWear{}, "condition: none until set");
    for (const auto& car : fresh.cars()) check(near(car.coupler_slack, simulation::sa3_slack, 1e-6), "condition: the nominal play until set");
    fresh.set_brake_condition(10, 7u);
    worn.set_brake_condition(1, 7u);
    again.set_brake_condition(1, 7u);
    bool same = true;
    for (std::size_t i = 0; i < worn.cars().size(); ++i) same = same && worn.cars()[i].wear == again.cars()[i].wear;
    check(same, "condition: the same seed, the same cars");
    again.set_brake_condition(1, 8u);
    check(!(worn.cars()[1].wear == again.cars()[1].wear), "condition: another seed, other cars");
    // The СА-3 pairs' play (testers 2026-12-10): 10-15 mm at 10, 20-25 at 1.
    const auto plays = [](const simulation::Train& train, const float least, const float most) {
        bool within = true, alike = true;
        for (const auto& car : train.cars()) {
            within = within && car.coupler_slack >= least - 1e-6f && car.coupler_slack <= most + 1e-6f;
            alike = alike && car.coupler_slack == train.cars().front().coupler_slack;
        }
        return within && !alike;
    };
    check(plays(fresh, 0.010f, 0.015f), "condition 10: the couplers' play 10-15 mm, each its own");
    check(plays(worn, 0.020f, 0.025f), "condition 1: the couplers' play 20-25 mm, each its own");
    std::cerr << "  condition 10 / 1: pipe leak " << mean(fresh, &simulation::BrakeWear::pipe_leak) << " / "
              << mean(worn, &simulation::BrakeWear::pipe_leak) << " atm/min, pace spread " << spread(fresh, &simulation::BrakeWear::pace)
              << " / " << spread(worn, &simulation::BrakeWear::pace) << ", rigging " << mean(fresh, &simulation::BrakeWear::rigging)
              << " / " << mean(worn, &simulation::BrakeWear::rigging) << ", pressing " << fresh.brake_pressing() << " / "
              << worn.brake_pressing() << std::endl;
    check(mean(worn, &simulation::BrakeWear::pipe_leak) > 10.0 * mean(fresh, &simulation::BrakeWear::pipe_leak), "condition 1 leaks far more");
    // The ЗР's leak (testers 2026-12-18): 0.01 atm in 5 min at 10, 0.1 at 1
    // (0.002 and 0.02 atm/min), each car its own.
    std::cerr << "  condition 10 / 1: ЗР leak " << mean(fresh, &simulation::BrakeWear::auxiliary_leak) << " / "
              << mean(worn, &simulation::BrakeWear::auxiliary_leak) << " atm/min" << std::endl;
    check(mean(fresh, &simulation::BrakeWear::auxiliary_leak) < 0.004 && mean(worn, &simulation::BrakeWear::auxiliary_leak) > 0.014 &&
              mean(worn, &simulation::BrakeWear::auxiliary_leak) < 0.026 && spread(worn, &simulation::BrakeWear::auxiliary_leak) > 0.0f,
          "condition: the ЗР's leak 0.002 at 10 .. 0.02 atm/min at 1, each car its own");
    check(spread(fresh, &simulation::BrakeWear::pace) > 0.0f, "condition 10: the cars still differ a little");
    check(spread(worn, &simulation::BrakeWear::pace) > 3.0f * spread(fresh, &simulation::BrakeWear::pace), "condition 1: far less alike");
    check(worn.brake_pressing() < 0.9 * fresh.brake_pressing(), "condition 1: the rigging presses less");
    const double pressing = fresh.brake_pressing();
    fresh.set_brake_force_factor(1.5f);
    check(near(fresh.brake_pressing(), 1.5 * pressing, 1e-6 * pressing), "the pressing factor scales the pressing");
    // Other shoes on a car's own rigging (testers 2026-12-13: composite shoes
    // on passenger cars left the train's pressing as it was).
    check(near(simulation::shoe_swap_factor(formats::BrakeShoe::composite, formats::BrakeShoe::composite), 1.0, 1e-6), "own shoes: the content's force");
    check(simulation::shoe_swap_factor(formats::BrakeShoe::cast_iron, formats::BrakeShoe::composite) > 1.8f, "composite on cast iron's rigging: more");
    check(simulation::shoe_swap_factor(formats::BrakeShoe::composite, formats::BrakeShoe::cast_iron) < 0.6f, "cast iron on composite's rigging: less");
    for (std::size_t i = 0; i < fresh.cars().size(); ++i) {
        const auto* d = fresh.cars()[i].definition;
        if (!d || d->engine || d->brakes.max_brake_force <= 0.0f) continue;
        const auto own = simulation::shoe_of(*d);
        const auto other = own == formats::BrakeShoe::composite ? formats::BrakeShoe::cast_iron : formats::BrakeShoe::composite;
        const double before = fresh.brake_pressing();
        fresh.set_brake_shoes(i, {other, other});
        const double after = fresh.brake_pressing();
        check(other == formats::BrakeShoe::composite ? after > before * 1.0001 : after < before * 0.9999, "other shoes on a car change the train's pressing");
        fresh.set_brake_shoes(i, {own, own});
        check(near(fresh.brake_pressing(), before, 1e-9 * before), "its own shoes again: the pressing as before");
        break;
    }
    fresh.set_brake_condition(0);
    for (const auto& car : fresh.cars()) check(car.wear == simulation::BrakeWear{}, "condition 0: none again");
    for (const auto& car : fresh.cars()) check(near(car.coupler_slack, simulation::sa3_slack, 1e-6), "condition 0: the nominal play again");

    // Charged, then III for a minute: the pipe's fall.
    const auto lap_fall = [&](const int condition) {
        Run r(stock, settings, 1000.0);
        r.train.set_brake_condition(condition, 11u);
        r.run(400.0);
        const float before = r.train.cars().back().pipe;
        r.driver->brake = Handle::lap;
        r.run(60.0);
        return before - r.train.cars().back().pipe;
    };
    const float f10 = lap_fall(10), f6 = lap_fall(6), f1 = lap_fall(1);
    std::cerr << "  III for 60 s, the tail's pipe falls: condition 10 " << f10 << ", 6 " << f6 << ", 1 " << f1 << " atm" << std::endl;
    check(f10 < 0.05f, "condition 10: the pipe holds in III");
    check(f6 > f10 && f6 < 0.25f, "condition 6: within the rules' 0.2 atm a minute, about");
    // The 483s give their РК's and ЗК's air back into the pipe on a slow
    // fall (Крылов p. 154; testers 2026-12-13): 0.27 at 1, 0.40 before.
    check(f1 > f6 + 0.05f && f1 > 0.2f, "condition 1: the pipe falls faster in III");

    // A train of 60 cars in II: its pipe lower at the tail, the leaks fed
    // through the whole pipe.
    const auto gradient = [&](const int condition) {
        Run r(stock, settings, 2900.0, 60);
        r.train.set_brake_condition(condition, 11u);
        r.run(600.0);
        return r.train.cars().front().pipe - r.train.cars().back().pipe;
    };
    const float g10 = gradient(10), g4 = gradient(4), g1 = gradient(1);
    std::cerr << "  60 cars in II, the pipe head - tail: condition 10 " << g10 << ", 4 " << g4 << ", 1 " << g1 << " atm" << std::endl;
    // The scale linear since 2026-12-10 (testers; 6 as before): the leaks
    // at 1 about twice 6's (0.14 at 4 and 0.68 at 1 with 3 x⁴; III then
    // unworkable at 4 and below). The same day the joints' resistance at
    // small flows (testers: on 300 axles 0.10-0.15 at 6, 0.35-0.40 at 1;
    // 0.03, 0.18 and 0.29 here, within a few hundredths before).
    check(g10 < 0.05f && g4 > g10 && g1 > g4 && g1 > 0.2f && g1 < 0.5f, "60 cars in II: the worse the brakes, the lower the tail's pipe");
    // The same in III (no feed): how soon a car brakes by itself.
    const auto self_applied = [&](const int condition) {
        Run r(stock, settings, 2900.0, 60);
        r.train.set_brake_condition(condition, 11u);
        r.run(600.0);
        r.driver->brake = simulation::DriverHandles::BrakeHandle::lap;
        for (int s = 1; s <= 180; ++s) {
            r.run(1.0);
            for (const auto& car : r.train.cars())
                if (car.cylinder > 0.4f) return s;
        }
        return 0;
    };
    std::cerr << "  60 cars in III, a car brakes by itself after: condition 6 " << self_applied(6) << " s, 4 " << self_applied(4) << " s, 1 "
              << self_applied(1) << " s (0: not in 3 min)" << std::endl;

    // A save keeps each car's wear and the train's condition.
    Run a(stock, settings, 1000.0);
    a.train.set_brake_condition(3, 99u);
    simulation::StateWriter saved;
    a.train.save_state(saved);
    Run b(stock, settings, 1000.0);
    b.train.set_brake_condition(8, 5u);
    b.train.restore_state(simulation::StateReader(saved.text()));
    same = b.train.brake_condition() == 3 && b.train.brake_seed() == 99u;
    for (std::size_t i = 0; i < a.train.cars().size(); ++i) {
        same = same && near(a.train.cars()[i].wear.pace, b.train.cars()[i].wear.pace, 1e-6) &&
               a.train.cars()[i].coupler_slack == b.train.cars()[i].coupler_slack;
    }
    check(same, "condition: a save keeps it, car by car");
}

void test_travel_after_stop(const Stock& stock) {
    Run r(stock, {}, 1500.0);
    const auto leads_front = [&] {
        const auto lead = r.train.leading_end();
        const auto front = r.train.front_end();
        return lead && front && lead->node() == front->node() && lead->forward() == front->forward()
               && std::abs(lead->offset() - front->offset()) < 1e-6;
    };
    r.driver->reverser = 1;
    r.driver->throttle = r.driver->notches;
    for (int i = 0; i < static_cast<int>(25.0 / simulation::train_step); ++i) r.train.step();
    r.driver->throttle = 0;
    r.driver->brake = simulation::DriverHandles::BrakeHandle::emergency;
    bool stood = false, kept = true;
    for (int i = 0; i < static_cast<int>(60.0 / simulation::train_step); ++i) {
        r.train.step();
        if (r.train.speed() <= 0.0) stood = true;
        if (stood) kept = kept && leads_front();
    }
    check(stood, "the train stops");
    check(kept, "coming to rest the front stays the lead");
    // The brakes released: the couplers squeezed by the stop ease and the
    // front rolls back some 17 cm at up to 6 cm/s, then a little forward.
    const auto start = *r.train.front_end();
    double back = 0.0;
    r.driver->brake = simulation::DriverHandles::BrakeHandle::charge;
    for (int i = 0; i < static_cast<int>(20.0 / simulation::train_step); ++i) {
        r.train.step();
        back = (std::max)(back, start.offset() - r.train.front_end()->offset());
        kept = kept && leads_front();
    }
    std::cerr << "  released after the stop: the front rolled back up to " << back * 1000.0 << " mm" << std::endl;
    check(back > 0.02 && back < 0.5, "released, it rolls back some centimetres");
    check(kept, "and the front stays the lead all along");
    // Backing off for real turns the lead to the rear.
    r.driver->brake = simulation::DriverHandles::BrakeHandle::running;
    r.driver->reverser = -1;
    r.driver->throttle = r.driver->notches;
    bool turned = false;
    for (int i = 0; i < static_cast<int>(40.0 / simulation::train_step) && !turned; ++i) {
        r.train.step();
        turned = !leads_front();
    }
    check(turned, "backing off turns the lead to the rear");
}

// openRTS's body motion after a stop: the body swings back on its springs
// and comes to rest smoothly. It was settled (put at rest at once) as soon
// as its rates were small, which a swing's far end is too: the body and the
// cab camera on it jumped back (testers 2026-11-18).
void test_body_settles(const Stock& stock) {
    Run r(stock, {}, 1500.0);
    r.train.set_body_motion(simulation::BodyMotionModel::openrts);
    r.driver->reverser = 1;
    r.driver->throttle = r.driver->notches;
    for (int i = 0; i < static_cast<int>(25.0 / simulation::train_step); ++i) r.train.step();
    r.driver->throttle = 0;
    r.driver->brake = simulation::DriverHandles::BrakeHandle::emergency;
    bool stood = false;
    float jump = 0.0f, swing = 0.0f;
    std::array<float, 3> last{};
    for (int i = 0; i < static_cast<int>(60.0 / simulation::train_step); ++i) {
        r.train.step();
        const auto& car = r.train.cars()[1];
        if (stood) {
            for (int a = 0; a < 3; ++a) {
                jump = (std::max)(jump, std::abs(car.body[a] - last[static_cast<std::size_t>(a)]));
                swing = (std::max)(swing, std::abs(car.body[a]));
            }
        }
        if (r.train.speed() == 0.0) stood = true;
        for (int a = 0; a < 3; ++a) last[static_cast<std::size_t>(a)] = car.body[a];
    }
    std::cerr << "  body after the stop: swing " << swing * 1000.0f << " mm, largest step " << jump * 1000.0f << " mm" << '\n';
    check(stood, "the train stops");
    check(jump < 0.004f, "after the stop the body swings back with no jump");
    check(std::abs(r.train.cars()[1].body_rate[2]) < 1e-3f, "and comes to rest");
}

// openRTS's rail joints on the 3000 m (welded) test node: a bogie's joint
// events come in a span's bursts, 12.5 m apart, with a string between.
void test_rail_joints(const Stock& stock) {
    Run r(stock, {}, 1500.0);
    r.network->set_rail_joint_layout(simulation::RailJointLayout::openrts);
    r.driver->reverser = 1;
    r.driver->throttle = r.driver->notches;
    std::vector<double> at;
    for (int i = 0; i < static_cast<int>(90.0 / simulation::train_step); ++i) {
        r.train.step();
        for (const auto& event : r.train.take_events()) {
            if (event.kind == simulation::TrainEventKind::joint && event.car == 3 && event.bogie == 0) at.push_back(r.train.cars()[3].travelled);
        }
    }
    bool spaced = !at.empty();
    for (std::size_t k = 1; k < at.size(); ++k) {
        const double gap = at[k] - at[k - 1];
        spaced = spaced && (std::abs(gap - 12.5) < 1.5 || gap > 500.0);
    }
    std::cerr << "  openRTS joints: " << at.size() << " events of car 4's front bogie over " << r.train.cars()[3].travelled << " m\n";
    check(spaced, "openRTS joints: a span's joints 12.5 m apart, strings between");
}

void test_turn_around(const Stock& stock) {
    Run r(stock, {}, 1500.0);
    const auto old_front = *r.train.front_end();
    const auto old_rear = *r.train.rear_end();
    const bool first_flipped = r.train.cars().front().flipped;
    check(r.train.turn_around(), "a standing train changes ends");
    const auto front = *r.train.front_end();
    const auto rear = *r.train.rear_end();
    check(front.node() == old_rear.node() && near(front.offset(), old_rear.offset(), 0.05) && front.forward() != old_rear.forward(),
          "the new front is the old rear, facing the other way");
    check(rear.node() == old_front.node() && near(rear.offset(), old_front.offset(), 0.05), "the new rear is the old front");
    check(r.train.cars().back().flipped != first_flipped, "the old first car is last and turned");
    // The master is the new front engine, as the viewer re-attaches it.
    r.driver = simulation::attach_keyboard_driver(r.train);
    r.driver->reverser = 1;
    r.driver->throttle = r.driver->notches;
    r.run(20.0);
    const auto moved = *r.train.front_end();
    check(moved.offset() < front.offset() - 1.0, "driving ahead after changing ends moves towards the old rear");
    check(!r.train.turn_around(), "a moving train does not change ends");
}

// Uncoupling: closed cocks keep both parts charged; open cocks (a coupler
// break) vent the pipe and both parts brake. The cut stands where it was.
// The joints' force on the move (Train::joint_forces): Newton on the cars
// behind; RTS's CF stops at the springs' full stretch.
void test_joint_forces(const Stock& stock) {
    Run r(stock, {}, 1500.0);
    r.driver->reverser = 1;
    r.driver->throttle = r.driver->notches;
    r.run(40.0);
    const auto& cars = r.train.cars();
    const auto forces = r.train.joint_forces();
    check(forces.size() + 1 == cars.size(), "a force for every joint");
    check(r.train.speed() > 0.5, "the train is moving after 40 s of full throttle");
    if (forces.size() + 1 != cars.size() || r.train.speed() < 0.5) return;
    // Behind the engine: its traction less what it needs itself.
    const auto& engine = cars.front();
    const double own = engine.force - engine.grade - engine.resistance - engine.brake_force;
    const double need = engine.definition->mass * engine.acceleration;
    check(near(forces.front(), own - need, 2000.0), "the first joint passes the engine's traction less its own needs");
    // It falls along the train and the last one pulls just the last car.
    bool falling = true;
    for (std::size_t j = 1; j < forces.size(); ++j) falling = falling && forces[j] <= forces[j - 1] + 500.0f;
    check(falling, "the force falls along the train");
    const auto& last = cars.back();
    check(near(forces.back(), last.definition->mass * last.acceleration + last.resistance + last.brake_force + last.grade, 2000.0),
          "the last joint pulls the last car");
}

// Brake shoes (brake_shoes.hpp): the Правила тяговых расчётов friction, and
// the realistic air's brake force by the speed.
void test_brake_shoes(const Stock& stock) {
    using formats::BrakeShoe;
    // Cast iron at 30 kN: 0.261 standing, 0.087 at 100 km/h; composite at 15 kN: 0.364 standing.
    check(near(simulation::shoe_friction(BrakeShoe::cast_iron, 0.0f, 30.0f), 0.2612, 0.001), "cast iron standing");
    check(near(simulation::shoe_friction(BrakeShoe::cast_iron, 100.0f, 30.0f), 0.0871, 0.001), "cast iron at 100 km/h");
    check(near(simulation::shoe_friction(BrakeShoe::composite, 0.0f, 15.0f), 0.3638, 0.001), "composite standing");
    check(near(simulation::shoe_factor(BrakeShoe::cast_iron, 40.0f, 1.0f), 1.0, 1e-5), "the content's force at 40 km/h");
    check(simulation::shoe_factor(BrakeShoe::cast_iron, 0.0f, 1.0f) > 1.9f, "cast iron grips twice as hard at a stop");
    check(simulation::shoe_factor(BrakeShoe::composite, 0.0f, 1.0f) < 1.3f, "composite only a fifth more");
    check(simulation::shoe_factor(BrakeShoe::cast_iron, 40.0f, 0.4f) > 1.0f, "a lightly pressed cast-iron shoe grips relatively harder");
    // The defaults: the engine cast iron, the freight car composite.
    check(simulation::shoe_of(stock.engine) == BrakeShoe::cast_iron && simulation::shoe_of(stock.wagon) == BrakeShoe::composite,
          "default shoes by the kind");
    // A train braking: the realistic air's force grows as it slows (cast
    // iron on the engine), RTS's stays.
    for (const bool realistic : {true, false}) {
        Run r(stock, {}, 1500.0);
        if (realistic) r.train.set_brake_model(simulation::BrakeModel::realistic);
        r.driver->reverser = 1;
        r.driver->throttle = r.driver->notches;
        r.run(60.0);
        r.driver->throttle = 0;
        r.driver->independent = 3.0f;
        // The force per atm of the cylinder (the cylinder still fills).
        double fast = 0.0, slow = 0.0;
        for (int i = 0; i < 4000 && r.train.speed() > 0.3; ++i) {
            r.train.step();
            const auto& engine = r.train.cars().front();
            const double per_atm = engine.brake_force / (std::max)(engine.independent, engine.cylinder);
            if (engine.independent > 2.9f && fast == 0.0) fast = per_atm;
            if (engine.independent > 2.9f) slow = per_atm;
        }
        if (realistic) {
            check(fast > 0.0 && slow > fast * 1.3, "realistic air: the engine's cast-iron shoes brake harder as it slows");
        } else {
            check(fast > 0.0 && near(slow, fast, fast * 0.01), "RTS model: the brake force does not change with the speed");
        }
    }
}

// The rails' adhesion, wheel slide and the shoes' warmth (adhesion.hpp).
void test_adhesion(const Stock& stock) {
    using simulation::RailCondition;
    check(near(simulation::diesel_locomotive_adhesion(0.0f), 0.3, 0.001) && near(simulation::diesel_locomotive_adhesion(40.0f), 0.192, 0.001),
          "a diesel's adhesion by the ПТР: 0.30 standing, 0.19 at 40 km/h");
    check(near(simulation::wheel_rail_adhesion(0.0f), 0.3315, 0.001) && near(simulation::wheel_rail_adhesion(100.0f), 0.2131, 0.001),
          "dry adhesion: 0.33 standing, 0.21 at 100 km/h");
    check(simulation::rails_for_weather(2) == RailCondition::wet && simulation::rails_for_weather(1) == RailCondition::snow &&
              simulation::rails_for_weather(0) == RailCondition::dry,
          "the rails by the weather");
    check(near(simulation::traction_rail_factor(RailCondition::wet), 0.75, 1e-6) && near(simulation::rail_factor(RailCondition::wet), 0.65, 1e-6)
              && near(simulation::traction_rail_factor(RailCondition::ice), simulation::rail_factor(RailCondition::ice), 1e-6)
              && near(simulation::traction_rail_factor(RailCondition::dry), 0.85, 1e-6) && near(simulation::rail_factor(RailCondition::dry), 1.0, 1e-6),
          "wet rails: 0.75 for the traction, 0.65 for the brakes; dry 0.85 for the traction; the rest alike");
    check(near(simulation::ac_locomotive_adhesion(0.0f), 0.36, 0.001) && simulation::ac_locomotive_adhesion(100.0f) < simulation::ac_locomotive_adhesion(0.0f)
              && simulation::ac_locomotive_adhesion(100.0f) > simulation::wheel_rail_adhesion(100.0f),
          "an AC locomotive's adhesion: 0.36 standing, above the plain curve at 100 km/h");
    check(simulation::wet_shoe_factor(formats::BrakeShoe::composite, 1.0f) < simulation::wet_shoe_factor(formats::BrakeShoe::cast_iron, 1.0f),
          "wet composite shoes lose more than cast iron");
    // An emergency on ice: wheels slide; they roll again by the stop.
    {
        // Away on dry rails (on ice the full throttle slips its axles and
        // the train hardly gets going), the ice for the braking.
        Run r(stock, {.rails = RailCondition::dry}, 1500.0);
        r.train.set_brake_model(simulation::BrakeModel::realistic);
        r.driver->reverser = 1;
        r.driver->throttle = r.driver->notches;
        r.run(60.0);
        r.train.set_rails(RailCondition::ice);
        r.driver->throttle = 0;
        r.driver->brake = simulation::DriverHandles::BrakeHandle::emergency;
        bool slid = false;
        // A sliding bogie's wheels stand (they are drawn by CarState::rolled).
        bool stood = true, rolled_on = false;
        for (int i = 0; i < 6000 && r.train.speed() > 0.05; ++i) {
            std::vector<std::array<double, 2>> before;
            for (const auto& car : r.train.cars()) before.push_back(car.rolled);
            r.train.step();
            for (std::size_t c = 0; c < r.train.cars().size(); ++c) {
                const auto& car = r.train.cars()[c];
                slid = slid || car.sliding();
                for (std::size_t b = 0; b < 2; ++b) {
                    const bool moved = std::abs(car.rolled[b] - before[c][b]) > 1e-9;
                    if (car.shoe_state[b].sliding && moved) stood = false;
                    if (!car.shoe_state[b].sliding && moved) rolled_on = true;
                }
            }
        }
        check(stood && rolled_on, "a sliding bogie's wheels stand, the rolling ones turn");
        r.run(2.0);
        bool still = false;
        float distance = 0.0f;
        for (const auto& car : r.train.cars()) {
            still = still || car.sliding();
            distance = (std::max)(distance, car.slid);
        }
        check(slid && distance > 1.0f, "an emergency on ice slides the wheels");
        check(!still, "standing, no wheel slides");
    }
    // Wheel slip with openRTS's limit (rails other than "as RTS"): full
    // throttle on ice slips the axles, the first of each bogie the most
    // loaded against its grip; the force falls; let go, they grip again.
    {
        Run r(stock, {.rails = RailCondition::ice}, 1500.0);
        r.driver->reverser = 1;
        r.driver->throttle = r.driver->notches;
        r.run(3.0);
        const auto& engine = r.train.cars().front();
        check(engine.axles >= 2 && engine.wheelslip != 0, "full throttle on ice slips the axles (" + std::to_string(engine.axles) + " axles, bits "
                                                          + std::to_string(engine.wheelslip) + ")");
        if (engine.axles >= 4) {
            const bool flipped = engine.flipped;
            const float lead = std::abs(engine.slip_ratio[flipped ? 1 : 0]), trail = std::abs(engine.slip_ratio[flipped ? 0 : 1]);
            check(lead > trail, "the bogie's first axle the nearest its grip (" + std::to_string(lead) + " against " + std::to_string(trail) + ")");
        }
        Run dry(stock, {.rails = RailCondition::dry}, 1500.0);
        dry.driver->reverser = 1;
        dry.driver->throttle = dry.driver->notches;
        dry.run(3.0);
        check(std::abs(dry.train.cars().front().force) > std::abs(r.train.cars().front().force) * 1.5f, "on ice the slipping engine pulls far less");
        r.driver->throttle = 0;
        r.run(1.0);
        check(r.train.cars().front().wheelslip == 0, "the throttle off, the wheels grip again");
        // As RTS: its own limit, the axles' shares not given.
        Run rts(stock, {.rails = RailCondition::rts}, 1500.0);
        rts.driver->reverser = 1;
        rts.driver->throttle = rts.driver->notches;
        rts.run(3.0);
        check(rts.train.cars().front().axles == 0, "with the rails as RTS, RTS's limit");
    }
    // Dry rails, the same emergency: no slide.
    {
        Run r(stock, {.rails = RailCondition::dry}, 1500.0);
        r.train.set_brake_model(simulation::BrakeModel::realistic);
        r.driver->reverser = 1;
        r.driver->throttle = r.driver->notches;
        r.run(60.0);
        r.driver->throttle = 0;
        r.driver->brake = simulation::DriverHandles::BrakeHandle::emergency;
        bool slid = false;
        for (int i = 0; i < 6000 && r.train.speed() > 0.05; ++i) {
            r.train.step();
            for (const auto& car : r.train.cars()) slid = slid || car.sliding();
        }
        check(!slid, "an emergency on dry rails slides nothing");
    }
    // Rain wets the shoes; braking warms and dries them.
    {
        // Standing in the rain, then away for a minute (the track is 3 km).
        Run r(stock, {.rails = RailCondition::wet}, 1200.0);
        r.train.set_brake_model(simulation::BrakeModel::realistic);
        r.run(240.0);
        r.driver->reverser = 1;
        r.driver->throttle = r.driver->notches;
        // Away on dry rails (wet ones slip the full throttle's axles); the
        // shoes dry over minutes, a minute leaves them soaked.
        r.train.set_rails(RailCondition::dry);
        r.run(60.0);
        r.train.set_rails(RailCondition::wet);
        const float soaked = r.train.cars()[3].shoe_state[0].wet;
        check(soaked > 0.8f, "rain soaks the shoes while they do not brake");
        r.driver->throttle = 0;
        r.driver->brake = simulation::DriverHandles::BrakeHandle::service;
        r.run(4.0);
        r.driver->brake = simulation::DriverHandles::BrakeHandle::lap_feed;
        float hottest = 0.0f;
        for (int i = 0; i < 400 && r.train.speed() > 1.0; ++i) {
            r.train.step();
            hottest = (std::max)(hottest, r.train.cars()[3].shoe_state[0].heat);
        }
        std::cerr << "  shoes: soaked " << soaked << ", hottest +" << hottest << " K, then wet " << r.train.cars()[3].shoe_state[0].wet
                  << ", speed " << r.train.speed() * 3.6 << " km/h, cylinder " << r.train.cars()[3].cylinder << '\n';
        // Composite shoes: the wheel takes nearly all the heat (a few K);
        // their faces dry all the same.
        check(hottest > 2.0f && hottest < 30.0f, "braking warms the composite shoes a little");
        check(r.train.cars()[3].shoe_state[0].wet < soaked - 0.2f, "warm shoes dry");
    }
    // The brake force limited to real stock's: less at the engine, none at a wagon below it.
    {
        Run plain(stock, {.rails = RailCondition::dry}, 1500.0);
        Run limited(stock, {.rails = RailCondition::dry, .limit_brake_force = true}, 1500.0);
        for (auto* r : {&plain, &limited}) {
            r->train.set_brake_model(simulation::BrakeModel::realistic);
            r->driver->independent = 3.0f;
            r->run(10.0);
        }
        const float engine_plain = plain.train.cars().front().brake_force;
        const float engine_limited = limited.train.cars().front().brake_force;
        const float limit = simulation::shoe_force_limit(formats::BrakeShoe::cast_iron) * 100000.0f * 10.0f *
                            simulation::shoe_factor(formats::BrakeShoe::cast_iron, 0.0f, 3.0f / 3.79f) * 3.0f / 3.79f *
                            simulation::TrainSettings::brake_force_base;
        check(engine_limited < engine_plain && near(engine_limited, limit, limit * 0.05),
              "the limit brings the engine's 100 kN down to real stock's");
        check(simulation::shoe_force_limit(formats::BrakeShoe::cast_iron) < simulation::shoe_force_limit(formats::BrakeShoe::composite),
              "cast iron's limit is the lower (its grip rises more at a stop)");
    }
    // ORTSBrakeForce: the realistic air takes it (the limit leaves it be),
    // RTS's model keeps MaxBrakeForce.
    {
        Stock own = stock;
        own.engine.brakes.realistic_brake_force = 50000.0f;
        const float share = 3.0f / own.engine.brakes.cylinder_pressure_for_max_force;
        for (const bool limit : {false, true}) {
            Run r(own, {.rails = RailCondition::dry, .limit_brake_force = limit}, 1500.0);
            r.train.set_brake_model(simulation::BrakeModel::realistic);
            r.driver->independent = 3.0f;
            r.run(10.0);
            const float expected = share * 50000.0f * simulation::shoe_factor(formats::BrakeShoe::cast_iron, 0.0f, share) *
                                   simulation::TrainSettings::brake_force_base;
            check(near(r.train.cars().front().brake_force, expected, expected * 0.03),
                  limit ? "ORTSBrakeForce stays under the limit" : "the realistic air brakes with ORTSBrakeForce");
        }
        Run rts(own, {}, 1500.0);
        rts.driver->independent = 3.0f;
        rts.run(10.0);
        check(near(rts.train.cars().front().brake_force, share * 100000.0f, 1500.0), "RTS's model keeps MaxBrakeForce");
    }
    // RTS's load modes are in its files: an empty car's MaxBrakeForce is its
    // empty mode's full application (brake_force_pressure), not cut again
    // by the 483's 1.5 atm (a MaDaDev empty gondola: 24 kN, braked with 9).
    {
        Stock empty = stock;
        empty.wagon.mass = 23000.0f;
        empty.wagon.brakes.max_brake_force = 24000.0f;
        Run r(empty, {.rails = RailCondition::dry}, 1500.0);
        r.train.set_brake_model(simulation::BrakeModel::realistic);
        r.run(240.0);
        r.driver->brake = simulation::DriverHandles::BrakeHandle::service;
        r.run(12.0);
        r.driver->brake = simulation::DriverHandles::BrakeHandle::lap_feed;
        r.run(20.0);
        const auto& car = r.train.cars()[3];
        const float share = car.cylinder / simulation::brake_force_pressure(empty.wagon);
        const float expected = share * 24000.0f * simulation::shoe_factor(formats::BrakeShoe::composite, 0.0f, share) *
                              simulation::TrainSettings::brake_force_base;
        std::cerr << "  empty car: cylinder " << car.cylinder << " atm, share " << share << ", force " << car.brake_force / 1000.0f
                  << " kN (expected " << expected / 1000.0f << ")\n";
        check(car.cylinder < 1.7f && share > 0.85f, "an empty car's full service fills its empty mode's cylinder");
        check(near(car.brake_force, expected, expected * 0.03) && car.brake_force > 0.8f * 24000.0f,
              "an empty car brakes with its own file's force");
    }
    // Wooden shoes: a bogie dragged at 60 km/h with 20 kN smoulders, catches
    // fire and burns away; other shoes never burn; new ones are new.
    {
        check(formats::brake_shoe_from("Wood") == formats::BrakeShoe::wood && std::string(formats::brake_shoe_name(formats::BrakeShoe::wood)) == "wood",
              "wood by its name");
        const auto drag = [](const formats::BrakeShoe shoe, simulation::ShoeState& state, const float force, const float seconds) {
            const simulation::BogieBrake bogie{.shoe = shoe,
                                               .share = 0.5f,
                                               .force = force,
                                               .standing_force = force * 2.0f,
                                               .weight = 400000.0f,
                                               .rails = 1.0f,
                                               .wetness = 0.0f,
                                               .speed_kmh = 60.0f};
            bool smouldered = false, alight = false;
            for (int i = 0; i < static_cast<int>(seconds / 0.05f); ++i) {
                (void)simulation::step_bogie_brake(state, bogie, 0.05f);
                smouldered = smouldered || state.heat >= simulation::wood_smoulders;
                alight = alight || state.burning;
            }
            return std::pair{smouldered, alight};
        };
        simulation::ShoeState wood;
        const auto [smouldered, alight] = drag(formats::BrakeShoe::wood, wood, 20000.0f, 60.0f);
        std::cerr << "  wood: smouldered " << smouldered << ", alight " << alight << ", worn " << wood.wear << ", +" << wood.heat << " K\n";
        check(smouldered && alight && wood.wear > 0.0f, "wooden shoes dragged smoulder and catch fire");
        (void)drag(formats::BrakeShoe::wood, wood, 0.0f, 150.0f);
        check(wood.wear >= 1.0f && !wood.burning, "alight, they burn away");
        simulation::ShoeState iron;
        const auto [hot, burnt] = drag(formats::BrakeShoe::cast_iron, iron, 20000.0f, 60.0f);
        check(!burnt && iron.wear == 0.0f, "cast iron never burns");
        // A share of the heat (the wheel takes the rest) into some 100 kg of
        // iron: a minute dragged at 20 kN, 60 km/h warms them by about 100 K
        // (until 2026-11-15 all of it into 25 kJ/K: some 1200 K, held at 800).
        std::cerr << "  cast iron dragged a minute: +" << iron.heat << " K\n";
        check(iron.heat > 50.0f && iron.heat < 200.0f, "cast iron dragged a minute warms by about 100 K");
        Run r(stock, {}, 1500.0);
        r.train.set_brake_shoes(3, {formats::BrakeShoe::wood, formats::BrakeShoe::wood});
        r.train.replace_brake_shoes(3, 0);
        check(r.train.cars()[3].shoe_state[0].wear == 0.0f && !r.train.cars()[3].shoe_state[0].burning, "new shoes are new");
    }
    // RTS's rails: the traction limit stays the .eng's.
    {
        Run dry(stock, {.rails = RailCondition::rts}, 1500.0);
        Run wet(stock, {.rails = RailCondition::wet}, 1500.0);
        for (auto* r : {&dry, &wet}) {
            r->driver->reverser = 1;
            r->driver->throttle = r->driver->notches;
            r->run(10.0);
        }
        check(wet.train.speed() <= dry.train.speed(), "wet rails pull no faster than RTS's");
    }
}

void test_uncouple(const Stock& stock) {
    {
        Run r(stock, {}, 1500.0);
        const auto old_rear = *r.train.rear_end();
        const auto cars = r.train.cars().size();
        auto cut = r.train.uncouple(4, true, true);
        check(cut != nullptr && cut->cars().size() == cars - 4 && r.train.cars().size() == 4, "uncoupling splits the cars");
        check(cut && cut->rear_end()->node() == old_rear.node() && near(cut->rear_end()->offset(), old_rear.offset(), 0.01),
              "the cut keeps the old rear end");
        if (cut) {
            auto walker = *cut->front_end();
            const auto gap_to_front = *r.train.rear_end();
            check(near(walker.offset(), gap_to_front.offset(), 1.0), "the cut's front is at the train's new rear");
        }
        for (int i = 0; i < 100; ++i) {
            r.train.step();
            if (cut) cut->step();
        }
        check(r.train.cars().back().pipe > 4.5f && cut && cut->cars().front().pipe > 4.5f,
              "closed end cocks keep both parts charged");
    }
    {
        Run r(stock, {}, 1500.0);
        auto cut = r.train.uncouple(4, false, false);
        for (int i = 0; i < 100; ++i) {
            r.train.step();
            if (cut) cut->step();
        }
        // At the cut both open ends empty fast; farther cars follow slower.
        check(r.train.cars().back().pipe < 1.0f && cut && cut->cars().front().pipe < 1.0f, "open pipe ends vent both parts");
        check(cut && cut->cars().front().cylinder > 2.0f && cut->cars().back().pipe < 3.0f, "the vented cut brakes");
    }
}

// The world of trains' step (docs/car-architecture.md step 5 part 5: the
// viewer's and the server's): two trains of the owner's meet and couple, the
// hook merges the owner's runs and the step goes on with the one left; the
// physics' events come to the owner.
void test_step_world(const Stock& stock) {
    auto network = simulation::straight_test_track(3000.0);
    std::vector<std::unique_ptr<simulation::TrainRun>> owned;
    for (int k = 0; k < 2; ++k) {
        auto run = std::make_unique<simulation::TrainRun>();
        run->train = std::make_unique<simulation::Train>(stock.cars(3));
        owned.push_back(std::move(run));
    }
    auto& ahead = *owned[0]->train;
    auto& behind = *owned[1]->train;
    check(ahead.place(*network, 1, 1500.0, true), "step_world: ahead placed");
    check(behind.place(*network, 1, ahead.rear_end()->offset() - 5.0, true), "step_world: behind placed");
    const auto cars = ahead.cars().size() + behind.cars().size();
    behind.add_velocity(1.0f);
    simulation::Dispatcher dispatcher(*network);
    simulation::SpeedLimits limits(*network, 0.0f);
    int couplings = 0, others = 0;
    simulation::WorldHooks hooks;
    hooks.met = [&](const simulation::ContactResult& result) {
        if (result.outcome != simulation::ContactOutcome::coupled) {
            ++others;
            return false;
        }
        ++couplings;
        std::erase_if(owned, [&](const auto& run) { return run->train.get() == result.absorbed; });
        return true;
    };
    std::size_t moved_after = 0;
    hooks.event = [&](std::size_t, const simulation::TrainEvent&) {};
    const auto runs = [&] {
        std::vector<simulation::TrainRun*> out;
        for (auto& run : owned) out.push_back(run.get());
        return out;
    };
    const simulation::TrainWorld world{.dispatcher = dispatcher, .signals = nullptr, .limits = limits};
    for (int i = 0; i < 200 && couplings == 0; ++i) simulation::step_world(runs, world, hooks);
    check(couplings == 1 && others == 0, "step_world: the trains met once and coupled");
    check(owned.size() == 1 && owned[0]->train->cars().size() == cars, "step_world: the owner kept one run with every car");
    const double at = owned.empty() ? 0.0 : owned[0]->train->front_end()->offset();
    for (int i = 0; i < 20; ++i) simulation::step_world(runs, world, hooks);
    if (!owned.empty() && std::abs(owned[0]->train->front_end()->offset() - at) > 0.01) moved_after = 1;
    check(owned.size() == 1 && moved_after == 1 && couplings == 1, "step_world: the coupled train steps on, moving");
}

// Light cars with a low DerailBufferForce (the 750 mm stock's 30-40 kN): a
// light engine running into a cut at 10 km/h collides, the impact over
// their DerailBufferForce, but each end car takes only its share (the other
// train's mass over both, RTS 0x58A07C): nobody comes off, and a gentle push
// then couples (testers 2026-12-05: they came off at some 5 km/h by the
// whole impact and coupled no more).
void test_light_contacts() {
    const auto light = [](const char* type, const char* mass, const char* derail, const char* extra, const char* lock = "0.01m/s") {
        return formats::parse_wagon(std::string("Wagon ( c\n Type ( ") + type + " )\n Mass ( " + mass + " )\n" + R"(
    Size ( 2.5m 3m 9m )
    WheelRadius ( 0.3m )
    NumWheels ( 4 )
    Coupling ( Type ( Automatic ) Spring ( Stiffness ( 1e6N/m 1.5e6N/m ) Damping ( 1e6N/m/s 1e6N/m/s ) Break ( 1.5e7N 1.5e7N ) r0 ( 10cm 10cm ) ) Velocity ( )"
                                    + std::string(lock) + R"( ) )
    Friction ( 1000 1 0 0 1 )
    Adheasion ( 0.2 0.3 2 0 )
    DerailBufferForce ( )" + std::string(derail) + R"( )
))" + extra);
    };
    const auto engine = light("Engine", "15t", "100kN", "Engine ( e Type ( Diesel ) MaxPower ( 200kW ) MaxForce ( 60kN ) )");
    const auto wagon = light("Freight", "6.5t", "30kN", "");
    const auto meet = [&](const float speed) {
        auto network = simulation::straight_test_track(3000.0);
        std::vector<simulation::CarSetup> cut(10, simulation::CarSetup{.definition = &wagon});
        simulation::Train ahead(cut);
        simulation::Train behind(std::vector<simulation::CarSetup>{{.definition = &engine}});
        std::string error;
        check(ahead.place(*network, 1, 1500.0, true, &error), "light: the cut placed: " + error);
        check(behind.place(*network, 1, ahead.rear_end()->offset() - 0.1, true, &error), "light: the engine placed: " + error);
        behind.add_velocity(speed);
        std::vector<simulation::ContactResult> results;
        std::array<simulation::Train*, 2> trains{&ahead, &behind};
        for (int i = 0; i < 400 && results.empty(); ++i) {
            results = simulation::resolve_contacts(trains);
            ahead.step();
            behind.step();
        }
        return std::tuple{results.empty() ? simulation::ContactOutcome::buffers : results.front().outcome, ahead.derailed(),
                          behind.derailed(), results.empty() ? 0.0 : results.front().force};
    };
    {
        const auto [outcome, cut_off, engine_off, force] = meet(10.0f / 3.6f);
        check(outcome == simulation::ContactOutcome::collision && force > 30000.0,
              "light: 10 km/h is over their DerailBufferForce: a collision (" + std::to_string(force) + " N)");
        check(!cut_off && !engine_off, "light: at 10 km/h each end car's share keeps it on the rails");
    }
    {
        const auto [outcome, cut_off, engine_off, force] = meet(1.0f / 3.6f);
        check(outcome == simulation::ContactOutcome::coupled && !cut_off && !engine_off, "light: a gentle push couples");
    }
    {
        const auto [outcome, cut_off, engine_off, force] = meet(40.0f / 3.6f);
        check(outcome == simulation::ContactOutcome::collision && cut_off, "light: at 40 km/h the cut's end car comes off");
    }
    // The locks catch at the running train's end's Velocity (RTS 0x424488):
    // the engine (0.01 m/s) running at 1 km/h into a platform whose
    // couplers ask 1 m/s couples; the platform running into the engine at
    // 1 km/h only pushes, too slow for its own locks.
    {
        const auto platform = light("Freight", "6.5t", "400kN", "", "1.0m/s");
        const auto run_in = [&](const bool engine_runs) {
            auto network = simulation::straight_test_track(3000.0);
            simulation::Train ahead(std::vector<simulation::CarSetup>{{.definition = engine_runs ? &platform : &engine}});
            simulation::Train behind(std::vector<simulation::CarSetup>{{.definition = engine_runs ? &engine : &platform}});
            std::string error;
            check(ahead.place(*network, 1, 1500.0, true, &error), "lock speed: ahead placed: " + error);
            check(behind.place(*network, 1, ahead.rear_end()->offset() - 0.3, true, &error), "lock speed: behind placed: " + error);
            behind.add_velocity(1.0f / 3.6f);
            std::array<simulation::Train*, 2> trains{&ahead, &behind};
            std::vector<simulation::ContactResult> results;
            for (int i = 0; i < 400 && results.empty(); ++i) {
                results = simulation::resolve_contacts(trains);
                ahead.step();
                behind.step();
            }
            return results.empty() ? std::optional<simulation::ContactResult>{} : std::optional{results.front()};
        };
        const auto engine_in = run_in(true);
        check(engine_in && engine_in->outcome == simulation::ContactOutcome::coupled,
              "lock speed: the engine running in at 1 km/h couples to a platform asking 1 m/s");
        const auto platform_in = run_in(false);
        check(platform_in && platform_in->outcome == simulation::ContactOutcome::buffers && std::abs(platform_in->lock_speed - 1.0f) < 1e-4f,
              "lock speed: the platform running in at 1 km/h only pushes (its own 1 m/s)");
    }
}

// Two trains meeting: gently they couple, hard they collide, and couplers
// left open after uncoupling only push.
void test_contacts(const Stock& stock) {
    // The trains start `gap` metres apart and the contacts are resolved
    // before each step, so the impact (RTS: the overlap the step would
    // make) is known: closing speed * dt - gap.
    const auto meet = [&](const float speed, const double gap, const bool keep_open) {
        auto network = simulation::straight_test_track(3000.0);
        simulation::Train ahead(stock.cars(3));
        simulation::Train behind(stock.cars(3));
        std::string error;
        check(ahead.place(*network, 1, 1500.0, true, &error), "ahead placed: " + error);
        // 5 m behind the first train's rear end.
        const double rear = ahead.rear_end()->offset();
        check(behind.place(*network, 1, rear - gap, true, &error), "behind placed: " + error);
        if (keep_open) {
            auto cut = behind.uncouple(3, true, true); // open coupler only at the cut, not at the front
            (void)cut;
        }
        behind.add_velocity(speed);
        std::vector<simulation::ContactResult> results;
        std::array<simulation::Train*, 2> trains{&ahead, &behind};
        for (int i = 0; i < 200 && results.empty(); ++i) {
            results = simulation::resolve_contacts(trains);
            ahead.step();
            behind.step();
        }
        return std::tuple{results, ahead.cars().size(), behind.cars().size(), ahead.speed(), behind.speed()};
    };
    {
        const auto [results, ahead_cars, behind_cars, ahead_speed, behind_speed] = meet(1.0f, 5.0, false);
        check(!results.empty() && results.front().outcome == simulation::ContactOutcome::coupled, "a gentle meeting couples");
        check(ahead_cars == 8 && behind_cars == 0, "the coupled train has every car");
    }
    {
        const auto [results, ahead_cars, behind_cars, ahead_speed, behind_speed] = meet(8.0f, 0.05, false);
        check(!results.empty() && results.front().outcome == simulation::ContactOutcome::collision, "a hard meeting collides");
        check(ahead_cars == 4 && behind_cars == 4 && ahead_speed > 1.0 && near(ahead_speed, behind_speed, 0.5),
              "a collision passes the momentum on");
    }
    {
        // The front train's rear coupler was left open by an uncoupling: a
        // gentle meeting only pushes.
        auto network = simulation::straight_test_track(3000.0);
        simulation::Train ahead(stock.cars(4));
        check(ahead.place(*network, 1, 1500.0, true), "ahead placed");
        auto cut = ahead.uncouple(4, true, true);
        cut.reset();
        simulation::Train behind(stock.cars(3));
        check(behind.place(*network, 1, ahead.rear_end()->offset() - 0.02, true), "behind placed");
        behind.add_velocity(1.0f);
        std::array<simulation::Train*, 2> trains{&ahead, &behind};
        const auto results = simulation::resolve_contacts(trains);
        check(!results.empty() && results.front().outcome == simulation::ContactOutcome::buffers,
              "an open coupler does not couple");
        check(ahead.cars().size() == 4 && behind.cars().size() == 4 && ahead.speed() > 0.3, "the trains push each other");
    }
    // Couplers that lock at 0.1 m/s (the ЧС7's, the passenger cars'). A
    // touch below it only pushes the overlap apart and the speeds stay
    // (RTS 0x4FB8CC), so the engine pushing on couples once it closes at
    // 0.1 m/s; the joint starts at its slack, not pressed by r0 (testers,
    // 2026-11-26: a gentle touch never coupled, a harder one jerked hard).
    {
        auto text = wagon_text;
        const std::string r0 = "r0 ( 0.1m 0.1m ) )";
        text.replace(text.find(r0), r0.size(), r0 + " Velocity ( 0.1m/s )");
        const auto locking = formats::parse_wagon(text);
        check(locking.ok() && near(locking.couplings[0].velocity, 0.1, 1e-6), "the coupling Velocity read");
        std::vector<simulation::CarSetup> cars(4, simulation::CarSetup{.definition = &locking});
        auto network = simulation::straight_test_track(3000.0);
        simulation::Train ahead(cars);
        simulation::Train behind(std::vector<simulation::CarSetup>(2, simulation::CarSetup{.definition = &locking}));
        check(ahead.place(*network, 1, 1500.0, true), "locking: ahead placed");
        check(behind.place(*network, 1, ahead.rear_end()->offset() - 0.5, true), "locking: behind placed");
        std::array<simulation::Train*, 2> trains{&ahead, &behind};
        bool touched = false;
        simulation::Train* coupled = nullptr;
        double closing_at = 0.0;
        for (int i = 0; i < 400 && !coupled; ++i) {
            for (const auto& r : simulation::resolve_contacts(trains)) {
                touched = true;
                if (r.outcome == simulation::ContactOutcome::coupled) {
                    coupled = r.survivor;
                    closing_at = behind.cars().front().velocity;
                }
            }
            if (coupled) break;
            // 0.05 m/s till the touch, then 20 kN pushing on.
            if (!touched) behind.add_velocity(0.05f - behind.cars().front().velocity);
            else behind.add_velocity(static_cast<float>(20000.0 / behind.mass() * simulation::train_step));
            ahead.step();
            behind.step();
        }
        check(touched && coupled != nullptr, "a gentle touch, pushed on, couples");
        check(closing_at >= 0.1 && closing_at < 0.2, "it couples at the coupling Velocity");
        if (coupled) {
            const auto& c = coupled->cars();
            const auto joint = 3;
            const double gap = c[joint].offset - c[joint + 1].offset - (c[joint].definition->length + c[joint + 1].definition->length) * 0.5 -
                0.1;
            check(gap > -0.02, "the joint starts at its slack, gap " + std::to_string(gap));
        }
    }
}

// Cars as entities, step 1 (docs/car-architecture.md): a train refers to its
// cars by an ordered list of CarIds that moves with the cars: a cut in the
// middle, the coupling back, a coupling with a train standing tail first and
// a turn keep every car's id with its car, in order, its direction with it.
void test_car_ids(const Stock& stock) {
    using simulation::CarId;
    simulation::CarRegistry registry;
    // Cars with ids; the third flipped (its direction is the car's own).
    // `count` cars: the engine and its wagons.
    const auto made = [&](const std::size_t count, const std::size_t flipped = SIZE_MAX) {
        auto setups = stock.cars(count - 1);
        for (std::size_t i = 0; i < setups.size(); ++i) {
            setups[i].id = registry.create();
            setups[i].flipped = i == flipped;
        }
        return setups;
    };
    const auto flips = [](const simulation::Train& train) {
        std::vector<bool> out;
        for (const auto& car : train.cars()) out.push_back(car.flipped);
        return out;
    };
    const auto ids_of = [](const std::vector<simulation::CarSetup>& setups) {
        std::vector<CarId> out;
        for (const auto& setup : setups) out.push_back(setup.id);
        return out;
    };
    {
        const auto setups = made(5, 2);
        simulation::Train train(setups);
        const auto ids = ids_of(setups);
        check(train.car_ids() == ids, "ids: the train's cars by id, in the setup's order");
        check(train.index_of(ids[3]) == std::optional<std::size_t>{3}, "ids: a car found by its id");
        check(!train.index_of(CarId{}) && !train.index_of(registry.create()), "ids: no id, another car's: not in the train");
        check(flips(train) == std::vector<bool>{false, false, true, false, false}, "ids: the flipped car");
    }
    // Uncoupling in the middle and coupling back.
    {
        auto network = simulation::straight_test_track(3000.0);
        const auto setups = made(5, 2);
        const auto ids = ids_of(setups);
        simulation::Train train(setups);
        check(train.place(*network, 1, 1500.0, true), "ids: placed");
        const auto before = flips(train);
        auto cut = train.uncouple(3, true, false);
        check(cut != nullptr, "ids: cut before car 3");
        if (cut) {
            check(train.car_ids() == std::vector<CarId>(ids.begin(), ids.begin() + 3) &&
                      cut->car_ids() == std::vector<CarId>(ids.begin() + 3, ids.end()),
                  "ids: a cut in the middle: each part its cars' ids, in order");
            check(flips(train) == std::vector<bool>(before.begin(), before.begin() + 3), "ids: the cut: the flipped car still flipped");
            const double gap = train.rear_end()->offset() - cut->front_end()->offset();
            check(train.couple(*cut, false, true, (std::max)(gap, 0.0)), "ids: coupled back");
            check(train.car_ids() == ids && cut->car_ids().empty(), "ids: coupled back: the same ids in the same order");
            check(flips(train) == before, "ids: coupled back: each car's direction as before");
            // Its doors are the car's (kept by its id): wherever the car goes.
            for (std::size_t i = 0; i < ids.size(); ++i) registry.components(ids[i]).doors.groups_open = static_cast<std::uint8_t>(i + 1);
            auto part = train.uncouple(2, true, false);
            bool kept = part != nullptr;
            for (const auto* t : {&train, part.get()}) {
                if (!t) continue;
                for (std::size_t i = 0; i < t->cars().size(); ++i) {
                    const auto at = std::find(ids.begin(), ids.end(), t->cars()[i].id) - ids.begin();
                    kept = kept && registry.components(t->cars()[i].id).doors.groups_open == static_cast<std::uint8_t>(at + 1);
                }
            }
            check(kept, "ids: each car's doors with it after a cut");
        }
    }
    // A train standing tail first: it is coupled reversed, its cars turned.
    {
        auto network = simulation::straight_test_track(3000.0);
        const auto a_setups = made(2);
        const auto b_setups = made(3, 1);
        const auto a_ids = ids_of(a_setups);
        auto b_ids = ids_of(b_setups);
        simulation::Train a(a_setups);
        simulation::Train b(b_setups);
        check(a.place(*network, 1, 1500.0, true), "ids: ahead placed");
        check(b.place(*network, 1, a.rear_end()->offset() - 5.0, true), "ids: behind placed");
        check(b.turn_around(), "ids: behind turned: tail first");
        std::reverse(b_ids.begin(), b_ids.end());
        check(b.car_ids() == b_ids, "ids: a turn reverses the order, the ids with their cars");
        check(flips(b) == std::vector<bool>{true, false, true}, "ids: a turn turns every car");
        // Its rear (its old front) faces the ahead train's rear.
        const double gap = a.rear_end()->offset() - b.rear_end()->offset();
        check(a.couple(b, false, false, (std::max)(std::abs(gap), 0.0)), "ids: coupled with the train tail first");
        auto expected = a_ids;
        expected.insert(expected.end(), b_ids.rbegin(), b_ids.rend());
        check(a.car_ids() == expected, "ids: coupled tail first: its cars reversed behind, each its id");
        // Behind ahead's cars, its cars turned back as they were placed.
        check(flips(a) == std::vector<bool>{false, false, false, true, false}, "ids: coupled tail first: each car's direction its own");
    }
}

} // namespace

// ЭПТ: every car fills at once, the pipe stays charged, I/II release.
void test_ept() {
    using Handle = simulation::DriverHandles::BrakeHandle;
    const Stock stock(true);
    check((stock.wagon.brakes.system & 2) != 0, "EP brake system parses");
    Run r(stock, {}, 1000.0);
    r.run(60.0);
    r.driver->ep_brake = true;
    r.driver->brake = Handle::ep_service;
    r.run(3.0);
    r.driver->brake = Handle::lap_feed;
    r.run(10.0);
    float least = 99.0f;
    float most = 0.0f;
    for (const auto& car : r.train.cars()) {
        least = (std::min)(least, car.cylinder);
        most = (std::max)(most, car.cylinder);
    }
    check(least > 1.0f && most - least < 0.05f, "EP application fills every car to the same pressure");
    // The reservoirs refill from the pipe and IV feeds it only weakly (the
    // ВЛ10к valve), so it sags a little; a pneumatic application to the same
    // cylinder pressure would need about 0.8 atm.
    check(r.train.cars().back().pipe > r.driver->charging_pressure - 0.4f, "the pipe stays near charged under EP braking");
    r.driver->brake = Handle::running;
    r.run(30.0);
    most = 0.0f;
    for (const auto& car : r.train.cars()) most = (std::max)(most, car.cylinder);
    check(most < 0.05f, "II releases the EP brake");
}

// A multiple unit's car's own ЭПТ requests (EngineDemands::ep_hold_own;
// Brakes.dll's BR_MODE 1, each car's EP pressure its own; testers
// 2026-12-12: an ЭП2Д braking by its trailer cars braked its motor cars
// too): on top of the line's command on that car alone, nothing where the
// line does not reach.
void test_ept_own_requests() {
    using Handle = simulation::DriverHandles::BrakeHandle;
    struct Asking final : simulation::CarModule {
        bool hold = false, apply = false;
        [[nodiscard]] std::string_view name() const override { return "asking"; }
        void step(double, const simulation::EngineInputs&, simulation::EngineDemands& demands) override {
            demands = {};
            demands.ep_hold_own = hold;
            demands.ep_apply_own = apply;
        }
    };
    const Stock stock(true);
    simulation::TrainSettings settings;
    settings.brake_model = simulation::BrakeModel::realistic;
    // The driven car, a car asking for the ЭПТ (a trailer car), one asking
    // it to hold (a motor car on its electric brake), two wagons.
    auto cars = stock.cars(2);
    cars.insert(cars.begin() + 1, simulation::CarSetup{.definition = &stock.engine});
    cars.insert(cars.begin() + 1, simulation::CarSetup{.definition = &stock.engine});
    const auto network = simulation::straight_test_track(3000.0);
    simulation::Train train(cars, settings);
    std::string error;
    check(train.place(*network, 1, 2500.0, true, &error), "own ЭПТ: placed: " + error);
    const auto driver = simulation::attach_keyboard_driver(train, 0);
    auto asking = std::make_unique<Asking>();
    auto holding = std::make_unique<Asking>();
    auto* trailer = asking.get();
    auto* motor = holding.get();
    train.set_module(1, std::move(asking));
    train.set_module(2, std::move(holding));
    const auto run = [&](const double seconds) {
        for (int i = 0; i < static_cast<int>(seconds / simulation::train_step); ++i) train.step();
    };
    const auto& c = train.cars();
    const auto cylinders = [&] {
        std::string text;
        for (const auto& car : c) text += " " + std::to_string(car.cylinder);
        return text;
    };
    run(300.0);
    driver->ep_brake = true;
    run(5.0);
    trailer->hold = trailer->apply = true;
    motor->hold = true;
    run(6.0);
    check(c[1].cylinder > 1.5f && c[1].ep_pressure > 1.5f, "own ЭПТ: the car asking applies (" + std::to_string(c[1].ep_pressure) + ")");
    check(c[0].cylinder < 0.1f && c[2].cylinder < 0.1f && c[3].cylinder < 0.1f && c[4].cylinder < 0.1f && c[2].ep_pressure < 0.01f,
          "own ЭПТ: the line released, every other car too:" + cylinders());
    check(c[2].ep_command == simulation::EpCommand::hold && c[0].ep_command == simulation::EpCommand::release,
          "own ЭПТ: the hold on the car holding alone");
    // The driver's VЭ: the line's apply reaches every car, the one holding too.
    driver->brake = Handle::ep_service;
    run(2.0);
    driver->brake = Handle::lap_feed;
    run(3.0);
    check(c[0].cylinder > 0.5f && c[2].cylinder > 0.5f && c[4].cylinder > 0.5f, "own ЭПТ: the line's apply on every car:" + cylinders());
    // The ЭПТ off: no line, the requests do nothing.
    driver->brake = Handle::running;
    driver->ep_brake = false;
    run(60.0);
    check(c[1].cylinder < 0.1f && c[1].ep_pressure < 0.01f, "own ЭПТ: the line off, the car asking released too:" + cylinders());
}

// The 395's VI applies the ЭПТ as V does, the pipe vented besides (its
// controller, Крылов 1983 §25; testers 2026-12-17: in VI the ЭПТ added
// nothing): each car's 305 fills its РК from its own ЗР, ahead of the 292's
// emergency filling. The realistic air and the physical one.
void test_ept_emergency() {
    using Handle = simulation::DriverHandles::BrakeHandle;
    const Stock stock(true);
    for (const bool physical : {false, true}) {
        const std::string name = physical ? "physical" : "realistic";
        simulation::TrainSettings settings;
        settings.brake_model = simulation::BrakeModel::realistic;
        settings.physical_air = physical;
        struct Result {
            float cylinder = 99.0f, chamber = 99.0f; // the wagons' least
        };
        const auto vi = [&](const bool ep) {
            Run r(stock, settings, 1000.0, 6);
            r.run(300.0);
            r.driver->ep_brake = ep;
            r.run(1.0);
            r.driver->brake = Handle::emergency;
            r.run(2.0);
            Result out;
            for (std::size_t i = 1; i < r.train.cars().size(); ++i) {
                out.cylinder = (std::min)(out.cylinder, r.train.cars()[i].cylinder);
                out.chamber = (std::min)(out.chamber, r.train.cars()[i].ep_pressure);
            }
            return out;
        };
        const auto with_ep = vi(true);
        const auto without = vi(false);
        std::cerr << "  ЭПТ in VI (" << name << "), 2 s: wagons' cylinders at least " << with_ep.cylinder << " (РК " << with_ep.chamber
                  << "), without the ЭПТ " << without.cylinder << '\n';
        check(with_ep.chamber > 1.0f, name + ": VI with the ЭПТ fills every car's РК (" + std::to_string(with_ep.chamber) + ")");
        // The physical 305's switching valve takes the higher side: no less.
        check(physical ? with_ep.cylinder >= without.cylinder - 0.05f : with_ep.cylinder > without.cylinder + 0.3f,
              name + ": VI with the ЭПТ fills the cylinders ahead of the emergency alone (" + std::to_string(with_ep.cylinder) + " / " +
                  std::to_string(without.cylinder) + ")");
    }
}

// openRTS's stability on the RTS model: an overcharge removed at the
// stabiliser's pace creeps the cylinders on without it (as RTS), not with it;
// a service step still brakes with it.
// openRTS's couplers: the Ш-1-ТМ draft gear (draft_gear.hpp) and a freight
// train on it (testers 2026-12-10: no spring-back after the locomotive's
// brake is released).
// openRTS's couplers' swing: each side at least this (N).
constexpr float coupler_swing_least_for_test = simulation::coupler_swing_least;

void test_draft_gears() {
    using formats::DraftGear;
    check(formats::draft_gear_from("Ш-1-ТМ") == DraftGear::sh1tm && formats::draft_gear_from("sh-1-tm") == DraftGear::sh1tm &&
              formats::draft_gear_from("ш1тм") == DraftGear::sh1tm,
          "draft gear names");
    check(formats::draft_gear_from("none") == DraftGear::file && !formats::draft_gear_from("Р-3П"), "draft gear: none, unknown");
    check(formats::draft_gear_from("Р-2П") == DraftGear::r2p && formats::draft_gear_from("р-2п") == DraftGear::r2p &&
              formats::draft_gear_from("R-2P") == DraftGear::r2p && formats::draft_gear_from("Р-5П") == DraftGear::r5p &&
              formats::draft_gear_from("r5p") == DraftGear::r5p && formats::draft_gear_from("passenger") == DraftGear::passenger,
          "draft gear names: Р-2П, Р-5П, passenger");
    check(std::string(formats::draft_gear_name(DraftGear::r5p)) == "Р-5П" && !simulation::draft_gear_profile(DraftGear::passenger),
          "Р-5П's name; passenger is no profile of its own");
    const auto& gear = simulation::sh1tm_sergeev();
    check(gear.full_cycle() && !simulation::sh1tm_osipov_loading().full_cycle(), "Osipov's curve is no full cycle");
    check(near(gear.loading_at(0.0), 200000.0, 1.0) && near(gear.loading_at(0.04), 800000.0, 1.0) &&
              near(gear.loading_at(0.07), 2000000.0, 1.0) && near(gear.unloading_at(0.06), 148000.0, 1.0),
          "Sergeev's points");
    // A whole cycle 0 -> 70 mm -> 0: the work in, back and the loop.
    {
        simulation::DraftGearState state;
        double in = 0.0, back = 0.0, peak = 0.0, preload_travel = -1.0;
        const int steps = 7000;
        double last = 0.0;
        for (int i = 1; i <= steps; ++i) {
            const double x = 0.07 * i / steps;
            const double f = simulation::draft_gear_force(gear, state, x);
            in += 0.5 * (f + last) * (0.07 / steps);
            last = f;
            peak = (std::max)(peak, f);
            if (preload_travel < 0.0 && f >= 199999.0) preload_travel = x;
        }
        for (int i = steps - 1; i >= 0; --i) {
            const double x = 0.07 * i / steps;
            const double f = simulation::draft_gear_force(gear, state, x);
            back += 0.5 * (f + last) * (0.07 / steps);
            last = f;
        }
        std::cerr << "  Ш-1-ТМ cycle: in " << in / 1000.0 << " kJ, back " << back / 1000.0 << " kJ, loop " << (in - back) / 1000.0
                  << " kJ, peak " << peak / 1e6 << " MN, preload held to " << preload_travel * 1000.0 << " mm" << std::endl;
        check(near(in, 62000.0, 1500.0), "the work of compression about 62 kJ");
        // 54.8 kJ by the points; the frames' give rounds off D → E (about
        // 6 mm a gear at 287 MN/m).
        check(near(in - back, 50000.0, 2000.0), "the loop about 50 kJ");
        check(near(peak, 2000000.0, 1.0) && preload_travel > 0.0 && preload_travel < 0.001, "peak 2 MN, the preload within 1 mm");
        check(near(state.force, 0.0, 1.0), "back to nothing at 0");
    }
    // Past the stroke: the closed gear's stop.
    {
        simulation::DraftGearState state;
        for (int i = 1; i <= 80; ++i) static_cast<void>(simulation::draft_gear_force(gear, state, 0.001 * i));
        check(state.force > 2000000.0 + simulation::car_frame_stiffness * 0.009, "past the stroke the frames' stop");
    }
    // A freight train: pulled, then braked by its locomotive alone, then
    // released. RTS's springs push the head on after the release; the
    // gears give back little.
    const auto with_gear = [](std::string text) {
        const std::string at = "Mass (";
        text.insert(text.find(at), "ORTSDraftGear ( Ш-1-ТМ )\n ");
        return text;
    };
    struct GearStock {
        formats::WagonDefinition engine = formats::parse_wagon(engine_text);
        formats::WagonDefinition wagon = formats::parse_wagon(wagon_text);
    };
    GearStock geared;
    geared.engine = formats::parse_wagon(with_gear(engine_text));
    geared.wagon = formats::parse_wagon(with_gear(wagon_text));
    check(geared.engine.draft_gear == DraftGear::sh1tm && geared.wagon.draft_gear == DraftGear::sh1tm, "ORTSDraftGear read");
    const auto rebound = [&](const simulation::CouplerModel model, double& peak_force, double& longest, const int condition = 0) {
        std::vector<simulation::CarSetup> cars{{.definition = &geared.engine}};
        for (int i = 0; i < 40; ++i) cars.push_back({.definition = &geared.wagon});
        simulation::TrainSettings settings;
        settings.coupler_model = model;
        auto network = simulation::straight_test_track(6000.0);
        simulation::Train train(cars, settings);
        if (condition != 0) train.set_brake_condition(condition, 3u);
        std::string error;
        check(train.place(*network, 1, 5000.0, true, &error), "draft gear train placed: " + error);
        auto driver = simulation::attach_keyboard_driver(train);
        if (model == simulation::CouplerModel::openrts) check(train.draft_gears_everywhere(), "every joint has its gears");
        const auto steps = [&](const double seconds, const std::function<void()>& each) {
            for (int i = 0; i < static_cast<int>(seconds / simulation::train_step); ++i) {
                train.step();
                each();
            }
        };
        peak_force = 0.0;
        longest = 0.0;
        const auto watch = [&] {
            for (std::size_t i = 0; i + 1 < train.cars().size(); ++i)
                peak_force = (std::max)(peak_force, static_cast<double>(std::abs(train.cars()[i].coupler_force)));
            longest = (std::max)(longest, train.cars().front().offset - train.cars().back().offset);
        };
        steps(60.0, [] {});
        driver->reverser = 1;
        driver->throttle = 10;
        steps(40.0, watch);
        driver->throttle = 0;
        driver->independent = 4.0f;
        steps(12.0, watch);
        driver->independent = 0.0f;
        const double at_release = train.cars().front().velocity;
        double fastest = at_release;
        steps(10.0, [&] {
            watch();
            fastest = (std::max)(fastest, static_cast<double>(train.cars().front().velocity));
        });
        for (const auto& car : train.cars()) check(std::isfinite(car.velocity), "draft gear train finite");
        return fastest - at_release;
    };
    double rts_force = 0.0, rts_long = 0.0, own_force = 0.0, own_long = 0.0;
    const double rts = rebound(simulation::CouplerModel::rts, rts_force, rts_long);
    const double own = rebound(simulation::CouplerModel::openrts, own_force, own_long);
    std::cerr << "  head's speed-up after the release: RTS " << rts << " m/s (peak " << rts_force / 1000.0 << " kN), Ш-1-ТМ " << own
              << " m/s (peak " << own_force / 1000.0 << " kN); length RTS " << rts_long << " m, Ш-1-ТМ " << own_long << " m" << std::endl;
    check(own < rts, "the gears spring the head back less than RTS's springs");
    // The pairs' play by the train's condition (10-15 mm at 10, 20-25 at 1).
    double new_force = 0.0, new_long = 0.0, worn_force = 0.0, worn_long = 0.0;
    const double fresh = rebound(simulation::CouplerModel::openrts, new_force, new_long, 10);
    const double worn = rebound(simulation::CouplerModel::openrts, worn_force, worn_long, 1);
    std::cerr << "  Ш-1-ТМ by the condition: 10 peak " << new_force / 1000.0 << " kN, length " << new_long << " m, speed-up " << fresh
              << " m/s; 1 peak " << worn_force / 1000.0 << " kN, length " << worn_long << " m, speed-up " << worn << " m/s" << std::endl;
    check(worn_long > new_long + 0.2 && worn < rts, "worn couplers: a longer train, still no spring back");
    // openRTS's couplers' swing and jerks (testers 2026-12-13): the limits
    // by the condition; a train pulled, braked by its locomotive, then
    // pulled again: each joint heard as it is pulled out; a swing past the
    // condition's limit breaks the coupler (TrainEvent::amount, MN), none
    // from 7 up; RTS's couplers neither.
    check(simulation::coupler_swing_limit(1) == 450000.0f && simulation::coupler_swing_limit(2) == 500000.0f &&
              simulation::coupler_swing_limit(3) == 550000.0f && simulation::coupler_swing_limit(4) == 600000.0f &&
              simulation::coupler_swing_limit(5) == 650000.0f && simulation::coupler_swing_limit(6) == 700000.0f &&
              simulation::coupler_swing_limit(7) == 0.0f && simulation::coupler_swing_limit(0) == 0.0f,
          "the swing's limits: 0.45 .. 0.70 MN at 1-6, none from 7");
    struct Swung {
        std::size_t jerks = 0, swing_breaks = 0, jerking_joints = 0;
        float largest = 0.0f, first_break = 0.0f;
    };
    const auto swinging = [&](const simulation::CouplerModel model, const int condition) {
        Swung out;
        std::vector<simulation::CarSetup> cars{{.definition = &geared.engine}};
        for (int i = 0; i < 40; ++i) cars.push_back({.definition = &geared.wagon});
        simulation::TrainSettings settings;
        settings.coupler_model = model;
        auto network = simulation::straight_test_track(6000.0);
        simulation::Train train(cars, settings);
        train.set_brake_condition(condition, 3u);
        std::string error;
        check(train.place(*network, 1, 5000.0, true, &error), "swing train placed: " + error);
        auto driver = simulation::attach_keyboard_driver(train);
        std::set<std::uint32_t> jerked;
        const auto steps = [&](const double seconds) {
            for (int i = 0; i < static_cast<int>(seconds / simulation::train_step); ++i) {
                train.step();
                for (const auto& e : train.take_events()) {
                    if (e.kind == simulation::TrainEventKind::coupler_jerk) {
                        ++out.jerks;
                        jerked.insert(e.car);
                    }
                    if (e.kind == simulation::TrainEventKind::coupler_break && e.amount > 0.0f && out.swing_breaks++ == 0) out.first_break = e.amount;
                }
            }
        };
        steps(60.0);
        driver->reverser = 1;
        driver->throttle = 10;
        steps(30.0);
        driver->throttle = 0;
        driver->independent = 4.0f;
        steps(12.0);
        driver->independent = 0.0f;
        driver->throttle = 10;
        steps(15.0);
        out.largest = train.largest_swing().swing;
        out.jerking_joints = jerked.size();
        return out;
    };
    const auto good = swinging(simulation::CouplerModel::openrts, 10);
    const auto bad = swinging(simulation::CouplerModel::openrts, 1);
    const auto old = swinging(simulation::CouplerModel::rts, 1);
    std::cerr << "  swing: condition 10 largest " << good.largest / 1e6f << " MN, " << good.jerks << " jerks at " << good.jerking_joints
              << " joints, " << good.swing_breaks << " breaks; condition 1 largest " << bad.largest / 1e6f << " MN, " << bad.swing_breaks
              << " breaks (first at " << bad.first_break << " MN); RTS's " << old.jerks << " jerks, " << old.largest << std::endl;
    check(good.largest > coupler_swing_least_for_test && good.swing_breaks == 0, "condition 10: a swing measured, no break by it");
    check(good.jerking_joints >= 30, "the train pulled out: most joints jerk");
    check(bad.largest >= 450000.0f ? bad.swing_breaks > 0 && bad.first_break >= 0.45f : bad.swing_breaks == 0,
          "condition 1: a break exactly where the swing reaches 0.45 MN");
    check(old.jerks == 0 && old.largest == 0.0f && old.swing_breaks == 0, "RTS's couplers: no swing, no jerks");
    // Either couplers move the train alike once its joints have settled:
    // the gears' sub-steps once carried the step's average velocity on, and
    // the train got half of every force (a = F / 2m: half the speed after a
    // pull, half the speed lost to the brakes; testers 2026-12-12).
    const auto pulled = [&](const simulation::CouplerModel model, double& braked) {
        std::vector<simulation::CarSetup> cars{{.definition = &geared.engine}};
        for (int i = 0; i < 40; ++i) cars.push_back({.definition = &geared.wagon});
        simulation::TrainSettings settings;
        settings.coupler_model = model;
        auto network = simulation::straight_test_track(6000.0);
        simulation::Train train(cars, settings);
        std::string error;
        check(train.place(*network, 1, 5000.0, true, &error), "pulled train placed: " + error);
        auto driver = simulation::attach_keyboard_driver(train);
        const auto steps = [&](const double seconds) {
            for (int i = 0; i < static_cast<int>(seconds / simulation::train_step); ++i) train.step();
        };
        // The train's speed: its momentum over its mass (the joints' own
        // forces cancel in it, the slack running in or out does not count).
        const auto speed_of = [&] {
            double momentum = 0.0, mass = 0.0;
            for (const auto& car : train.cars()) {
                momentum += car.definition->mass * static_cast<double>(car.velocity);
                mass += car.definition->mass;
            }
            return momentum / mass;
        };
        steps(60.0);
        driver->reverser = 1;
        driver->throttle = 10;
        steps(40.0);
        const double speed = speed_of();
        driver->throttle = 0;
        driver->independent = 4.0f;
        steps(15.0);
        braked = speed - speed_of();
        return speed;
    };
    double rts_braked = 0.0, own_braked = 0.0;
    const double rts_speed = pulled(simulation::CouplerModel::rts, rts_braked);
    const double own_speed = pulled(simulation::CouplerModel::openrts, own_braked);
    std::cerr << "  after a 40 s pull: RTS " << rts_speed << " m/s, Ш-1-ТМ " << own_speed << " m/s; lost to the brake in 15 s: RTS "
              << rts_braked << ", Ш-1-ТМ " << own_braked << std::endl;
    check(rts_speed > 1.0 && std::abs(own_speed - rts_speed) < 0.02 * rts_speed, "the gears pass the whole pull (a = F / m)");
    check(rts_braked > 0.3 && std::abs(own_braked - rts_braked) < 0.05 * rts_braked, "the gears pass the whole brake force");

    // The passenger cars' rubber gears (experimental estimates, testers
    // 2026-12-12): the books' energies, 45 % taken, the Р-5П's force at the
    // same energy 20-25 % below the Р-2П's.
    const auto cycle = [](const simulation::DraftGearProfile& profile, double& taken) {
        simulation::DraftGearState state;
        double in = 0.0, back = 0.0, last = 0.0;
        const int steps = 8000;
        for (int i = 1; i <= steps; ++i) {
            const double x = profile.stroke * i / steps;
            const double f = simulation::draft_gear_force(profile, state, x);
            in += 0.5 * (f + last) * (profile.stroke / steps);
            last = f;
        }
        for (int i = steps - 1; i >= 0; --i) {
            const double x = profile.stroke * i / steps;
            const double f = simulation::draft_gear_force(profile, state, x);
            back += 0.5 * (f + last) * (profile.stroke / steps);
            last = f;
        }
        taken = (in - back) / in;
        return in;
    };
    const auto force_at = [](const simulation::DraftGearProfile& profile, const double energy) {
        double work = 0.0, x = 0.0;
        const double dx = profile.stroke / 20000.0;
        while (work < energy && x < profile.stroke) {
            work += profile.loading_at(x) * dx;
            x += dx;
        }
        return profile.loading_at(x);
    };
    double r2p_taken = 0.0, r5p_taken = 0.0;
    const double r2p_in = cycle(simulation::r2p_estimate(), r2p_taken);
    const double r5p_in = cycle(simulation::r5p_estimate(), r5p_taken);
    const double r2p_20 = force_at(simulation::r2p_estimate(), 20000.0);
    const double r5p_20 = force_at(simulation::r5p_estimate(), 20000.0);
    std::cerr << "  Р-2П: " << r2p_in / 1000.0 << " kJ, " << r2p_taken * 100.0 << " % taken; Р-5П: " << r5p_in / 1000.0 << " kJ, "
              << r5p_taken * 100.0 << " % taken; at 20 kJ " << r2p_20 / 1000.0 << " / " << r5p_20 / 1000.0 << " kN" << std::endl;
    check(r2p_in > 20000.0 && r2p_in < 23000.0 && r5p_in > 40000.0 && r5p_in < 45000.0, "Р-2П 20-22 kJ, Р-5П 40-45 kJ");
    check(near(r2p_taken, 0.45, 0.06) && near(r5p_taken, 0.45, 0.06), "the rubber gears take about 45 %");
    check(r5p_20 < 0.82 * r2p_20 && r5p_20 > 0.72 * r2p_20, "the Р-5П's force 20-25 % below the Р-2П's");
    // Two gears in series: one force, the softer one travels more.
    {
        simulation::DraftGearState hard, soft;
        double force = 0.0;
        for (int i = 1; i <= 50; ++i)
            force = simulation::draft_gears_in_series(simulation::sh1tm_sergeev(), hard, simulation::r2p_estimate(), soft, 0.001 * i);
        check(near(hard.force, soft.force, 0.02 * force) && soft.x > hard.x && near(hard.x + soft.x, 0.05, 1e-6),
              "in series: one force, the Р-2П takes the more travel");
    }
    // A passenger train behind a locomotive with the Ш-1-ТМ: on the gears
    // with the Р-2П (in series at the first joint), on RTS's springs with the
    // files' couplings; the pull passes whole.
    {
        auto coach_text = wagon_text;
        coach_text.replace(coach_text.find("Freight"), 7, "Carriage");
        coach_text.insert(coach_text.find("Mass ("), "ORTSDraftGear ( passenger )\n ");
        const auto coach = formats::parse_wagon(coach_text);
        check(coach.kind == formats::WagonKind::passenger && coach.draft_gear == DraftGear::passenger, "a coach with the passenger gear");
        const auto passenger_train = [&](const simulation::CouplerModel model, const DraftGear gear, bool& everywhere) {
            std::vector<simulation::CarSetup> cars{{.definition = &geared.engine}};
            for (int i = 0; i < 15; ++i) cars.push_back({.definition = &coach});
            simulation::TrainSettings settings;
            settings.coupler_model = model;
            settings.passenger_draft_gear = gear;
            auto network = simulation::straight_test_track(6000.0);
            simulation::Train train(cars, settings);
            std::string error;
            check(train.place(*network, 1, 5000.0, true, &error), "passenger train placed: " + error);
            everywhere = train.draft_gears_everywhere();
            auto driver = simulation::attach_keyboard_driver(train);
            for (int i = 0; i < static_cast<int>(60.0 / simulation::train_step); ++i) train.step();
            driver->reverser = 1;
            driver->throttle = 10;
            double peak = 0.0;
            for (int i = 0; i < static_cast<int>(30.0 / simulation::train_step); ++i) {
                train.step();
                for (const auto& car : train.cars()) peak = (std::max)(peak, static_cast<double>(std::abs(car.coupler_force)));
            }
            double momentum = 0.0, mass = 0.0;
            for (const auto& car : train.cars()) {
                check(std::isfinite(car.velocity), "passenger train finite");
                momentum += car.definition->mass * static_cast<double>(car.velocity);
                mass += car.definition->mass;
            }
            std::cerr << "  passenger train, " << formats::draft_gear_name(gear) << (model == simulation::CouplerModel::openrts ? " (openRTS)" : " (RTS)")
                      << ": " << momentum / mass << " m/s after 30 s, peak " << peak / 1000.0 << " kN" << std::endl;
            return momentum / mass;
        };
        bool on_rts = true, on_file = true, on_r2p = false, on_r5p = false;
        const double rts_pull = passenger_train(simulation::CouplerModel::rts, DraftGear::file, on_rts);
        const double file_pull = passenger_train(simulation::CouplerModel::openrts, DraftGear::file, on_file);
        const double r2p_pull = passenger_train(simulation::CouplerModel::openrts, DraftGear::r2p, on_r2p);
        const double r5p_pull = passenger_train(simulation::CouplerModel::openrts, DraftGear::r5p, on_r5p);
        check(!on_file && on_r2p && on_r5p, "the files' couplings keep a passenger train on RTS's solver; Р-2П / Р-5П put it on the gears");
        check(near(file_pull, rts_pull, 1e-6), "the files' couplings: as RTS");
        check(rts_pull > 1.0 && std::abs(r2p_pull - rts_pull) < 0.02 * rts_pull && std::abs(r5p_pull - rts_pull) < 0.02 * rts_pull,
              "a passenger train on the rubber gears gets the whole pull");
    }
}

void test_distributor_stability(const Stock& stock) {
    using Handle = simulation::DriverHandles::BrakeHandle;
    const auto creep = [&](const bool stable) {
        simulation::TrainSettings settings;
        settings.distributor_stability = stable;
        Run r(stock, settings, 1000.0);
        r.run(240.0);
        // An overcharge of 0.6 in the УР, held until the train has it ...
        r.driver->brake = Handle::lap_feed;
        r.driver->equalising += 0.6f;
        r.run(120.0);
        // ... then taken off at 0.15 atm/min, as a stabiliser does.
        r.max_cylinder = 0.0f;
        for (int i = 0; i < static_cast<int>(240.0 / simulation::train_step); ++i) {
            r.driver->equalising -= 0.15f / 60.0f * static_cast<float>(simulation::train_step);
            r.run(simulation::train_step);
        }
        const float crept = r.max_cylinder;
        // A service step brakes all the same.
        r.driver->brake = Handle::service;
        r.run(4.0);
        r.driver->brake = Handle::lap;
        r.run(10.0);
        return std::pair{crept, r.train.cars().back().cylinder};
    };
    const auto [rts_creep, rts_step] = creep(false);
    const auto [stable_creep, stable_step] = creep(true);
    check(rts_creep > 0.2f, "RTS model: an overcharge removed slowly creeps the cylinders (" + std::to_string(rts_creep) + ")");
    check(stable_creep < 0.05f, "stability: no creep (" + std::to_string(stable_creep) + ")");
    check(stable_step > 0.3f && rts_step > 0.3f, "stability: a service step still brakes (" + std::to_string(stable_step) + ")");
}

// openRTS realistic air (docs/train.md): stability, service, release, emergency;
// a controller tuned to RTS's triple valve keeps the RTS model.
void test_realistic_air(const Stock& stock) {
    using Handle = simulation::DriverHandles::BrakeHandle;
    simulation::TrainSettings settings;
    settings.brake_model = simulation::BrakeModel::realistic;
    {
        Run r(stock, settings, 1000.0);
        check(r.train.brake_model() == simulation::BrakeModel::realistic, "the realistic model runs");
        r.run(120.0);
        check(r.max_cylinder < 0.05f, "realistic: II keeps the train released");
        check(near(r.train.cars().back().pipe, r.driver->charging_pressure, 0.2), "realistic: II holds the charging pressure");
        // Stability: the УР let down at 0.2 atm/min (below the 483's 0.3) applies nothing.
        r.driver->brake = Handle::lap;
        for (int i = 0; i < static_cast<int>(60.0 / simulation::train_step); ++i) {
            r.driver->equalising -= 0.2f / 60.0f * static_cast<float>(simulation::train_step);
            r.run(simulation::train_step);
        }
        check(r.max_cylinder < 0.05f, "realistic: a slow fall below the stability applies nothing");
        r.driver->brake = Handle::running;
        r.run(120.0);
        // Service: V 4 s, III 20 s.
        r.max_cylinder = 0.0f;
        r.driver->brake = Handle::service;
        r.run(4.0);
        r.driver->brake = Handle::lap;
        r.run(20.0);
        float least = 99.0f;
        for (const auto& car : r.train.cars()) least = (std::min)(least, car.cylinder);
        check(least > 0.3f, "realistic: a service step applies every car");
        // II: back within reach of the control chambers, the 483s release.
        r.driver->brake = Handle::running;
        r.run(240.0);
        float most = 0.0f;
        for (const auto& car : r.train.cars()) most = (std::max)(most, car.cylinder);
        check(most < 0.05f, "realistic: II releases after a service step");
    }
    {
        Run r(stock, settings, 1000.0);
        r.run(60.0);
        r.driver->brake = Handle::emergency;
        r.run(10.0);
        check(r.train.cars().back().cylinder > 2.0f, "realistic: VI applies the whole train within 10 s");
    }
    {
        // I: the main reservoir straight into the pipe through the 395's
        // wide channel, past the relay: the pipe at the engine runs ahead of
        // the УР (testers 2026-11-19: it rose with the УР).
        Run r(stock, settings, 1000.0);
        r.run(120.0);
        r.driver->brake = Handle::service;
        r.run(4.0);
        r.driver->brake = Handle::lap;
        r.run(10.0);
        r.driver->brake = Handle::charge;
        r.run(1.0);
        check(r.train.cars().front().pipe > r.driver->equalising + 0.2f,
              "realistic: I feeds the pipe at the engine ahead of the УР (" + std::to_string(r.train.cars().front().pipe) + " / " +
                  std::to_string(r.driver->equalising) + ")");
    }
    {
        // A step of 0.15 brakes no 292: its piston moves at a fall of 0.03
        // MPa and more (Крылов §31), its ЗР flows back into the pipe on a
        // smaller one (0.10 until 2026-12-04, its brake wave 250 m/s by
        // Крылов's measure; 120 his).
        const Stock ep(true);
        Run r(ep, settings, 1000.0);
        r.run(400.0);
        r.driver->brake = Handle::service;
        while (r.driver->equalising > 5.0f - 0.15f) r.run(0.05);
        r.driver->brake = Handle::lap;
        r.run(20.0);
        float most = 0.0f;
        for (const auto& car : r.train.cars())
            if (!car.definition->engine) most = (std::max)(most, car.cylinder);
        check(most < 0.05f, "realistic: a step of 0.15 brakes no 292 (" + std::to_string(most) + ")");
    }
    {
        // Passenger cars (305 with a 292), charged to 5.2: a first step of
        // 0.32 (0.03-0.04 MPa, a passenger train's first step) brakes them
        // (the 292 braked nothing above a pipe of 4.9 until 2026-11-17); I
        // then II releases and nothing brakes again while the overcharge goes
        // (what that limit was there for). V for 1.2 s, the step until
        // 2026-12-04, is 0.23: since then too little for the 292 (Крылов §31:
        // its piston moves at 0.03 MPa and more).
        const Stock ep(true);
        Run r(ep, settings, 1000.0);
        r.driver->charging_pressure = 5.2f;
        r.run(400.0);
        r.driver->brake = Handle::service;
        while (r.driver->equalising > 5.2f - 0.32f) r.run(0.05);
        r.driver->brake = Handle::lap;
        r.run(15.0);
        float least = 99.0f;
        for (const auto& car : r.train.cars())
            if (!car.definition->engine) least = (std::min)(least, car.cylinder);
        check(least > 0.3f, "realistic, 5.2: a 0.3 step brakes every car (" + std::to_string(least) + ")");
        r.driver->brake = Handle::charge;
        r.run(6.0);
        r.driver->brake = Handle::running;
        r.run(60.0);
        r.max_cylinder = 0.0f;
        r.run(240.0);
        float most = 0.0f;
        for (const auto& car : r.train.cars())
            if (!car.definition->engine) most = (std::max)(most, car.cylinder);
        check(most < 0.05f, "realistic, 5.2: I then II releases, nothing brakes again (" + std::to_string(most) + ")");
    }
    {
        // The pipe passes a change no faster than sound (2026-11-17: the
        // flow alone had no front, a 16-car train braked all at once,
        // 1366 m/s): the last car brakes later than the first by at least
        // the distance at about 600 m/s (sound, and a closed end's
        // reflection); and II releases a 60-car train's last car within a
        // minute (its tail did not release in minutes before).
        const auto network = simulation::straight_test_track(3000.0);
        const auto run_for = [](simulation::Train& train, const double seconds, const std::function<void()>& each) {
            for (int i = 0; i < static_cast<int>(seconds / simulation::train_step); ++i) {
                train.step();
                each();
            }
        };
        std::string error;
        {
            simulation::Train t(stock.cars(16), settings);
            check(t.place(*network, 1, 2000.0, true, &error), "16 cars placed: " + error);
            const auto driver = simulation::attach_keyboard_driver(t);
            run_for(t, 600.0, [] {});
            double first = -1.0, last = -1.0, time = 0.0;
            driver->brake = Handle::service;
            run_for(t, 20.0, [&] {
                time += simulation::train_step;
                if (driver->brake == Handle::service && time >= 3.0) driver->brake = Handle::lap;
                if (first < 0.0 && t.cars()[1].cylinder > 0.1f) first = time;
                if (last < 0.0 && t.cars().back().cylinder > 0.1f) last = time;
            });
            const double span = std::abs(t.cars()[1].offset - t.cars().back().offset);
            check(first > 0.0 && last > first + span / 600.0,
                  "the brake wave no faster than sound (" + std::to_string(first) + " / " + std::to_string(last) + " s over " +
                      std::to_string(span) + " m)");
        }
        simulation::Train t(stock.cars(60), settings);
        check(t.place(*network, 1, 2000.0, true, &error), "60 cars placed: " + error);
        const auto driver = simulation::attach_keyboard_driver(t);
        const auto steps = [&](const double seconds, const std::function<void()>& each) { run_for(t, seconds, each); };
        steps(900.0, [] {});
        double time = 0.0;
        driver->brake = Handle::service;
        steps(30.0, [&] {
            time += simulation::train_step;
            if (driver->brake == Handle::service && time >= 3.0) driver->brake = Handle::lap;
        });
        driver->brake = Handle::running;
        double released = -1.0;
        time = 0.0;
        steps(90.0, [&] {
            time += simulation::train_step;
            if (released < 0.0 && t.cars().back().cylinder < 0.4f) released = time;
        });
        check(released > 0.0 && released < 60.0, "II releases a 60-car train's last car within a minute (" + std::to_string(released) + " s)");
    }
    {
        // A train's own ЭПТ pace: 0.75-1.25 atm/s, drawn per train.
        const Stock ep(true);
        simulation::Train a(ep.cars(4));
        a.scatter_ep_fill(1);
        simulation::Train b(ep.cars(4));
        b.scatter_ep_fill(2);
        bool within = true;
        for (const auto* t : {&a, &b})
            for (const auto& car : t->cars()) within = within && car.ep_fill >= 0.75f && car.ep_fill <= 1.25f;
        check(within && a.cars()[1].ep_fill != b.cars()[1].ep_fill, "each train its ЭПТ pace, 0.75-1.25 atm/s");
        simulation::Train c(ep.cars(4));
        check(c.cars()[1].ep_fill == 1.0f, "1 atm/s until drawn");
    }
    {
        struct RtsValve final : simulation::CarModule {
            [[nodiscard]] std::string_view name() const override { return "test"; }
            void step(double, const simulation::EngineInputs&, simulation::EngineDemands&) override {}
            [[nodiscard]] bool rts_brakes() const override { return true; }
        };
        Run r(stock, settings, 1000.0);
        r.train.set_module(0, std::make_unique<RtsValve>());
        check(r.train.brake_model() == simulation::BrakeModel::rts, "a legacy valve keeps the RTS model");
    }
    // The wagons' distributor in Luau (ORTSBrakeDistributor,
    // sdk/luau/vr292.luau): the train charges, holds, brakes on a service
    // step, releases and stops in emergency with it.
    {
#ifndef OPENRTS_SOURCE_DIR
#define OPENRTS_SOURCE_DIR "."
#endif
        Stock scripted = stock;
        std::ifstream in(std::string(OPENRTS_SOURCE_DIR) + "/sdk/luau/vr292.luau", std::ios::binary);
        std::stringstream source;
        source << in.rdbuf();
        scripted.wagon.brakes.distributor_script = "vr292.luau";
        scripted.wagon.brakes.distributor_source = source.str();
        check(!scripted.wagon.brakes.distributor_source.empty(), "the Luau 292 is there");
        Run r(scripted, settings, 1000.0);
        r.run(120.0);
        check(r.max_cylinder < 0.05f, "Luau ВР: II keeps the train released");
        r.driver->brake = Handle::service;
        r.run(4.0);
        r.driver->brake = Handle::lap;
        r.run(20.0);
        float least = 99.0f;
        for (std::size_t k = 1; k < r.train.cars().size(); ++k) least = (std::min)(least, r.train.cars()[k].cylinder);
        check(least > 0.3f, "Luau ВР: a service step applies every wagon (" + std::to_string(least) + ")");
        r.driver->brake = Handle::running;
        r.run(240.0);
        float most = 0.0f;
        for (const auto& car : r.train.cars()) most = (std::max)(most, car.cylinder);
        check(most < 0.05f, "Luau ВР: II releases after a service step");
        r.driver->brake = Handle::emergency;
        r.run(10.0);
        check(r.train.cars().back().cylinder > 2.0f, "Luau ВР: VI applies the last wagon within 10 s");
    }
    // The 292's plug (passenger wagons): at УВ the accelerators do not vent
    // the pipe and the cylinders fill as at Д, so in VI the tail brakes
    // later than at К, but it does.
    {
        Stock passenger = stock;
        passenger.wagon.kind = formats::WagonKind::passenger;
        const auto tail_time = [&](const simulation::DistributorPlug plug) {
            Run r(passenger, settings, 1000.0);
            for (std::size_t k = 0; k < r.train.cars().size(); ++k) {
                simulation::DistributorModes modes;
                modes.plug = plug;
                r.train.set_distributor_modes(k, modes);
            }
            r.run(120.0);
            r.driver->brake = Handle::emergency;
            for (int k = 1; k <= 600; ++k) {
                r.run(0.05);
                if (r.train.cars().back().cylinder > 1.0f) return k * 0.05f;
            }
            return 99.0f;
        };
        const float k_time = tail_time(simulation::DistributorPlug::short_train);
        const float uv_time = tail_time(simulation::DistributorPlug::no_accelerator);
        check(k_time < 10.0f && uv_time < 30.0f && uv_time > k_time,
              "УВ: VI reaches the tail later than at К (" + std::to_string(k_time) + " / " + std::to_string(uv_time) + " s)");
    }
    // A script that fails: the built-in distributor takes over.
    {
        Stock broken = stock;
        broken.wagon.brakes.distributor_script = "broken.luau";
        broken.wagon.brakes.distributor_source = "function step(c, dt)\n  error('broken')\nend\n";
        Run r(broken, settings, 1000.0);
        r.run(120.0);
        r.driver->brake = Handle::service;
        r.run(4.0);
        r.driver->brake = Handle::lap;
        r.run(20.0);
        check(r.train.cars().back().cylinder > 0.3f, "a failing script: the built-in distributor brakes the wagon");
    }
}

// The freight cars' auto mode 265А-1 (auto_mode.hpp) in a train: full
// service fills each wagon's ТЦ by its load whatever load mode a hand set,
// the train releases, the wagons brake on composite shoes, and the content's
// force at full service (the brake pressing) stays as without it.
// The physical air (TrainSettings::physical_air, docs/pneumatics.md): the
// pipe, the 395 and the wagons' 483 of the component library under the
// realistic air's controls. It charges and holds in II, a service step
// applies every wagon and holds at lap, II releases, VI brings the whole
// train on, the wagons' air goes with them through a cut and a coupling,
// and the 395 takes its air from the main reservoir.
// The physical air's device data files (docs/pneumatics.md, "Device data").
void test_device_data(const Stock& stock) {
    using Kind = simulation::DeviceDataIssue::Kind;
    namespace pn = openrts::pneumatics;
    {
        pn::DeviceSet set;
        std::vector<simulation::DeviceDataIssue> issues;
        simulation::apply_device_data(R"({
            // only what changes
            vr483: { hole_32: { bore: 0.55 }, working: 12, medium: [ {}, { rate: 30000 } ] },
            car: { joint: { wear: 12 } },
            valve395: { charging: 5.2, nonsense: 1, hole_g: 2 },
            parts: { stop_valve: { bore: "wide" } },
        })", "test.json5", set, issues);
        const auto changed = simulation::changed_device_data(set);
        const auto has = [&](const std::string_view key) { return std::find(changed.begin(), changed.end(), key) != changed.end(); };
        check(has("vr483.hole_32.bore") && has("vr483.working") && has("vr483.medium.1.rate") && has("car.joint.wear") && has("valve395.charging"),
              "device data: the keys a file gives are set");
        check(changed.size() == 5, "device data: nothing else changes (" + std::to_string(changed.size()) + ")");
        check(std::abs(set.vr483.working - 0.012) < 1e-12 && std::abs(set.vr483.medium[1].rate - 30000.0) < 1e-9, "device data: in the files' units");
        int unknown = 0, not_number = 0, not_object = 0;
        for (const auto& issue : issues) {
            unknown += issue.kind == Kind::unknown && issue.detail == "valve395.nonsense" && issue.line == 5;
            not_number += issue.kind == Kind::not_number && issue.detail == "parts.stop_valve.bore";
            not_object += issue.kind == Kind::not_object && issue.detail == "valve395.hole_g";
        }
        check(issues.size() == 3 && unknown == 1 && not_number == 1 && not_object == 1, "device data: an unknown key, a word, a group given a number told");
        // Written and read again: the same set; only what changed when asked so.
        pn::DeviceSet again;
        std::vector<simulation::DeviceDataIssue> none;
        simulation::apply_device_data(simulation::device_data_json5(set), "all.json5", again, none);
        check(none.empty() && simulation::changed_device_data(again) == changed, "device data: the whole file reads back the same");
        pn::DeviceSet only;
        simulation::apply_device_data(simulation::device_data_json5(set, true), "changed.json5", only, none);
        check(none.empty() && simulation::changed_device_data(only) == changed, "device data: the changed-only file too");
        std::vector<simulation::DeviceDataIssue> broken;
        simulation::apply_device_data("{ vr483: { working: 12 ", "broken.json5", only, broken);
        check(broken.size() == 1 && broken.front().kind == Kind::syntax && broken.front().line > 0, "device data: a broken file told with its place");
    }
    // A train built after the set changed takes it.
    {
        auto set = std::make_shared<pn::DeviceSet>();
        set->vr483.working = 12.0e-3;
        simulation::set_device_data(set);
        simulation::TrainSettings settings;
        settings.brake_model = simulation::BrakeModel::realistic;
        settings.physical_air = true;
        Run r(stock, settings, 1000.0, 3);
        r.run(1.0);
        float working = 0.0f;
        if (const auto wagon = r.train.inspect_air(r.train.cars().size() - 1))
            for (const auto& c : wagon->chambers)
                if (std::string_view(c.name) == "WC: working chamber") working = c.volume;
        check(std::abs(working - 12.0f) < 0.01f, "device data: a train takes the set (РК " + std::to_string(working) + " l)");
        simulation::set_device_data(nullptr);
        check(std::abs(simulation::device_data()->vr483.working - 6.0e-3) < 1e-12, "device data: back to the built-in set");
    }
}

void test_physical_air(const Stock& stock) {
    using Handle = simulation::DriverHandles::BrakeHandle;
    simulation::TrainSettings settings;
    settings.brake_model = simulation::BrakeModel::realistic;
    settings.physical_air = true;
    const auto least_wagon = [](const Run& r) {
        float least = 99.0f;
        for (std::size_t i = 1; i < r.train.cars().size(); ++i) least = (std::min)(least, r.train.cars()[i].cylinder);
        return least;
    };
    const auto most_wagon = [](const Run& r) {
        float most = 0.0f;
        for (std::size_t i = 1; i < r.train.cars().size(); ++i) most = (std::max)(most, r.train.cars()[i].cylinder);
        return most;
    };
    {
        simulation::TrainSettings old = settings;
        old.physical_air = false;
        Run r(stock, old, 1000.0);
        r.run(1.0);
        check(!r.train.inspect_air(1), "physical: no inspector on the old air");
    }
    {
        Run r(stock, settings, 1000.0);
        check(r.train.physical_air() && r.train.brake_model() == simulation::BrakeModel::realistic, "physical: the physical air runs");
        r.run(180.0);
        const auto& tail = r.train.cars().back();
        std::cerr << "  physical air: II 180 s: head pipe " << r.train.cars().front().pipe << ", tail pipe " << tail.pipe << ", tail ЗР "
                  << tail.auxiliary << ", tail РК " << tail.control << ", max cylinder " << r.max_cylinder << '\n';
        check(r.max_cylinder < 0.05f, "physical: II keeps the train released");
        check(near(tail.pipe, r.driver->charging_pressure, 0.2), "physical: II holds the charging pressure at the tail");
        check(near(tail.auxiliary, tail.pipe, 0.2) && near(tail.control, tail.pipe, 0.25), "physical: the tail's ЗР and РК charged");
        r.driver->brake = Handle::service;
        r.run(4.0);
        r.driver->brake = Handle::lap;
        r.run(20.0);
        const float applied = least_wagon(r);
        r.run(30.0);
        const float held = least_wagon(r);
        std::cerr << "  physical air: V 4 s, III: УР " << r.driver->equalising << ", tail pipe " << r.train.cars().back().pipe
                  << ", wagons' cylinders at least " << applied << ", 30 s later " << held << ", at most " << most_wagon(r) << '\n';
        check(applied > 0.3f, "physical: a service step applies every wagon");
        check(held > applied - 0.1f, "physical: the step holds at lap");
        // The inspector (docs/pneumatics.md, "The inspector"): a wagon's 483
        // of parts named, its links between its chambers, the brake applied.
        {
            const auto engine = r.train.inspect_air(0);
            const auto wagon = r.train.inspect_air(r.train.cars().size() - 1);
            check(engine && engine->driver_valve && !engine->pistons.empty(), "physical: the inspector shows the engine's 395");
            check(wagon && wagon->distributor_parts && !wagon->old_distributor, "physical: the inspector shows a wagon's 483 of parts");
            check(!r.train.inspect_air(r.train.cars().size()), "physical: the inspector has nothing past the end");
            if (wagon) {
                const auto chamber = [&](const std::string_view name) {
                    for (const auto& c : wagon->chambers)
                        if (name == c.name) return c.pressure;
                    return -1.0f;
                };
                bool ends = true;
                for (const auto& l : wagon->links)
                    ends = ends && l.from >= 0 && l.to >= 0 && static_cast<std::size_t>(l.from) < wagon->chambers.size() &&
                           static_cast<std::size_t>(l.to) < wagon->chambers.size() && l.from != l.to;
                check(ends, "physical: the inspector's links join two of its chambers");
                check(near(chamber("BC: brake cylinder"), r.train.cars().back().cylinder, 0.02),
                      "physical: the inspector's ТЦ is the car's cylinder");
                check(chamber("WC: working chamber") > chamber("MC: magistral chamber"), "physical: braked, the РК stands over the МК");
                check(wagon->time > 0.0, "physical: the inspector's air time runs");
                std::cerr << "  physical air: inspector: wagon " << wagon->chambers.size() << " chambers, " << wagon->pistons.size()
                          << " pistons, " << wagon->links.size() << " links; engine " << engine->chambers.size() << " chambers\n";
            }
        }
        r.driver->brake = Handle::running;
        r.run(120.0);
        std::cerr << "  physical air: II 120 s after the step: wagons' cylinders at most " << most_wagon(r) << '\n';
        check(most_wagon(r) < 0.05f, "physical: II releases after a service step");
    }
    {
        Run r(stock, settings, 1000.0);
        r.run(120.0);
        r.driver->brake = Handle::emergency;
        r.run(10.0);
        std::cerr << "  physical air: VI 10 s: tail pipe " << r.train.cars().back().pipe << ", tail cylinder " << r.train.cars().back().cylinder
                  << ", in emergency " << r.train.emergency_cars() << '\n';
        check(r.train.cars().back().cylinder > 2.0f, "physical: VI applies the whole train within 10 s");
        check(r.train.emergency_cars() >= r.train.cars().size() - 1, "physical: the wagons count in emergency");
    }
    {
        // The 395's air from the main reservoir: a charge from a low pipe
        // takes it, the valve's feed shows.
        Run r(stock, settings, 1000.0);
        r.run(120.0);
        r.driver->brake = Handle::service;
        r.run(5.0);
        r.driver->brake = Handle::lap;
        r.run(5.0);
        const float before = r.train.cars().front().main_reservoir;
        r.driver->brake = Handle::running;
        float fed = 0.0f;
        for (int i = 0; i < 20; ++i) {
            r.run(simulation::train_step);
            fed = (std::max)(fed, r.train.cars().front().valve_feed);
        }
        std::cerr << "  physical air: II after a step: main reservoir " << before << " -> " << r.train.cars().front().main_reservoir
                  << ", the valve's feed up to " << fed << " atm/s\n";
        check(fed > 0.1f, "physical: the valve's feed shows while it charges");
        check(r.train.cars().front().main_reservoir < before - 0.01f || r.train.cars().front().main_reservoir > 7.0f,
              "physical: the charge takes air from the main reservoir");
    }
    {
        // A cut and a coupling: the wagons' РК and ЗР go with them.
        Run r(stock, settings, 1500.0, 4);
        r.run(240.0);
        const float charged = r.train.cars()[2].control;
        auto rear = r.train.uncouple(3, true, false);
        check(rear != nullptr, "physical: cut");
        if (rear) {
            check(rear->physical_air(), "physical: the cut keeps the physical air");
            r.run(1.0);
            for (int i = 0; i < 20; ++i) rear->step();
            check(near(r.train.cars()[2].control, charged, 0.2), "physical: the front part's wagon keeps its РК (" +
                                                                       std::to_string(r.train.cars()[2].control) + ")");
            check(rear->cars().front().auxiliary > 4.0f, "physical: the cut's wagons keep their ЗР (" +
                                                              std::to_string(rear->cars().front().auxiliary) + ")");
        }
    }
    {
        // Passenger cars with the ЭПТ: a 292 and a 305 of parts. A 0.5 step
        // brakes every car, I then II releases them, VI fires their
        // accelerators; the inspector names their parts. (A 0.32 step brakes
        // only the first two: further back the pipe falls slower than the
        // ЗР flows back through holes 5 and 6, the 292's softness. The
        // stand's norm for 0.3 is 0.4 ± 0.1 in the cylinder, Крылов p. 307:
        // open, docs/pneumatics.md.)
        const Stock ep(true);
        Run r(ep, settings, 1000.0);
        r.driver->charging_pressure = 5.2f;
        r.run(400.0);
        r.driver->brake = Handle::service;
        while (r.driver->equalising > 5.2f - 0.5f) r.run(0.05);
        r.driver->brake = Handle::lap;
        r.run(15.0);
        const float least = least_wagon(r);
        if (least <= 0.3f) {
            for (std::size_t i = 0; i < r.train.cars().size(); ++i) {
                const auto& car = r.train.cars()[i];
                std::cerr << "    car " << i << ": pipe " << car.pipe << ", ЗР " << car.auxiliary << ", ТЦ " << car.cylinder << '\n';
            }
        }
        r.driver->brake = Handle::charge;
        r.run(6.0);
        r.driver->brake = Handle::running;
        r.run(240.0);
        const float most = most_wagon(r);
        std::cerr << "  physical air, 292/305: a 0.5 step: cylinders at least " << least << ", I then II: at most " << most << '\n';
        check(least > 0.3f, "physical, 292/305: a 0.5 step brakes every car");
        {
            const auto car = r.train.inspect_air(r.train.cars().size() - 1);
            check(car && car->distributor_parts && !car->old_distributor, "physical, 292/305: the inspector shows the car's 292 of parts");
            if (car) {
                const auto has = [&](const std::string_view name) {
                    for (const auto& c : car->chambers)
                        if (name == c.name) return true;
                    return false;
                };
                check(has("C40: chamber 40 over the accelerator") && has("RL: 305's relay to the switching valve"),
                      "physical, 292/305: the inspector names the 292's and the 305's chambers");
                check(!car->pistons.empty(), "physical, 292/305: the inspector shows their pistons");
            }
        }
        check(most < 0.05f, "physical, 292/305: I then II releases");
        (void)r.train.take_accelerators_fired();
        r.driver->brake = Handle::emergency;
        r.run(10.0);
        const auto fired = r.train.take_accelerators_fired();
        std::cerr << "  physical air, 292/305: VI 10 s: tail cylinder " << r.train.cars().back().cylinder << ", accelerators fired "
                  << fired.size() << '\n';
        check(least_wagon(r) > 2.0f, "physical, 292/305: VI applies every car within 10 s");
        check(fired.size() + 1 >= r.train.cars().size() - 1, "physical, 292/305: the cars' accelerators fire down the train");
    }
}

void test_auto_mode() {
    using Handle = simulation::DriverHandles::BrakeHandle;
    struct Result {
        float least = 99.0f, most = 0.0f, released = 99.0f;
        double pressing = 0.0;
        bool composite = true;
    };
    const auto full_service = [](const std::string& mass, const bool on, const bool hand_empty) {
        Stock stock;
        stock.wagon = formats::parse_wagon("Wagon ( car\n Type ( Freight )\n Mass ( " + mass + " )\n" + common +
                                           " ORTSBrakeShoeType ( Cast_Iron )\n)");
        simulation::TrainSettings settings;
        settings.brake_model = simulation::BrakeModel::realistic;
        settings.freight_auto_mode = on;
        Run r(stock, settings, 1000.0);
        if (hand_empty) {
            for (std::size_t k = 1; k < r.train.cars().size(); ++k) r.train.set_distributor_modes(k, {.load = simulation::DistributorLoad::empty});
        }
        r.run(120.0);
        const float charged = r.driver->equalising;
        r.driver->brake = Handle::service;
        for (int k = 0; k < 400 && r.driver->equalising > charged - 1.7f; ++k) r.run(0.05);
        r.driver->brake = Handle::lap;
        r.run(60.0);
        Result out;
        for (std::size_t k = 1; k < r.train.cars().size(); ++k) {
            out.least = (std::min)(out.least, r.train.cars()[k].cylinder);
            out.most = (std::max)(out.most, r.train.cars()[k].cylinder);
            out.composite = out.composite && r.train.brake_shoe(k, 0) == formats::BrakeShoe::composite &&
                            r.train.brake_shoe(k, 1) == formats::BrakeShoe::composite;
        }
        out.pressing = r.train.brake_pressing();
        r.driver->brake = Handle::running;
        r.run(120.0);
        out.released = 0.0f;
        for (const auto& car : r.train.cars()) out.released = (std::max)(out.released, car.cylinder);
        return out;
    };
    constexpr float mpa = 0.0980665f;
    const auto mpa_text = [&](const Result& r) { return std::to_string(r.least * mpa) + ".." + std::to_string(r.most * mpa) + " MPa"; };
    // Four axles: tare at most 26 t, gross 94 t.
    const auto empty = full_service("24t", true, false);
    check(empty.least * mpa > 0.125f && empty.most * mpa < 0.145f, "auto mode: empty wagons, full service 0.135 MPa (" + mpa_text(empty) + ")");
    const auto half = full_service("60t", true, false);
    check(half.least * mpa > 0.28f && half.most * mpa < 0.30f, "auto mode: half loaded, 0.29 MPa (" + mpa_text(half) + ")");
    const auto loaded = full_service("80t", true, true);
    check(loaded.least * mpa > 0.31f && loaded.most * mpa < 0.33f,
          "auto mode: loaded wagons with their ВР set to empty by hand, 0.32 MPa (" + mpa_text(loaded) + ")");
    check(loaded.released < 0.05f && empty.released < 0.05f, "auto mode: II releases the train");
    check(loaded.composite, "auto mode: composite shoes on the freight cars, the files' cast iron aside");
    const auto plain = full_service("80t", false, false);
    std::cerr << "  auto mode, full service: empty " << mpa_text(empty) << ", half " << mpa_text(half) << ", loaded " << mpa_text(loaded)
              << "; without it loaded " << mpa_text(plain) << std::endl;
    check(plain.least > 3.6f && !plain.composite, "without the auto mode: the 483 loaded by the mass, the files' cast iron");
    check(std::abs(loaded.pressing - plain.pressing) < 0.01 * plain.pressing,
          "auto mode: the brake pressing as without it (" + std::to_string(loaded.pressing) + " / " + std::to_string(plain.pressing) + ")");
}

// What a hand at the track does (RTS's car menu, 0x463F84): brake shoes,
// the release valve, the emergency valve, parted hoses, the EP cable, and
// the train standing at a free end.
void test_car_menu(const Stock& stock) {
    using Flags = simulation::Train::CarFlags;
    using Handle = simulation::DriverHandles::BrakeHandle;
    {
        Run r(stock, {}, 1000.0);
        r.run(1.0);
        const float before = r.train.cars()[3].brake_force;
        r.train.set_car_flags(3, Flags::chocks, simulation::chock_front | simulation::chock_rear, true);
        r.run(0.1);
        check(near(r.train.cars()[3].brake_force - before, 2.0 * simulation::chock_force, 1.0), "two brake shoes add 20 kN");
        r.train.set_car_flags(3, Flags::chocks, simulation::chock_front, false);
        r.run(0.1);
        check(near(r.train.cars()[3].brake_force - before, simulation::chock_force, 1.0), "a removed shoe takes its 10 kN away");
    }
    {
        Run r(stock, {}, 1000.0);
        r.run(60.0);
        r.driver->brake = Handle::service;
        r.run(3.0);
        r.driver->brake = Handle::lap;
        r.run(10.0);
        const float applied = r.train.cars()[5].cylinder;
        r.train.set_car_flags(5, Flags::valves, simulation::valve_release, true);
        r.run(4.0);
        check(applied > 0.5f && r.train.cars()[5].cylinder < 0.05f, "the release valve empties the cylinder");
        check(r.train.cars()[6].cylinder > applied - 0.2f, "the next car keeps its brake");
    }
    {
        Run r(stock, {}, 1000.0);
        r.run(60.0);
        r.train.set_car_flags(5, Flags::valves, simulation::valve_emergency, true);
        r.run(10.0);
        // The valve in II still feeds the pipe; the open valve holds it low.
        check(r.train.cars()[5].pipe < 1.0f && r.train.cars().back().cylinder > 2.0f, "the emergency valve vents and brakes the train");
    }
    {
        Run r(stock, {}, 1000.0);
        r.run(60.0);
        r.train.set_car_flags(2, Flags::pipe_ends, simulation::pipe_hose_rear, true);
        r.train.set_car_flags(3, Flags::pipe_ends, simulation::pipe_hose_front, true);
        r.run(10.0);
        check(r.train.cars()[3].pipe < 1.0f && r.train.cars()[3].cylinder > 2.0f, "parted hoses with open cocks vent and brake");
    }
    {
        Run r(stock, {}, 1000.0);
        r.run(60.0);
        r.train.set_car_flags(2, Flags::pipe_ends, simulation::pipe_cock_rear | simulation::pipe_hose_rear, true);
        r.train.set_car_flags(3, Flags::pipe_ends, simulation::pipe_cock_front | simulation::pipe_hose_front, true);
        r.run(10.0);
        check(r.train.cars()[3].pipe > 4.5f && r.train.cars()[3].cylinder < 0.1f, "closed cocks first: the hoses part quietly");
    }
    {
        // The menu's items at a joint as the game and the server do them
        // (simulation::apply_joint_item): car 3's front is the joint 2-3.
        namespace ji = simulation::joint_item;
        Run r(stock, {}, 1000.0);
        r.run(1.0);
        const auto& c = r.train.cars();
        check(simulation::apply_joint_item(r.train, 3, true, ji::pipe_off) && (c[2].pipe_ends & simulation::pipe_hose_rear) &&
                  (c[3].pipe_ends & simulation::pipe_hose_front),
              "joint item: the brake pipe's hoses parted on both cars");
        check(simulation::apply_joint_item(r.train, 2, false, ji::pipe_on) && !(c[2].pipe_ends & simulation::pipe_hose_rear) &&
                  !(c[3].pipe_ends & simulation::pipe_hose_front),
              "joint item: joined again from the car ahead's rear");
        (void)simulation::apply_joint_item(r.train, 3, true, ji::ep_off);
        check((c[2].pipe_ends & simulation::ep_cable_rear) && (c[3].pipe_ends & simulation::ep_cable_front), "joint item: the EP cable parted");
        (void)simulation::apply_joint_item(r.train, 3, true, ji::ep_on);
        check(!(c[2].pipe_ends & simulation::ep_cable_rear) && !(c[3].pipe_ends & simulation::ep_cable_front), "joint item: the EP cable joined");
        (void)simulation::apply_joint_item(r.train, 3, true, ji::sme_on);
        check((c[2].cables & simulation::cable_sme_rear) && (c[3].cables & simulation::cable_sme_front), "joint item: the SME cable joined");
        (void)simulation::apply_joint_item(r.train, 3, true, ji::lock_open);
        check((c[2].coupler_open & simulation::coupler_open_rear) && (c[3].coupler_open & simulation::coupler_open_front),
              "joint item: the coupler held open");
        const auto last = c.size() - 1;
        check(!simulation::apply_joint_item(r.train, last, false, ji::pipe_on), "joint item: no hose at a free end");
        check(simulation::apply_joint_item(r.train, last, false, ji::cocks_open) && !(c[last].pipe_ends & simulation::pipe_cock_rear),
              "joint item: the end cock opened at a free end");
        check(!simulation::apply_joint_item(r.train, 3, true, ji::uncouple), "joint item: uncoupling is the caller's");
    }
    {
        const Stock ep(true);
        Run r(ep, {}, 1000.0);
        r.run(60.0);
        r.train.set_car_flags(3, Flags::pipe_ends, simulation::ep_cable_rear, true);
        r.train.set_car_flags(4, Flags::pipe_ends, simulation::ep_cable_front, true);
        r.driver->ep_brake = true;
        r.driver->brake = Handle::ep_service;
        r.run(3.0);
        r.driver->brake = Handle::lap_feed;
        r.run(5.0);
        check(r.train.cars()[2].cylinder > 1.0f && r.train.cars()[7].cylinder < 0.3f, "the EP demand stops at a parted EP cable");
    }
    {
        Run r(stock, {}, 1500.0);
        auto cut = r.train.uncouple(4, true, true);
        check(cut != nullptr, "uncoupled for the contact");
        if (cut) {
            std::vector<simulation::Train*> trains{&r.train, cut.get()};
            const auto contact = simulation::end_contact(r.train, false, trains, 5.0);
            check(contact && contact->other == cut.get() && contact->other_front && contact->gap < 0.6,
                  "the cut stands at the train's rear end");
            check(!simulation::end_contact(r.train, true, trains, 5.0), "nothing at the train's front");
        }
    }
}

// A collision breaks the end couplers; broken ends only push (RTS +14 0x10).
// Sanding raises adhesion by Adheasion's third value and runs out.
void test_broken_and_sand(const Stock& stock) {
    const auto network = simulation::straight_test_track(3000.0);
    simulation::Train a(stock.cars(0));
    simulation::Train b(stock.cars(0));
    std::string error;
    check(a.place(*network, 1, 1000.0, true, &error) && b.place(*network, 1, 970.0, true, &error), "two engines placed: " + error);
    a.set_car_flags(0, simulation::Train::CarFlags::coupler_open, simulation::coupler_broken_rear, true);
    a.add_velocity(-0.5f);
    simulation::Train* list[] = {&a, &b};
    bool coupled = false;
    for (int i = 0; i < 400 && !coupled; ++i) {
        for (const auto& r : simulation::resolve_contacts(list)) coupled = coupled || r.outcome == simulation::ContactOutcome::coupled;
        a.step();
        b.step();
    }
    check(!coupled, "a broken coupler does not couple");

    // Sand: the keyboard driver's limit and the car's adhesion.
    simulation::Train t(stock.cars(0));
    check(t.place(*network, 1, 500.0, true, &error), "placed: " + error);
    const auto driver = simulation::attach_keyboard_driver(t);
    driver->reverser = 1;
    driver->throttle = driver->notches;
    t.step();
    const float plain = std::abs(t.cars()[0].force);
    driver->sanding = true;
    t.step();
    const float sanded = std::abs(t.cars()[0].force);
    check(t.cars()[0].sanding && sanded > plain, "sand raises the force the adhesion allows: " + std::to_string(plain) + " -> " + std::to_string(sanded));
}

// Wheel slip under traction (боксование, RTS 0x424488): the locomotive's
// force against mass x 10 x Adheasion[1], x Adheasion[0] after a slip; by
// motor when the .eng names their axles.
void test_wheel_slip(const Stock& stock) {
    struct Puller final : simulation::CarModule {
        [[nodiscard]] std::string_view name() const override { return "test"; }
        float force = 0.0f;
        std::array<float, 8> motors{};
        std::uint8_t count = 0;
        void step(double, const simulation::EngineInputs&, simulation::EngineDemands& d) override {
            d.force = force;
            d.engine_forces = motors;
            d.engine_force_count = count;
        }
    };
    const auto network = simulation::straight_test_track(3000.0);
    std::string error;
    {
        // 100 t, Adheasion ( 0.2 0.3 2 0 ): 300 kN, 60 kN once slipping.
        simulation::Train t(stock.cars(0));
        check(t.place(*network, 1, 500.0, true, &error), "placed: " + error);
        auto made = std::make_unique<Puller>();
        auto* p = made.get();
        t.set_module(0, std::move(made));
        p->force = 350000.0f;
        t.step();
        check(t.cars()[0].wheelslip == 15 && t.cars()[0].force == 0.0f, "over the adhesion it slips (Wheelslip 15) and pulls nothing");
        p->force = 250000.0f;
        t.step();
        check(t.cars()[0].wheelslip == 15, "slipping, the adhesion x Adheasion[0]: below the first limit it slips on");
        p->force = 50000.0f;
        t.step();
        check(t.cars()[0].wheelslip == 0 && std::abs(t.cars()[0].force) > 40000.0f, "the force down far enough, the wheels grip again");
        p->force = 250000.0f;
        t.step();
        check(t.cars()[0].wheelslip == 0 && std::abs(t.cars()[0].force) > 240000.0f, "gripping, it holds up to the adhesion");
    }
    {
        // Two motors of two axles each (EngineAxles): 75 kN an axle.
        Stock motors = stock;
        motors.engine.engine->num_engines = 2;
        motors.engine.engine->num_axles = 4;
        motors.engine.engine->engine_axles = {{0, 1}, {2, 3}};
        simulation::Train t(motors.cars(0));
        check(t.place(*network, 1, 500.0, true, &error), "placed: " + error);
        auto made = std::make_unique<Puller>();
        auto* p = made.get();
        t.set_module(0, std::move(made));
        p->force = 200000.0f;
        p->motors = {170000.0f, 30000.0f};
        p->count = 2;
        t.step();
        const auto& car = t.cars()[0];
        check(car.wheelslip == 0b0011u, "the first motor's axles slip, the second's grip");
        check(std::abs(std::abs(car.force) - (200000.0f - 0.75f * 170000.0f)) < 1.0f, "the slipping motor pulls a quarter");
        check(car.slip_ratio[0] > 1.1f && car.slip_ratio[2] == 0.0f, "its axles' force over their adhesion, the wheels' spin");
        p->motors = {0.0f, 0.0f};
        p->force = 900000.0f;
        t.step();
        check(t.cars()[0].wheelslip == 0, "motors with no force of their own: no slip (RTS)");
    }
    {
        // openRTS's adhesion: a DLL that leaves its motors' forces at 0 (the
        // ЭД4М's) has its force over the axles evenly, and they slip
        // (testers 2026-11-23: every axle at 0 %, never a slip).
        Stock motors = stock;
        motors.engine.engine->num_engines = 4;
        motors.engine.engine->num_axles = 4;
        motors.engine.engine->engine_axles = {{0}, {1}, {2}, {3}};
        simulation::Train t(motors.cars(0), {.rails = simulation::RailCondition::dry});
        check(t.place(*network, 1, 500.0, true, &error), "placed: " + error);
        auto made = std::make_unique<Puller>();
        auto* p = made.get();
        t.set_module(0, std::move(made));
        p->count = 4;
        p->force = 100000.0f;
        t.step();
        const auto& car = t.cars()[0];
        check(car.axles == 4 && car.slip_ratio[0] > 0.2f && car.slip_ratio[3] > 0.2f && car.wheelslip == 0,
              "motors at 0, the force evenly: each axle's share of its grip shown: " + std::to_string(car.slip_ratio[0]));
        p->force = 900000.0f;
        t.step();
        check(t.cars()[0].wheelslip != 0, "motors at 0, over the adhesion: the axles slip");
    }
    {
        // The RTS air: a brake far over the adhesion stands the wheels.
        Stock heavy = stock;
        heavy.wagon.brakes.max_brake_force = 2.0e6f;
        Run r(heavy, {}, 1500.0);
        r.driver->reverser = 1;
        r.driver->throttle = r.driver->notches;
        r.run(60.0);
        r.driver->throttle = 0;
        r.driver->brake = simulation::DriverHandles::BrakeHandle::emergency;
        bool locked = false, stood = true;
        for (int i = 0; i < 2000 && r.train.speed() > 1.0; ++i) {
            const auto before = r.train.cars()[5].rolled;
            r.train.step();
            const auto& car = r.train.cars()[5];
            if (!car.brake_locked) continue;
            locked = true;
            if (car.rolled[0] != before[0] || car.rolled[1] != before[1]) stood = false;
        }
        check(locked && stood, "the RTS air: braked over the adhesion, the wheels stand");
    }
}

// Wheel flats (ползуны): a slide leaves them; each turn after, each of the
// bogie's axles strikes the rail once; new wheel sets end it.
void test_wheel_flats(const Stock& stock) {
    using simulation::RailCondition;
    Run r(stock, {.rails = RailCondition::dry}, 1500.0);
    r.train.set_brake_model(simulation::BrakeModel::realistic);
    r.driver->reverser = 1;
    r.driver->throttle = r.driver->notches;
    r.run(60.0);
    r.train.set_rails(RailCondition::ice);
    r.driver->throttle = 0;
    r.driver->brake = simulation::DriverHandles::BrakeHandle::emergency;
    for (int i = 0; i < 6000 && r.train.speed() > 0.05; ++i) r.train.step();
    std::size_t car = SIZE_MAX, bogie = 0;
    float deepest = 0.0f;
    for (std::size_t k = 0; k < r.train.cars().size(); ++k) {
        for (std::size_t b = 0; b < 2; ++b) {
            if (r.train.cars()[k].flat[b] > deepest) {
                deepest = r.train.cars()[k].flat[b];
                car = k;
                bogie = b;
            }
        }
    }
    // About 1 mm in 15 m slid: the slide here is short.
    check(car != SIZE_MAX && deepest > 0.05f && deepest <= simulation::flat_deepest, "a slide on ice leaves a flat: " + std::to_string(deepest) + " mm");
    if (car == SIZE_MAX) return;
    r.train.set_wheel_flat(car, bogie, 1.5f);
    // Away again: count the knocks of that bogie over the run.
    r.driver->brake = simulation::DriverHandles::BrakeHandle::running;
    r.run(120.0);
    r.driver->throttle = r.driver->notches;
    const double from = r.train.cars()[car].rolled[bogie];
    std::size_t knocks = 0;
    for (int i = 0; i < 1200; ++i) {
        r.train.step();
        for (const auto& e : r.train.take_events()) {
            if (e.kind == simulation::TrainEventKind::wheel_flat && e.car == car && e.bogie == bogie) ++knocks;
        }
    }
    const double turns = std::abs(r.train.cars()[car].rolled[bogie] - from) /
                         (2.0 * 3.14159265358979 * (stock.wagon.wheel_radius > 0.05f ? stock.wagon.wheel_radius : 0.5));
    check(turns > 5.0 && std::abs(static_cast<double>(knocks) - 2.0 * turns) <= 2.5,
          "each axle strikes once a turn: " + std::to_string(knocks) + " knocks in " + std::to_string(turns) + " turns");
    r.train.replace_wheelsets(car, bogie);
    knocks = 0;
    for (int i = 0; i < 200; ++i) {
        r.train.step();
        for (const auto& e : r.train.take_events()) {
            if (e.kind == simulation::TrainEventKind::wheel_flat && e.car == car && e.bogie == bogie) ++knocks;
        }
    }
    check(knocks == 0 && r.train.cars()[car].flat[bogie] == 0.0f, "new wheel sets: no flat, no knock");
}

// A DMU's trailers with SMECable in their Wagon block (.rtswag, Д1): the
// control cable runs through them to the motor car behind.
void test_trailer_cables() {
    const auto head = formats::parse_wagon(engine_text + " EngExtended ( SMECable ( 1 1 ) )");
    const auto trailer = formats::parse_wagon(wagon_text.substr(0, wagon_text.size() - 1) + " SMECable ( 1 1 ) )");
    const auto plain = formats::parse_wagon(wagon_text);
    check(head.engine && head.cable_ends(false)[0] && head.cable_ends(false)[1], "an engine's SMECable from EngExtended");
    check(!trailer.engine && trailer.cable_ends(false)[0] && trailer.cable_ends(false)[1] && !trailer.cable_ends(true)[0],
          "a trailer's SMECable from its Wagon block");
    using simulation::cable_sme_front, simulation::cable_sme_rear;
    simulation::Train dmu({{.definition = &head}, {.definition = &trailer}, {.definition = &trailer}, {.definition = &head}});
    const auto& c = dmu.cars();
    check((c[0].cables & cable_sme_rear) && (c[1].cables & cable_sme_front) && (c[1].cables & cable_sme_rear) &&
              (c[2].cables & cable_sme_front) && (c[2].cables & cable_sme_rear) && (c[3].cables & cable_sme_front),
          "the control cable joins both motor cars through the trailers");
    simulation::Train cut({{.definition = &head}, {.definition = &plain}, {.definition = &head}});
    check(!(cut.cars()[0].cables & cable_sme_rear) && !(cut.cars()[2].cables & cable_sme_front), "a wagon without one parts it");
}

void test_engine_keys() {
    const auto engine = formats::parse_wagon(engine_text.substr(0, engine_text.size() - 1) + R"(
        MaxSandingTime ( 600 )
)
EngExtended (
    ExcludePantograph ( 2 )
    AlwaysUsePanto ( 4 )
    LowerPantoOnStop ( 1 )
    RaiseSecondPantoWhenSpeedBelow ( 6 )
    MaxLineCurrent ( 2000 )
    MaxLineCurrentVelocityIncrease ( 10 500 )
    MaxLineCurrentCatenaryBurnTime ( 12100 )
    ORTSTrainPlugin ( "cab/x.dll" )
))");
    check(engine.ok() && engine.engine, "engine with EngExtended parses");
    if (!engine.engine) return;
    const auto& e = *engine.engine;
    check(e.exclude_pantographs == 2 && e.always_use_panto == 4 && e.lower_panto_on_stop == 1, "pantograph masks");
    check(near(e.raise_second_panto_below, 6.0, 1e-6), "RaiseSecondPantoWhenSpeedBelow");
    check(e.line_current_cooling[0] == 10.0f && e.line_current_cooling[1] == 500.0f, "MaxLineCurrentVelocityIncrease");
    check(e.train_plugin == "cab/x.dll", "ORTSTrainPlugin");
    check(near(e.max_sanding_time, 600.0, 1e-6), "MaxSandingTime");
    check(near(engine.pantograph_raise_time, 3.0, 1e-6), "PantographRaiseTime defaults to 3 s");
    {
        // The compressor governor from the .eng (psi, or with a unit).
        const auto emu = formats::parse_wagon(engine_text.substr(0, engine_text.size() - 1) +
                                              "\n    AirBrakesMainMaxAirPressure ( 116 )\n    AirBrakesCompressorRestartPressure ( 6.5bar )\n)");
        check(emu.engine && near(emu.engine->main_reservoir_max, 7.90, 0.01) && near(emu.engine->compressor_restart, 6.42, 0.01),
              "AirBrakesMainMaxAirPressure in psi, AirBrakesCompressorRestartPressure in bar");
        const auto range = simulation::compressor_range(emu.engine ? &*emu.engine : nullptr);
        check(near(range.on, 6.42, 0.01) && near(range.off, 7.90, 0.01), "the governor by the .eng");
        const auto none = simulation::compressor_range(engine.engine ? &*engine.engine : nullptr);
        check(none.on == 7.5f && none.off == 9.0f, "no governor given: 7.5 / 9.0");
        simulation::Train train({{.definition = &emu}});
        check(near(train.cars()[0].main_reservoir, 7.90, 0.01), "a new engine's main reservoir at its cut-out");
        simulation::EngineInputs in;
        in.definition = &emu;
        bool running = false;
        in.main_reservoir = 7.0f;
        check(simulation::compressor_rate(running, in) == 0.0f, "between the cut-in and the cut-out a stopped compressor stays off");
        in.main_reservoir = 6.3f;
        check(simulation::compressor_rate(running, in) > 0.0f && running, "below the cut-in it starts");
        in.main_reservoir = 7.5f;
        check(simulation::compressor_rate(running, in) > 0.0f, "and runs on to the cut-out");
        in.main_reservoir = 7.95f;
        check(simulation::compressor_rate(running, in) == 0.0f && !running, "at the cut-out it stops");
    }

    const auto consist = formats::parse_consist(R"(SIMISA@@@@@@@@@@JINX0D0t______
Train ( TrainCfg ( "c"
    Wagon ( UiD ( 1 ) WagonData ( car folder )
        FreightAnim ( FreightAnimShape ( "coal.s" 0 ) FreightAnimPosition ( 0 1.5 0 ) FreightAnimMass ( 60t ) FreightAnimCargoType ( Coal ) )
        PlaceDrag ( 2 ) )
) )
)");
    check(consist.ok() && consist.entries.size() == 1 && consist.entries[0].freight.size() == 1, "FreightAnim in a consist");
    check(consist.ok() && consist.entries.size() == 1 && consist.entries[0].place_drag == 2, "PlaceDrag in a consist: a chock at the car's rear");
    {
        const auto removing = formats::parse_consist(R"(SIMISA@@@@@@@@@@JINX0D0t______
Train ( TrainCfg ( "c"
    Wagon ( UiD ( 1 ) WagonData ( car folder )
        FreightAnim ( FreightAnimShape ( "gruz70t-1.s" 0 ) FreightAnimRemove ( ) ) )
) )
)");
        check(removing.ok() && removing.entries.size() == 1 && removing.entries[0].freight.size() == 1 &&
                  removing.entries[0].freight[0].remove && removing.entries[0].freight[0].shape == "gruz70t-1.s",
              "FreightAnimRemove: the consist takes the .wag's FreightAnim of its shape off");
        check(consist.ok() && !consist.entries.empty() && !consist.entries[0].freight.empty() && !consist.entries[0].freight[0].remove,
              "a FreightAnim without FreightAnimRemove is an object");
        // A loaded gondola's .wag: its cargo as a FreightAnim (testers
        // 2026-12-04: none drawn on loaded cars).
        const auto loaded = formats::parse_wagon("Wagon ( g\n Type ( Freight )\n WagonShape ( g.s )\n FreightAnim ( Gruz70t-1.s 0.01 1.0 )\n"
                                                 " Size ( 3.16m 3.8m 13.73m )\n Mass ( 92t )\n)");
        check(loaded.freight_shape == "gruz70t-1.s" || loaded.freight_shape == "Gruz70t-1.s", "a .wag's FreightAnim: its shape");
        const auto work = std::filesystem::temp_directory_path() / "openrts_wag_freight_test";
        std::filesystem::remove_all(work);
        std::filesystem::create_directories(work / "TRAINS" / "TRAINSET" / "gondola");
        std::ofstream(work / "TRAINS" / "TRAINSET" / "gondola" / "g.wag", std::ios::binary)
            << "SIMISA@@@@@@@@@@JINX0D0t______\r\n\r\nWagon ( g\n Type ( Freight )\n WagonShape ( g.s )\n FreightAnim ( Gruz70t-1.s 0.01 1.0 )\n"
               " Size ( 3.16m 3.8m 13.73m )\n Mass ( 92t )\n)\n";
        std::ofstream(work / "TRAINS" / "TRAINSET" / "gondola" / "g.rtswag", std::ios::binary)
            << "SIMISA@@@@@@@@@@JINX0D0t______\r\n\r\nWagon (\nFreightAnim ( Gruz70t-3.s 0 0 )\n)\n";
        core::Vfs vfs;
        vfs.mount_directory(work);
        vfs.build_index();
        const auto merged = formats::load_wagon(vfs, "gondola", "g", false);
        check(merged.freight_shape == "gruz70t-3.s", "the .rtswag's FreightAnim before the .wag's (" + merged.freight_shape + ")");
        std::filesystem::remove_all(work);
    }
    {
        const auto own = formats::parse_wagon("Wagon ( w\n Type ( Freight )\n Mass ( 80t )\n MaxBrakeForce ( 100kN )\n ORTSBrakeForce ( 74kN )\n"
                                              " TripleValveRatio ( 2.5 )\n BrakeCylinderPressureForMaxBrakeBrakeForce ( 55 )\n)");
        check(near(own.brakes.realistic_brake_force, 74000.0, 1.0) && near(own.brakes.max_brake_force, 100000.0, 1.0),
              "ORTSBrakeForce beside MaxBrakeForce");
    }
    {
        // ORTSBrakeDistributor: a built-in name, or a Luau file.
        const auto named = formats::parse_wagon("Wagon ( w\n Type ( Carriage )\n ORTSBrakeDistributor ( \"305-001\" )\n)");
        check(named.brakes.distributor == formats::BrakeDistributor::evr305_001 && named.brakes.distributor_script.empty(),
              "ORTSBrakeDistributor ( 305-001 ): built in");
        check(simulation::distributor_kind(named) == simulation::DistributorKind::evr305_001 &&
                  simulation::inferred_distributor_kind(named) == simulation::DistributorKind::vr292,
              "the named one wins over the inferred 292");
        const auto freight = formats::parse_wagon("Wagon ( w\n Type ( Freight )\n ORTSBrakeDistributor ( VR292 )\n)");
        check(simulation::distributor_kind(freight) == simulation::DistributorKind::vr292, "a freight car given a 292");
        const auto scripted = formats::parse_wagon("Wagon ( w\n ORTSBrakeDistributor ( \"my.luau\" )\n)");
        check(scripted.brakes.distributor == formats::BrakeDistributor::inferred && scripted.brakes.distributor_script == "my.luau",
              "ORTSBrakeDistributor ( my.luau ): a script");
        // The car menu's companion text: set, changed, taken out.
        auto text = formats::set_override_distributor("", formats::BrakeDistributor::vr483);
        check(text.find("ORTSBrakeDistributor ( \"483\" )") != std::string::npos && text.find("Wagon (") != std::string::npos,
              "a companion written");
        text = formats::set_override_distributor("Comment ( \"mine\" )\r\n" + text, formats::BrakeDistributor::evr305_001);
        check(text.find("\"305-001\"") != std::string::npos && text.find("\"483\"") == std::string::npos && text.find("mine") != std::string::npos,
              "a companion changed, the rest kept");
        check(formats::set_override_distributor(text, formats::BrakeDistributor::inferred).empty(), "taken out: no file left");
        const auto kept = formats::set_override_distributor("Wagon (\r\n\tORTSBrakeShoeType ( composite )\r\n)\r\n", formats::BrakeDistributor::inferred);
        check(kept.find("ORTSBrakeShoeType") != std::string::npos, "taken out: another key kept");
        // load_wagon: the companion (a mod's) over the file.
        const auto work = std::filesystem::temp_directory_path() / "openrts-train-test-companion";
        std::filesystem::remove_all(work);
        std::filesystem::create_directories(work / "TRAINS" / "TRAINSET" / "f");
        std::ofstream(work / "TRAINS" / "TRAINSET" / "f" / "w.wag", std::ios::binary)
            << "SIMISA@@@@@@@@@@JINX0D0t______\r\nWagon ( w\r\n Type ( Carriage )\r\n Size ( 3m 4m 24m )\r\n Mass ( 50t )\r\n"
               " TripleValveRatio ( 2.5 )\r\n ORTSBrakeDistributor ( \"my.luau\" )\r\n)\r\n";
        std::ofstream(work / "TRAINS" / "TRAINSET" / "f" / "w.wag.openrts", std::ios::binary)
            << formats::set_override_distributor("", formats::BrakeDistributor::vr483);
        core::Vfs vfs;
        vfs.mount_directory(work);
        vfs.build_index();
        const auto loaded = formats::load_wagon(vfs, "f", "w", false);
        check(loaded.ok() && loaded.brakes.distributor == formats::BrakeDistributor::vr483 && loaded.brakes.distributor_script.empty(),
              "load_wagon: the companion's distributor over the file's script (" + loaded.error + ")");
        std::filesystem::remove_all(work);
    }
    {
        // The stock rules (packs/stock): an ЭД4М's car gets the 305-001 and
        // the governor 6.5-8.0 (multiple_units.luau); a ВЛ80 the 483 and with
        // it the 418, a 2ТЭ10УТ (passenger) nothing (freight_locomotives.luau);
        // a companion's distributor and 418 win; a broken script is said and
        // left out.
        const auto work = std::filesystem::temp_directory_path() / "openrts-train-test-rules";
        std::filesystem::remove_all(work);
        const auto set = work / "TRAINS" / "TRAINSET";
        std::filesystem::create_directories(set / "mdd_ED4M-0001");
        std::filesystem::create_directories(set / "vl80");
        std::filesystem::create_directories(set / "mdd_VL10-0001");
        std::filesystem::create_directories(set / "RTS_2TE10Ut-0001");
        std::filesystem::create_directories(work / "TRAINS" / "OPENRTS" / "STOCK");
        auto eng = engine_text.substr(0, engine_text.size() - 1) +
                   "\n    AirBrakesMainMaxAirPressure ( 130 )\n    AirBrakesCompressorRestartPressure ( 105 )\n)";
        const std::string plain = "Wagon ( loco\n";
        eng.replace(eng.find(plain), plain.size(), "Wagon ( loco\n BrakeEquipmentType ( \"Triple_valve, Auxilary_reservoir, EP_brake\" )\n");
        std::ofstream(set / "mdd_ED4M-0001" / "mdd_ED4M-0001_G.eng", std::ios::binary) << eng;
        std::ofstream(set / "mdd_ED4M-0001" / "mdd_ED4M-0001_M.eng", std::ios::binary) << eng;
        std::ofstream(set / "mdd_ED4M-0001" / "mdd_ED4M-0001_M.eng.openrts", std::ios::binary)
            << formats::set_override_distributor("", formats::BrakeDistributor::vr292);
        std::ofstream(set / "vl80" / "vl80.eng", std::ios::binary) << eng;
        std::ofstream(set / "mdd_VL10-0001" / "mdd_VL10-0001A.eng", std::ios::binary) << eng;
        std::ofstream(set / "mdd_VL10-0001" / "mdd_VL10-0001A.eng.openrts", std::ios::binary)
            << formats::set_override_sensor418("", false);
        std::ofstream(set / "RTS_2TE10Ut-0001" / "RTS_2te10ut-0001a.eng", std::ios::binary) << eng;
        // A ВЛ80с's section with an .rtseng: its Wagon block (merged first)
        // has lights with a Type of theirs (testers, 2026-12-03: no 418 on
        // the ВЛ80с/т, the 2ТЭ116).
        std::filesystem::create_directories(set / "mdd_VL80s-0001");
        std::ofstream(set / "mdd_VL80s-0001" / "vl80s-0001a.eng", std::ios::binary) << eng;
        std::ofstream(set / "mdd_VL80s-0001" / "vl80s-0001a.rtseng", std::ios::binary)
            << "Wagon (\n Lights ( 1\n  Light (\n   Type ( 1.0 )\n   Conditions ( Headlight ( 2 ) )\n  )\n )\n)\n";
        for (const char* script : {"draft_gears.luau", "multiple_units.luau", "freight_locomotives.luau"}) {
            std::filesystem::copy_file(std::filesystem::path(OPENRTS_SOURCE_DIR) / "packs" / "stock" / script,
                                       work / "TRAINS" / "OPENRTS" / "STOCK" / script);
        }
        std::ofstream(work / "TRAINS" / "OPENRTS" / "STOCK" / "zz_broken.luau", std::ios::binary) << "function car(c) error('сломано') end\n";
        core::Vfs vfs;
        vfs.mount_directory(work);
        vfs.build_index();
        std::string messages;
        const auto rules = simulation::StockRules::load(vfs, messages);
        check(rules->scripts() == 4 && messages.empty(), "four stock rules scripts load (" + messages + ")");
        const auto emu = formats::load_wagon(vfs, "mdd_ED4M-0001", "mdd_ED4M-0001_G", true, rules->hook());
        check(emu.ok() && emu.brakes.distributor == formats::BrakeDistributor::evr305_001 &&
                  emu.brakes.default_distributor == formats::BrakeDistributor::evr305_001 && !emu.brakes.distributor_in_companion,
              "the rules: an ЭД4М's car with the ЭПТ gets the 305-001 (" + emu.error + ")");
        check(emu.engine && near(emu.engine->compressor_restart, 6.5, 1e-4) && near(emu.engine->main_reservoir_max, 8.0, 1e-4),
              "the rules: an ЭД4М's governor 6.5-8.0 over the file's 130 / 105 psi");
        check(emu.engine && near(emu.engine->compressor_capacity, 0.37, 1e-4), "the rules: an ЭД4М's compressor 0.37 m³/min");
        check(!simulation::sensor418_fitted(emu), "an ЭД4М's car (its 305) has no 418");
        check(rules->take_messages().find("zz_broken.luau") != std::string::npos, "a broken script is said");
        const auto chosen = formats::load_wagon(vfs, "mdd_ED4M-0001", "mdd_ED4M-0001_M", true, rules->hook());
        check(chosen.brakes.distributor == formats::BrakeDistributor::vr292 && chosen.brakes.distributor_in_companion &&
                  chosen.brakes.default_distributor == formats::BrakeDistributor::evr305_001,
              "a companion's distributor wins over the rules");
        const auto loco = formats::load_wagon(vfs, "vl80", "vl80", true, rules->hook());
        check(loco.brakes.distributor == formats::BrakeDistributor::vr483 && loco.brakes.default_distributor == formats::BrakeDistributor::vr483 &&
                  loco.engine && near(loco.engine->main_reservoir_max, 8.85, 0.01) && loco.engine->compressor_capacity == 0.0f,
              "the rules: a ВЛ80 (EP flag and all) gets the 483, its governor as its file gives it");
        check(simulation::sensor418_fitted(loco), "a ВЛ80 with the 483 has the 418");
        check(loco.draft_gear == formats::DraftGear::sh1tm, "the rules: a locomotive gets the Ш-1-ТМ (draft_gears.luau)");
        check(emu.draft_gear == formats::DraftGear::passenger, "the rules: a multiple unit's car gets a passenger car's gear (the setting's)");
        check(emu.passenger_train && formats::carries_passengers(emu) && !loco.passenger_train && !formats::carries_passengers(loco),
              "the rules: a multiple unit's car makes a passenger train, a ВЛ80 not");
        const auto vl80s = formats::load_wagon(vfs, "mdd_VL80s-0001", "vl80s-0001a", true, rules->hook());
        check(vl80s.ok() && vl80s.kind == formats::WagonKind::engine && !vl80s.lights.empty(),
              "a section whose .rtseng lights have a Type is still an engine (" + vl80s.error + ")");
        check(vl80s.brakes.distributor == formats::BrakeDistributor::vr483 && simulation::sensor418_fitted(vl80s),
              "a ВЛ80с's section with an .rtseng: the 483 and the 418");
        const auto vl10 = formats::load_wagon(vfs, "mdd_VL10-0001", "mdd_VL10-0001A", true, rules->hook());
        check(vl10.brakes.distributor == formats::BrakeDistributor::vr483 && vl10.brakes.sensor418 == std::optional<bool>(false) &&
                  !simulation::sensor418_fitted(vl10),
              "a ВЛ10 with the 483 and ORTSBrakeSensor418 ( 0 ) in its companion: no 418 (" + vl10.error + ")");
        const auto te10ut = formats::load_wagon(vfs, "RTS_2TE10Ut-0001", "RTS_2te10ut-0001a", true, rules->hook());
        check(te10ut.brakes.distributor == formats::BrakeDistributor::inferred && !simulation::sensor418_fitted(te10ut),
              "the rules leave a 2ТЭ10УТ (passenger) as its file gives it, no 418");
        check(formats::set_override_sensor418(formats::set_override_sensor418("", false), std::nullopt).empty(),
              "ORTSBrakeSensor418 taken out again: no companion left");
        // The lamps' editor: a car's lights kept in its companion, over the
        // file's (Lights and RTSLights), its other entries kept.
        {
            formats::LightDefinition head;
            head.type = 1;
            head.headlight = 3;
            head.unit = 2;
            head.fade_in = 0.5f;
            head.attenuation = {2.0f, 0.2f, 0.7f};
            head.spot_exponent = 0.5f * 128.0f;
            head.candela = 200000.0f;
            head.kelvin = 4500.0f;
            head.name = "Прожектор Левый";
            head.states.push_back({.colour = 0xFFFFF0E0u, .position = {0.3f, 2.1f, 9.4f}, .azimuth = {0.0f, 1.5f, 0.0f},
                                   .elevation = {2.0f, 0.0f, 0.0f}, .radius = 450.0f, .angle = 6.5f, .source_radius = 0.2f});
            formats::LightDefinition glow;
            glow.texture = "Common.Snd/lamp.ace";
            glow.states.push_back({.colour = 0xC0FFFFFFu, .position = {-0.3f, 2.1f, 9.5f}, .radius = 0.25f});
            const std::vector<formats::LightDefinition> lights{head, formats::LightDefinition{}, glow};
            const auto companion = formats::set_override_lights(formats::set_override_sensor418("", true), lights);
            const auto folder = set / "lamps";
            std::filesystem::create_directories(folder);
            auto lamp_eng = eng;
            lamp_eng.replace(lamp_eng.find(plain), plain.size(),
                             plain + " Lights ( 1 Light ( Type ( 0 ) States ( 1 State ( Position ( 0 1 0 ) Radius ( 1 ) ) ) ) )\n"
                                     " RTSLights ( 1 RTSLight ( Type ( 0 ) States ( 1 State ( Position ( 0 2 0 ) Radius ( 1 ) ) ) ) )\n");
            std::ofstream(folder / "lamps.eng", std::ios::binary) << lamp_eng;
            std::ofstream(folder / "lamps.eng.openrts", std::ios::binary) << companion;
            core::Vfs lamp_vfs;
            lamp_vfs.mount_directory(work);
            lamp_vfs.build_index();
            const auto loaded = formats::load_wagon(lamp_vfs, "lamps", "lamps", true);
            const auto& l = loaded.lights;
            const bool same = l.size() == 3 && l[0].type == 1 && l[0].headlight == 3 && l[0].unit == 2 && l[0].fade_in == 0.5f
                           && l[0].attenuation == head.attenuation && l[0].spot_exponent == head.spot_exponent && l[0].states.size() == 1
                           && l[0].candela == 200000.0f && l[0].kelvin == 4500.0f && l[0].lumens == 0.0f
                           && l[0].name == "Прожектор Левый" && l[2].name.empty()
                           && l[0].states[0].position == head.states[0].position && l[0].states[0].azimuth == head.states[0].azimuth
                           && l[0].states[0].elevation == head.states[0].elevation && l[0].states[0].radius == 450.0f
                           && l[0].states[0].angle == 6.5f && l[0].states[0].colour == 0xFFFFF0E0u && l[1].states.empty()
                           && core::fold_case(l[2].texture) == "common.snd/lamp.ace" && l[2].states.size() == 1
                           && l[2].states[0].colour == 0xC0FFFFFFu;
            check(loaded.ok() && same, "a car's lights from its companion, in place of its file's (RTSLights too)");
            check(loaded.brakes.sensor418 == true, "the companion's other entries kept beside the lights");
            const auto again = formats::set_override_lights(companion, lights);
            check(again == companion, "the lights written over the same: the companion unchanged");
            check(formats::set_override_lights(formats::set_override_lights("", lights), std::nullopt).empty(),
                  "the lights taken out again: no companion left");
        }
        std::filesystem::remove_all(work);
    }
    const auto shod = formats::parse_consist(R"(SIMISA@@@@@@@@@@JINX0D0t______
Train ( TrainCfg ( "c"
    Wagon ( UiD ( 1 ) WagonData ( car folder ) ORTSBrakeShoes ( Composite cast_iron ) )
    Wagon ( UiD ( 2 ) WagonData ( car folder ) ORTSBrakeShoes ( disc ) )
    Wagon ( UiD ( 3 ) WagonData ( car folder ) )
) )
)");
    check(shod.ok() && shod.entries.size() == 3 && shod.entries[0].shoes[0] == formats::BrakeShoe::composite &&
              shod.entries[0].shoes[1] == formats::BrakeShoe::cast_iron,
          "ORTSBrakeShoes: the front and the rear bogie");
    check(shod.ok() && shod.entries.size() == 3 && shod.entries[1].shoes[0] == formats::BrakeShoe::disc &&
              shod.entries[1].shoes[1] == formats::BrakeShoe::disc,
          "ORTSBrakeShoes: one value for both bogies");
    check(shod.ok() && shod.entries.size() == 3 && shod.entries[2].shoes[0] == formats::BrakeShoe::unknown, "no ORTSBrakeShoes: the car's own");
    if (consist.ok() && !consist.entries.empty() && !consist.entries[0].freight.empty()) {
        const auto& f = consist.entries[0].freight[0];
        check(f.shape == "coal.s" && near(f.position[1], 1.5, 1e-6) && near(f.mass, 60000.0, 1.0) && (f.cargo_type == "coal" || f.cargo_type == "Coal"),
              "FreightAnim shape, position, mass, cargo type");
    }
}

// The end cock opened at the tail (testers 2026-12-04, their note on the
// open end cock): an orifice of 33 mm, the pipe's turbulent friction, the
// 483's bounded discharge. With a wagon behind the engine the engine's pipe
// stays at 2.5-3.8 in 1.5-3.5 s and the open car's falls to 0.15-1.5 in
// 0.3-0.8 s (as the trailing section of a 2-section locomotive; before, both
// fell to nothing in a tenth of a second); with 60 the fall comes on from
// the tail and the head stays up for the first second.
// The horn and the whistle blow from the master's main reservoir under the
// realistic air (2026-12-05: they took none); against the same train quiet.
void test_horn_air(const Stock& stock) {
    simulation::TrainSettings settings;
    settings.brake_model = simulation::BrakeModel::realistic;
    Run quiet(stock, settings, 2500.0, 1), used(stock, settings, 2500.0, 1);
    quiet.run(120.0);
    used.run(120.0);
    const auto mr = [](const Run& r) { return r.train.cars().front().main_reservoir; };
    simulation::EngineInputs in;
    in.definition = &stock.engine;
    in.main_reservoir = mr(used);
    in.realistic_air = true;
    const float expected = simulation::air_use_rate({.horn = true}, in) * 10.0f;
    used.driver->horn = true;
    used.run(10.0);
    quiet.run(10.0);
    const float horn = mr(quiet) - mr(used);
    check(expected > 0.1f && horn > expected * 0.85f && horn < expected * 1.1f,
          "realistic: the horn blows from the main reservoir (" + std::to_string(horn) + " atm in 10 s, about " + std::to_string(expected) + ")");
    used.driver->horn = false;
    used.driver->whistle = true;
    used.run(5.0);
    quiet.run(5.0);
    used.driver->whistle = false;
    const float whistle = mr(quiet) - mr(used) - horn;
    check(whistle > expected * 0.35f, "realistic: the whistle too (" + std::to_string(whistle) + " atm in 5 s)");
    used.run(10.0);
    quiet.run(10.0);
    check(std::abs(mr(quiet) - mr(used) - horn - whistle) < 0.01f, "realistic: quiet again, no more air goes");
    simulation::EngineInputs rts = in;
    rts.realistic_air = false;
    check(simulation::air_use_rate({.horn = true, .whistle = true, .blowdowns = 1}, rts) == 0.0f, "RTS air: the horn takes none");
}

// The working cab's 418 unpowered (the key reverser at "0", the control
// circuits off) drops the other section's with its own (testers 2026-12-07:
// on two-section engines the lamp ТМ went out at "0" and lit again in the
// working position, from the other section's 418).
void test_sections_418(const Stock& base) {
    struct Valve final : simulation::CarModule {
        bool off = false;
        [[nodiscard]] std::string_view name() const override { return "valve"; }
        void step(double, const simulation::EngineInputs&, simulation::EngineDemands& demands) override {
            demands = {};
            demands.equalising = 5.0f;
            demands.sensor418_off = off;
        }
    };
    using Flags = simulation::Train::CarFlags;
    simulation::TrainSettings settings;
    settings.brake_model = simulation::BrakeModel::realistic;
    Stock stock = base;
    stock.engine.brakes.distributor = formats::BrakeDistributor::vr483;
    stock.wagon.brakes.distributor = formats::BrakeDistributor::vr483;
    auto cars = stock.cars(40);
    cars.insert(cars.begin() + 1, simulation::CarSetup{.definition = &stock.engine});
    const auto network = simulation::straight_test_track(3000.0);
    simulation::Train train(cars, settings);
    std::string error;
    check(train.place(*network, 1, 2500.0, true, &error), "sections' 418: placed: " + error);
    auto made = std::make_unique<Valve>();
    auto* valve = made.get();
    train.set_module(0, std::move(made));
    const auto run = [&](const double seconds) {
        for (int i = 0; i < static_cast<int>(seconds / simulation::train_step); ++i) train.step();
    };
    const auto tripped = [&] { return train.cars()[0].sensor418 || train.cars()[1].sensor418; };
    run(300.0);
    const auto last = train.cars().size() - 1;
    train.set_car_flags(last, Flags::pipe_ends, simulation::pipe_cock_rear, false);
    bool trip = false;
    for (int k = 0; k < 400 && !trip; ++k) {
        run(0.05);
        trip = tripped();
    }
    check(trip, "sections' 418: a break at the tail trips a section's 418");
    valve->off = true;
    run(1.0);
    check(!tripped(), "sections' 418: the working cab's 418 unpowered drops both sections'");
    // Testers 2026-12-07: the lamp stays out until a new trip, though the
    // tripped state (the distributors braking, the pipe still open) is
    // still there; only a new application lights it.
    valve->off = false;
    run(5.0);
    check(!tripped(), "sections' 418: powered again with the break still open, neither section's 418 lights by itself");
    train.set_car_flags(last, Flags::pipe_ends, simulation::pipe_cock_rear, true);
    run(300.0);
    check(!tripped(), "sections' 418: recharged and released, still out");
    train.set_car_flags(last, Flags::pipe_ends, simulation::pipe_cock_rear, false);
    trip = false;
    for (int k = 0; k < 400 && !trip; ++k) {
        run(0.05);
        trip = tripped();
    }
    check(trip, "sections' 418: a new break lights it again");
}

void test_end_cock(const Stock& base) {
    using Flags = simulation::Train::CarFlags;
    simulation::TrainSettings settings;
    settings.brake_model = simulation::BrakeModel::realistic;
    // A freight locomotive's 483 (the stock rules give the ВЛ80 one).
    Stock stock = base;
    stock.engine.brakes.distributor = formats::BrakeDistributor::vr483;
    {
        Run r(stock, settings, 2500.0, 1);
        r.run(120.0);
        r.train.set_car_flags(r.train.cars().size() - 1, Flags::pipe_ends, simulation::pipe_cock_rear, false);
        r.run(0.8);
        const float tail = r.train.cars().back().pipe;
        r.run(2.2);
        const float head = r.train.cars().front().pipe;
        check(tail >= 0.15f && tail <= 1.5f, "realistic: the end cock opened, the open car's pipe 0.15..1.5 in 0.8 s (" + std::to_string(tail) + ")");
        check(head >= 2.5f && head <= 3.8f, "realistic: the end cock opened behind, the engine's pipe 2.5..3.8 at 3 s (" + std::to_string(head) + ")");    }
    {
        Run r(stock, settings, 2500.0, 60);
        r.run(600.0);
        r.train.set_car_flags(r.train.cars().size() - 1, Flags::pipe_ends, simulation::pipe_cock_rear, false);
        r.run(1.0);
        const float head = r.train.cars().front().pipe, tail = r.train.cars().back().pipe;
        check(head > 4.9f && tail < 1.0f,
              "realistic, 60 wagons: the tail's end cock opened, the head still up after 1 s, the tail down (" + std::to_string(head) + " / " +
                  std::to_string(tail) + ")");
        // Т07 (testers' note 2026-12-04): open 10 s with the valve in II and
        // shut; no emergency of the whole train: the head's pipe stays up,
        // the wagons by the head brake late if at all, and the train
        // releases once the pipe is charged again.
        float head_low = head, first_wagon = 0.0f;
        for (int k = 0; k < 180; ++k) {
            r.run(0.05);
            head_low = (std::min)(head_low, r.train.cars().front().pipe);
            if (k == 19) first_wagon = r.train.cars()[1].cylinder; // 2 s after opening
        }
        check(head_low > 4.5f, "realistic, 60 wagons, Т07: the head's pipe stays above 4.5 (" + std::to_string(head_low) + ")");
        check(first_wagon < 0.3f, "realistic, 60 wagons, Т07: the first wagon is not braked 2 s after the tail's cock opened (" +
                                      std::to_string(first_wagon) + ")");
        r.train.set_car_flags(r.train.cars().size() - 1, Flags::pipe_ends, simulation::pipe_cock_rear, true);
        r.run(90.0);
        float most = 0.0f;
        for (const auto& car : r.train.cars()) most = (std::max)(most, car.cylinder);
        check(most < 0.4f, "realistic, 60 wagons, Т07: released 90 s after the cock was shut (" + std::to_string(most) + ")");
    }
    {
        // A 292's accelerator at an open end still starts the emergency
        // front (a passenger train's wagons).
        Stock passenger = base;
        passenger.wagon.brakes.distributor = formats::BrakeDistributor::vr292;
        Run r(passenger, settings, 2500.0, 10);
        r.run(300.0);
        r.train.set_car_flags(r.train.cars().size() - 1, Flags::pipe_ends, simulation::pipe_cock_rear, false);
        r.run(3.0);
        check(r.train.cars()[1].cylinder > 0.5f, "realistic, 292s: the tail's end cock opened, the emergency front brakes the first wagon in 3 s (" +
                                                     std::to_string(r.train.cars()[1].cylinder) + ")");
    }
    {
        // The check from the tail (testers' note 2026-12-06): each 292's
        // accelerator fires by the fall at its own car, from the tail on,
        // two at least among the first four cars and the last four; the
        // cock shut, the accelerators closed, the train charges again.
        Stock passenger = base;
        passenger.wagon.brakes.distributor = formats::BrakeDistributor::vr292;
        Run r(passenger, settings, 2500.0, 16);
        r.run(300.0);
        const auto count = r.train.cars().size();
        r.train.set_car_flags(count - 1, Flags::pipe_ends, simulation::pipe_cock_rear, false);
        std::vector<std::size_t> fired;
        for (int k = 0; k < 100; ++k) {
            r.run(0.05);
            const auto now = r.train.take_accelerators_fired();
            fired.insert(fired.end(), now.begin(), now.end());
        }
        std::size_t head = 0, tail = 0;
        for (const auto car : fired) {
            if (car < 4) ++head;
            if (car + 4 >= count) ++tail;
        }
        std::cerr << "  292s, the check from the tail: " << fired.size() << " of " << count << " accelerators fired, " << head << " in the head, "
                  << tail << " in the tail, the first at car " << (fired.empty() ? 0 : fired.front() + 1) << std::endl;
        check(!fired.empty() && fired.front() + 4 >= count && head >= 2 && tail >= 2,
              "realistic, 292s: the check from the tail, the accelerators from the tail on, two or more at each end");
        r.train.set_car_flags(count - 1, Flags::pipe_ends, simulation::pipe_cock_rear, true);
        r.run(240.0);
        check(r.train.cars().back().pipe > 4.5f && r.train.emergency_cars() == 0,
              "realistic, 292s: the tail's cock shut, the accelerators closed, the train charged again (" +
                  std::to_string(r.train.cars().back().pipe) + ")");
    }
}

// Service steps in a passenger train (testers 2026-12-09: a 2ТЭ10М with 19
// passenger cars went into emergency from the tail on a step of 0.5 by the
// УР: every 292 drew its КДР at once and its accelerator took that for a fast
// fall). Steps of 0.5 and 1.5, V then IV: the wagons brake, no accelerator
// fires.
void test_passenger_service_steps(const Stock& base) {
    using Handle = simulation::DriverHandles::BrakeHandle;
    simulation::TrainSettings settings;
    settings.brake_model = simulation::BrakeModel::realistic;
    Stock passenger = base;
    passenger.wagon.brakes.distributor = formats::BrakeDistributor::vr292;
    Run r(passenger, settings, 2500.0, 19);
    for (const float depth : {0.5f, 1.5f}) {
        r.driver->brake = Handle::running;
        r.run(600.0);
        (void)r.train.take_emergency_starts();
        (void)r.train.take_accelerators_fired();
        const float ur = r.driver->equalising;
        r.driver->brake = Handle::service;
        std::size_t fired = 0;
        for (int k = 0; k < 600; ++k) {
            if (r.driver->brake == Handle::service && r.driver->equalising <= ur - depth) r.driver->brake = Handle::lap_feed;
            r.run(0.05);
            fired += r.train.take_accelerators_fired().size() + r.train.take_emergency_starts().size();
        }
        float least = 99.0f;
        for (std::size_t c = 1; c < r.train.cars().size(); ++c) least = (std::min)(least, r.train.cars()[c].cylinder);
        const auto step = std::to_string(depth).substr(0, 3);
        check(fired == 0 && r.train.emergency_cars() == 0,
              "realistic, 292s: a service step of " + step + " by the УР fires no accelerator (" + std::to_string(fired) + ")");
        check(least > 0.5f, "realistic, 292s: a service step of " + step + " brakes every wagon (" + std::to_string(least) + ")");
    }
    r.driver->brake = Handle::running;
}

// The emergency front passes each car once (testers 2026-12-05: after a
// coupling a 2ТЭ116 with 33 wagons of 483s held its pipe at 3.5-3.7 in II,
// every wagon in emergency: a car charged above 3.5 left it and a
// neighbour's accelerator, still open, sent it the front again, on and on).
void test_emergency_front_once(const Stock& base) {
    using Handle = simulation::DriverHandles::BrakeHandle;
    simulation::TrainSettings settings;
    settings.brake_model = simulation::BrakeModel::realistic;
    Stock stock = base;
    stock.engine.brakes.distributor = formats::BrakeDistributor::vr483;
    Run r(stock, settings, 2500.0, 33);
    r.run(600.0);
    r.driver->brake = Handle::emergency;
    r.run(0.3);
    r.driver->brake = Handle::running;
    bool fired = false;
    for (int k = 0; k < 40; ++k) {
        r.run(0.05);
        fired = fired || r.train.emergency_cars() > 0;
    }
    check(fired, "realistic, 33 wagons: VI for 0.3 s starts the emergency front");
    const auto starts = r.train.take_emergency_starts();
    check(starts.size() == 1 && starts[0].car == 0 && starts[0].cause == simulation::Train::EmergencyStart::Cause::valve,
          "realistic, 33 wagons: one front, started at the engine by its valve (" + std::to_string(starts.size()) + ")");
    r.run(240.0);
    float low = 99.0f;
    for (const auto& car : r.train.cars()) low = (std::min)(low, car.pipe);
    check(r.train.emergency_cars() == 0 && low > 4.7f, "realistic, 33 wagons: after the front, in II the train leaves emergency and charges (" +
                                                           std::to_string(r.train.emergency_cars()) + " cars in emergency, pipe " +
                                                           std::to_string(low) + ")");
    // The RTS model taken on the way: the valve works the pipe (testers
    // 2026-12-05: "no answer of the pipe to the valve" after the switch).
    r.train.set_brake_model(simulation::BrakeModel::rts);
    r.run(30.0);
    const float before = r.train.cars().front().pipe;
    r.driver->brake = Handle::service;
    r.run(4.0);
    r.driver->brake = Handle::lap;
    r.run(2.0);
    const float after = r.train.cars().front().pipe;
    check(after < before - 0.3f, "RTS model taken on the way: V lowers the pipe (" + std::to_string(before) + " -> " + std::to_string(after) + ")");
}

// An emergency held at a section whose valve is off the pipe (a КЛУБ left
// on in the other cab, its ЭПК tripped; testers 2026-12-05): one front as
// it trips, then the driver's II charges the train.
void test_held_emergency_once(const Stock& base) {
    struct Held final : simulation::CarModule {
        bool on = false;
        [[nodiscard]] std::string_view name() const override { return "held"; }
        void step(double, const simulation::EngineInputs&, simulation::EngineDemands& demands) override {
            demands = {};
            demands.emergency = on;
        }
    };
    simulation::TrainSettings settings;
    settings.brake_model = simulation::BrakeModel::realistic;
    Stock stock = base;
    stock.engine.brakes.distributor = formats::BrakeDistributor::vr483;
    auto cars = stock.cars(33);
    cars.insert(cars.begin() + 1, simulation::CarSetup{.definition = &stock.engine});
    const auto network = simulation::straight_test_track(3000.0);
    simulation::Train train(cars, settings);
    std::string error;
    check(train.place(*network, 1, 2500.0, true, &error), "held emergency: placed: " + error);
    const auto driver = simulation::attach_keyboard_driver(train, 0);
    auto held = std::make_unique<Held>();
    auto* section = held.get();
    train.set_module(1, std::move(held));
    const auto run = [&](const double seconds) {
        for (int i = 0; i < static_cast<int>(seconds / simulation::train_step); ++i) train.step();
    };
    run(600.0);
    section->on = true;
    std::size_t most = 0;
    for (int k = 0; k < 200; ++k) {
        run(0.05);
        most = (std::max)(most, train.emergency_cars());
    }
    check(most > 30, "held emergency: the other section's ЭПК sends the front (" + std::to_string(most) + ")");
    run(240.0);
    float low = 99.0f;
    for (const auto& car : train.cars()) low = (std::min)(low, car.pipe);
    const auto starts = train.take_emergency_starts();
    check(train.emergency_cars() == 0 && low > 4.7f && starts.size() == 1,
          "held emergency: one front, then in II the train charges (" + std::to_string(train.emergency_cars()) + " cars in emergency, pipe " +
              std::to_string(low) + ", fronts " + std::to_string(starts.size()) + ")");
    section->on = false;
    run(1.0);
    section->on = true;
    run(10.0);
    check(train.take_emergency_starts().size() == 1, "held emergency: tripped again, a new front");
}

// The ЭПК tripped at the driven engine (testers 2026-12-10): its exhaust
// against the valve feeding in II holds the pipe at 2.0-2.5 and the train
// braked; in III nothing feeds it and it goes to nothing; II again, the
// ЭПК still open, back to 2.0-2.5.
void test_epk_against_feed(const Stock& base) {
    using Handle = simulation::DriverHandles::BrakeHandle;
    struct Epk final : simulation::CarModule {
        simulation::KeyboardController valve;
        bool tripped = false;
        explicit Epk(std::shared_ptr<simulation::DriverHandles> handles) : valve(std::move(handles), true) {}
        [[nodiscard]] std::string_view name() const override { return "epk"; }
        void step(const double dt, const simulation::EngineInputs& in, simulation::EngineDemands& demands) override {
            valve.step(dt, in, demands);
            demands.epk_vent = tripped;
        }
    };
    simulation::TrainSettings settings;
    settings.brake_model = simulation::BrakeModel::realistic;
    Stock stock = base;
    stock.engine.brakes.distributor = formats::BrakeDistributor::vr483;
    const auto network = simulation::straight_test_track(3000.0);
    simulation::Train train(stock.cars(10), settings);
    std::string error;
    check(train.place(*network, 1, 2500.0, true, &error), "ЭПК: placed: " + error);
    auto handles = std::make_shared<simulation::DriverHandles>();
    auto module = std::make_unique<Epk>(handles);
    auto* epk = module.get();
    train.set_module(0, std::move(module));
    const auto run = [&](const double seconds) {
        for (int i = 0; i < static_cast<int>(seconds / simulation::train_step); ++i) train.step();
    };
    const auto pipe = [&] { return train.cars().front().pipe; };
    run(600.0);
    check(pipe() > 4.8f, "ЭПК: charged in II first (" + std::to_string(pipe()) + ")");
    epk->tripped = true;
    run(10.0);
    const float held = pipe();
    check(held > 2.0f && held < 2.5f, "ЭПК: in II the valve holds the pipe at 2.0-2.5 against it (" + std::to_string(held) + ", main reservoir " +
                                          std::to_string(train.cars().front().main_reservoir) + ", УР " + std::to_string(handles->equalising) +
                                          ", second car " + std::to_string(train.cars()[1].pipe) + ")");
    check(train.cars().back().cylinder > 1.0f, "ЭПК: the train braked (" + std::to_string(train.cars().back().cylinder) + ")");
    handles->brake = Handle::lap;
    run(60.0);
    check(pipe() < 0.2f, "ЭПК: in III nothing feeds the pipe, it empties (" + std::to_string(pipe()) + ")");
    handles->brake = Handle::running;
    run(10.0);
    check(pipe() > 2.0f && pipe() < 2.5f, "ЭПК: II again, back to 2.0-2.5 (" + std::to_string(pipe()) + ", main reservoir " + std::to_string(train.cars().front().main_reservoir) + ")");
    for (const auto [position, name] : {std::pair{Handle::charge, "I"}, std::pair{Handle::lap_feed, "IV"}}) {
        handles->brake = Handle::lap;
        run(60.0);
        handles->brake = position;
        float most = 0.0f;
        for (int s = 0; s < 10; ++s) {
            run(1.0);
            most = (std::max)(most, pipe());
        }
        // I as II (its wide channel no help against the ЭПК); IV no higher.
        check(most < 2.5f && pipe() > (position == Handle::charge ? 2.0f : 1.5f),
              std::string("ЭПК: in ") + name + " the pipe no higher than 2.5 (" + std::to_string(most) + ", then " + std::to_string(pipe()) + ")");
    }
    handles->brake = Handle::running;
    epk->tripped = false;
    run(240.0);
    check(pipe() > 4.8f, "ЭПК: closed, II charges the train again (" + std::to_string(pipe()) + ")");
}

// The 254's I (EngineFlags 1) keeps the engine let off while its
// distributor stays applied (Крылов p. 115), and only so long: once the
// distributor has released, its next application brakes the engine. Until
// 2026-12-17 a 483 released in II and applied again by a step a few seconds
// later, its side not yet empty, kept the engine let off for good (testers,
// a ВЛ80с: no step braked the engine after an I of the 254).
void test_254_release_hold(const Stock& base) {
    using Handle = simulation::DriverHandles::BrakeHandle;
    struct Valves final : simulation::CarModule {
        simulation::KeyboardController valve;
        bool release = false; // the 254 in I
        explicit Valves(std::shared_ptr<simulation::DriverHandles> handles) : valve(std::move(handles), true) {}
        [[nodiscard]] std::string_view name() const override { return "valves"; }
        void step(const double dt, const simulation::EngineInputs& in, simulation::EngineDemands& demands) override {
            valve.step(dt, in, demands);
            demands.release_train_brake = release;
        }
    };
    simulation::TrainSettings settings;
    settings.brake_model = simulation::BrakeModel::realistic;
    Stock stock = base;
    stock.engine.brakes.distributor = formats::BrakeDistributor::vr483;
    const auto network = simulation::straight_test_track(3000.0);
    simulation::Train train(stock.cars(10), settings);
    std::string error;
    check(train.place(*network, 1, 2500.0, true, &error), "254's I: placed: " + error);
    auto handles = std::make_shared<simulation::DriverHandles>();
    auto module = std::make_unique<Valves>(handles);
    auto* valves = module.get();
    train.set_module(0, std::move(module));
    const auto run = [&](const double seconds) {
        for (int i = 0; i < static_cast<int>(seconds / simulation::train_step); ++i) train.step();
    };
    const auto engine = [&] { return train.cars().front().cylinder; };
    const auto step = [&] { // V for 2.5 s (some 0.5 atm), then III
        handles->brake = Handle::service;
        run(2.5);
        handles->brake = Handle::lap;
        run(20.0);
    };
    run(600.0);
    step();
    check(engine() > 0.5f, "254's I: a step brakes the engine (" + std::to_string(engine()) + ")");
    valves->release = true;
    run(5.0);
    valves->release = false;
    run(10.0);
    check(engine() < 0.1f, "254's I: let off by I, the engine stays let off in II, its distributor applied (" + std::to_string(engine()) + ")");
    // II: the engine's 483 releases within a few seconds, its side empty
    // some 11 s after; the next step comes before that.
    handles->brake = Handle::running;
    run(8.0);
    step();
    check(engine() > 0.5f, "254's I: released in II, the next step brakes the engine again (" + std::to_string(engine()) + ")");
    // Let off by I, then braked by the 254 and released by it (not in I):
    // the distributor's air stays out (testers 2026-12-23, a ВЛ10: after
    // the 254's own application and release the cylinder filled again from
    // the distributor with the pipe as it was).
    handles->brake = Handle::running;
    run(120.0);
    step();
    valves->release = true;
    run(5.0);
    valves->release = false;
    run(10.0);
    const float let_off = engine();
    handles->independent = 3.0f;
    run(10.0);
    const float independent = train.cars().front().independent;
    handles->independent = 0.0f;
    run(20.0);
    std::cerr << "  254 after I: " << let_off << ", its own brake " << independent << ", released: cylinder " << engine()
              << ", independent " << train.cars().front().independent << ", channel " << train.cars().front().distributor_channel << std::endl;
    check(let_off < 0.1f && independent > 2.5f && engine() < 0.1f,
          "254's I, then the 254's own brake and its release: the distributor's air stays out (" + std::to_string(engine()) + ")");
}

// The УР's own leaks by the brakes' condition (testers 2026-12-11): in IV
// the УР loses 0.1 atm in 3 min at 5, 0.3 at 1, none "off"; II makes them
// up.
void test_equalising_leak(const Stock& base) {
    using Handle = simulation::DriverHandles::BrakeHandle;
    for (const int condition : {0, 5, 1}) {
        simulation::TrainSettings settings;
        settings.brake_model = simulation::BrakeModel::realistic;
        const auto network = simulation::straight_test_track(3000.0);
        simulation::Train train(base.cars(5), settings);
        if (condition > 0) train.set_brake_condition(condition, 1);
        std::string error;
        check(train.place(*network, 1, 2500.0, true, &error), "УР leak: placed: " + error);
        const auto handles = simulation::attach_keyboard_driver(train);
        const auto run = [&](const double seconds) {
            for (int i = 0; i < static_cast<int>(seconds / simulation::train_step); ++i) train.step();
        };
        run(300.0);
        const float charged = handles->equalising;
        handles->brake = Handle::lap_feed;
        run(180.0);
        const float lost = charged - handles->equalising;
        const float low = condition == 0 ? -0.001f : condition == 5 ? 0.085f : 0.26f;
        const float high = condition == 0 ? 0.001f : condition == 5 ? 0.105f : 0.31f;
        check(lost >= low && lost <= high, "УР leak at condition " + std::to_string(condition) + ": " + std::to_string(lost) + " atm in IV in 3 min (from " +
                                               std::to_string(charged) + ")");
        handles->brake = Handle::running;
        run(120.0);
        check(handles->equalising > charged - 0.01f, "УР leak at condition " + std::to_string(condition) + ": II makes it up (" +
                                                         std::to_string(handles->equalising) + ")");
    }
}

// I by the train's length (testers 2026-11-19): the pipe at the engine
// runs ahead of the УР, and the longer the train the slower it rises.
void test_charge_by_length(const Stock& stock) {
    using Handle = simulation::DriverHandles::BrakeHandle;
    simulation::TrainSettings settings;
    settings.brake_model = simulation::BrakeModel::realistic;
    float rise[3]{};
    const std::size_t lengths[3] = {0, 10, 60};
    for (int k = 0; k < 3; ++k) {
        const auto wagons = lengths[k];
        Run r(stock, settings, 2500.0, wagons);
        r.run(wagons > 20 ? 600.0 : 200.0);
        r.driver->brake = Handle::service;
        r.run(4.0);
        r.driver->brake = Handle::lap;
        r.run(10.0);
        const float before = r.train.cars().front().pipe;
        r.driver->brake = Handle::charge;
        r.run(2.0);
        const float head = r.train.cars().front().pipe;
        rise[k] = head - before;
        check(head > r.driver->equalising + 0.1f,
              "realistic, " + std::to_string(wagons) + " wagons: in I the pipe at the engine runs ahead of the УР (" +
                  std::to_string(head) + " / " + std::to_string(r.driver->equalising) + ")");
        if (wagons == 60)
            check(head < r.train.cars().front().main_reservoir - 1.0f,
                  "realistic, 60 wagons: in I the pipe does not leap to the main reservoir (" + std::to_string(head) + ")");
    }
    check(rise[0] > rise[1] && rise[1] > rise[2], "realistic: in I the longer the train the slower the pipe rises");

    // A push in I from II for 1 or 2 s (testers' note 2026-12-06 on the
    // 394): the pipe at the engine rises at most by the note's table, by the
    // train's length, as the main reservoir leads it (the table: 0.80 over
    // 0.53 MPa).
    float pushed[3][2]{};
    int which = 0;
    for (const std::size_t wagons : {std::size_t{2}, std::size_t{10}, std::size_t{60}}) {
        for (const double held : {1.0, 2.0}) {
            Run r(stock, settings, 2900.0, wagons);
            r.run(wagons > 20 ? 600.0 : 200.0);
            const auto& head = r.train.cars().front();
            const float before = head.pipe;
            const float lead = (head.main_reservoir - before) / ((0.80f - 0.53f) / 0.0980665f);
            float length = 0.0f;
            for (const auto& car : r.train.cars()) length += car.definition && car.definition->length > 1.0f ? car.definition->length : 14.0f;
            float most = before;
            r.driver->brake = Handle::charge;
            for (int s = 0; s < static_cast<int>(held / simulation::train_step + 0.5); ++s) {
                r.train.step();
                most = (std::max)(most, r.train.cars().front().pipe);
            }
            r.driver->brake = Handle::running;
            for (int s = 0; s < static_cast<int>(5.0 / simulation::train_step); ++s) {
                r.train.step();
                most = (std::max)(most, r.train.cars().front().pipe);
            }
            // From 350 m the table's 0.083 MPa in 1 s. Held 2 s no shelf
            // (testers 2026-12-20; the table's 2 s row was 0.083 too): more
            // than in 1 s, the pipe running the push ahead of the УР.
            const float table = length >= 350.0f && held < 1.5 ? 0.083f / 0.0980665f * lead : -1.0f;
            pushed[which / 2][which % 2] = most - before;
            ++which;
            std::cerr << "  I for " << held << " s, " << wagons << " wagons (" << length << " m): the pipe at the engine " << before << " -> "
                      << most << " atm (the table: +" << table << ")" << std::endl;
            check(most - before > 0.3f, "a push in I raises the pipe at the engine");
            if (table > 0.0f)
                check(most - before < table + 0.05f && most - before > 0.6f * table,
                      "a push in I: the pipe at the engine rises about by the table, " + std::to_string(wagons) + " wagons");
        }
    }
    check(pushed[0][1] > pushed[1][1] && pushed[1][1] > pushed[2][1] && pushed[1][1] > pushed[1][0] + 0.2f &&
              pushed[2][1] > pushed[2][0] + 0.15f && pushed[2][1] < pushed[2][0] + 0.6f,
          "a push in I: the shorter the train and the longer held, the higher (a long train's no shelf from 1 to 2 s)");
}

// The distributors go with their cars (RealisticAir::cut, join): a coupling
// made while the pipe stood low at the joint kept the 483s' РК as they were
// (until 2026-12-07 every car's was reset to the pipe of that moment, and a
// network double traction's service application braked no engine).
void test_air_carried_over_couplings(const Stock& stock) {
    Run r(stock, {}, 1500.0, 4);
    r.train.set_brake_model(simulation::BrakeModel::realistic);
    r.run(240.0);
    const float charged = r.train.cars()[2].control;
    check(charged > 4.5f, "carried air: the wagons' РК charged (" + std::to_string(charged) + ")");
    // A cut put behind, its air empty.
    std::vector<simulation::CarSetup> setups(3, simulation::CarSetup{.definition = &stock.wagon});
    simulation::Train cut(setups);
    cut.set_brake_model(simulation::BrakeModel::realistic);
    std::string error;
    check(cut.place(*r.network, 1, r.train.rear_end()->offset() - 0.5, true, &error), "carried air: the cut placed: " + error);
    // The pipe low at the moment of the coupling (the network game's).
    for (std::size_t i = 1; i < r.train.cars().size(); ++i) {
        const auto& c = r.train.cars()[i];
        r.train.set_air(i, {.pipe = 1.0f, .charging_pipe = c.charging_pipe, .cylinder = c.cylinder, .auxiliary = c.auxiliary,
                            .control = c.control, .main_reservoir = c.main_reservoir});
    }
    check(r.train.couple(cut, false, true, 0.0), "carried air: coupled");
    r.train.step();
    check(r.train.cars().size() == 8, "carried air: eight cars");
    check(r.train.cars()[2].control > charged - 0.2f,
          "carried air: a wagon's РК kept through the coupling (" + std::to_string(r.train.cars()[2].control) + ")");
    // A cut keeps them too.
    const float before = r.train.cars()[2].control;
    auto rear = r.train.uncouple(3, true, false);
    check(rear != nullptr, "carried air: cut again");
    r.train.step();
    rear->step();
    check(near(r.train.cars()[2].control, before, 0.2), "carried air: the front part's wagon keeps its РК");
}

// The server's world step meets the trains outside it (the players', its
// `others`) as another computer's: its train is held at one as at a wall,
// the force told to `met` for that train's owner, no coupling made (its
// owner's game asks it); the other train is not moved. Until 2026-12-14
// the server's trains ran through the players' trains.
void test_world_others(const Stock& stock) {
    auto network = simulation::straight_test_track(3000.0);
    auto run = std::make_unique<simulation::TrainRun>();
    run->train = std::make_unique<simulation::Train>(std::vector<simulation::CarSetup>{{.definition = &stock.engine}});
    simulation::Train players(stock.cars(3));
    check(players.place(*network, 1, 1500.0, true), "others: the player's train placed");
    check(run->train->place(*network, 1, players.rear_end()->offset() - 3.0, true), "others: the server's engine placed");
    run->train->add_velocity(1.0f);
    const double rear = players.rear_end()->offset();
    const auto players_cars = players.cars().size();
    simulation::Dispatcher dispatcher(*network);
    simulation::SpeedLimits limits(*network, 0.0f);
    int coupled = 0, asked = 0;
    float pushed = 0.0f;
    simulation::WorldHooks hooks;
    hooks.met = [&](const simulation::ContactResult& result) {
        if (result.outcome == simulation::ContactOutcome::coupled) ++coupled;
        if (result.couple_asked) ++asked;
        if (result.absorbed == &players && !result.push_front) pushed = (std::max)(pushed, result.push);
        return false;
    };
    const auto runs = [&] { return std::vector<simulation::TrainRun*>{run.get()}; };
    std::array<simulation::Train*, 1> others{&players};
    const simulation::TrainWorld world{.dispatcher = dispatcher, .signals = nullptr, .limits = limits, .others = others};
    for (int i = 0; i < 200; ++i) simulation::step_world(runs, world, hooks);
    check(coupled == 0 && asked > 0, "others: no coupling made, asked (" + std::to_string(asked) + ")");
    check(pushed > 0.0f, "others: the force into the player's train's rear end told (" + std::to_string(pushed) + " N)");
    check(run->train->front_end()->offset() < rear + 0.05, "others: the server's train held at it, not through it");
    check(std::abs(players.rear_end()->offset() - rear) < 1e-6 && players.cars().size() == players_cars, "others: the player's train not moved here");
}

// A network game whose server alone couples (protocol v2 revision 2): a
// meeting that would couple is reported asked, nothing coupled here; ours
// held at another computer's train as at a wall, two of ours at a common
// speed; the ends that met told.
void test_couple_asks(const Stock& stock) {
    auto network = simulation::straight_test_track(3000.0);
    std::vector<simulation::CarSetup> setups(5, simulation::CarSetup{.definition = &stock.wagon});
    std::string error;
    {
        simulation::Train far(setups);
        simulation::Train own(std::vector<simulation::CarSetup>{{.definition = &stock.engine}});
        check(far.place(*network, 1, 1500.0, true, &error), "asks: the cars placed: " + error);
        check(own.place(*network, 1, far.rear_end()->offset() - 0.3, true, &error), "asks: the engine placed: " + error);
        own.add_velocity(0.5f);
        std::array<simulation::Train*, 2> trains{&own, &far};
        const std::array<std::uint8_t, 2> passive{0, 1};
        int asked = 0, coupled = 0;
        bool ends = true;
        for (int i = 0; i < 100; ++i) {
            for (const auto& result : simulation::resolve_contacts(trains, passive, true)) {
                if (result.outcome == simulation::ContactOutcome::coupled) ++coupled;
                if (result.couple_asked) {
                    ++asked;
                    ends = ends && result.survivor == &own && result.absorbed == &far && result.survivor_front && !result.absorbed_front;
                }
            }
            own.step();
        }
        check(asked > 0 && coupled == 0 && ends, "asks: ours at another's train: asked (" + std::to_string(asked) + "), not coupled, its front to the rear");
        check(own.cars().size() == 1 && far.cars().size() == 5, "asks: both trains as they were");
        check(own.speed() < 0.05 && own.front_end()->offset() < far.rear_end()->offset() + 0.05, "asks: ours held at it as at a wall");
    }
    {
        // Two of ours: the common speed, nothing coupled.
        simulation::Train ahead(setups);
        simulation::Train behind(std::vector<simulation::CarSetup>{{.definition = &stock.engine}});
        check(ahead.place(*network, 1, 2500.0, true, &error), "asks: ours ahead placed: " + error);
        check(behind.place(*network, 1, ahead.rear_end()->offset() - 0.3, true, &error), "asks: ours behind placed: " + error);
        behind.add_velocity(0.5f);
        std::array<simulation::Train*, 2> trains{&ahead, &behind};
        int asked = 0, coupled = 0;
        for (int i = 0; i < 100; ++i) {
            for (const auto& result : simulation::resolve_contacts(trains, {}, true)) {
                if (result.outcome == simulation::ContactOutcome::coupled) ++coupled;
                if (result.couple_asked) ++asked;
            }
            ahead.step();
            behind.step();
        }
        check(asked > 0 && coupled == 0 && ahead.cars().size() == 5 && behind.cars().size() == 1, "asks: two of ours: asked, not coupled");
        check(ahead.speed() > 0.01 && std::abs(ahead.speed() - behind.speed()) < 0.1,
              "asks: two of ours go on at a common speed (" + std::to_string(ahead.speed()) + ", " + std::to_string(behind.speed()) + " m/s)");
        // Without the server: they couple here, as ever.
        simulation::Train again(setups);
        simulation::Train engine(std::vector<simulation::CarSetup>{{.definition = &stock.engine}});
        check(again.place(*network, 1, 900.0, true, &error) && engine.place(*network, 1, again.rear_end()->offset() - 0.3, true, &error),
              "asks: a pair placed: " + error);
        engine.add_velocity(0.5f);
        std::array<simulation::Train*, 2> pair{&again, &engine};
        for (int i = 0; i < 100 && coupled == 0; ++i) {
            for (const auto& result : simulation::resolve_contacts(pair))
                if (result.outcome == simulation::ContactOutcome::coupled) ++coupled;
            again.step();
            engine.step();
        }
        check(coupled == 1 && again.cars().size() == 6, "asks: not asking: coupled here");
    }
}

// The network game's pusher (2026-12-07): ours meeting another computer's
// train (passive) stops at it as at a wall and tells the force; the other
// is not moved here; the force put on a train (Train::set_push) moves it.
void test_pusher(const Stock& stock) {
    auto network = simulation::straight_test_track(3000.0);
    std::vector<simulation::CarSetup> setups(5, simulation::CarSetup{.definition = &stock.wagon});
    simulation::Train far(setups);
    simulation::Train own(std::vector<simulation::CarSetup>{{.definition = &stock.engine}});
    std::string error;
    check(far.place(*network, 1, 1500.0, true, &error), "pusher: the cars placed: " + error);
    check(own.place(*network, 1, far.rear_end()->offset() - 0.3, true, &error), "pusher: the engine placed: " + error);
    // Its coupler held open: it only pushes.
    own.set_car_flags(0, simulation::Train::CarFlags::coupler_open, simulation::coupler_open_front, true);
    own.add_velocity(0.5f);
    const double far_rear = far.rear_end()->offset();
    std::array<simulation::Train*, 2> trains{&own, &far};
    const std::array<std::uint8_t, 2> passive{0, 1};
    float pushed = 0.0f;
    bool front_end = true;
    for (int i = 0; i < 100; ++i) {
        for (const auto& result : simulation::resolve_contacts(trains, passive)) {
            if (result.survivor == &own && result.absorbed == &far && result.push > 0.0f) {
                pushed = (std::max)(pushed, result.push);
                front_end = result.push_front;
            }
        }
        own.step();
    }
    check(pushed > 0.0f && !front_end, "pusher: ours pushed the other at its rear end (" + std::to_string(pushed) + " N)");
    check(near(far.rear_end()->offset(), far_rear, 1e-6), "pusher: the other train is not moved here (its owner moves it)");
    check(own.speed() < 0.05, "pusher: ours stands at it as at a wall");
    check(own.front_end()->offset() < far_rear + 0.05, "pusher: ours did not run into it");
    // The other's place put a little into ours (its owner's and the server's
    // a few tenths of a metre apart): no impact, both standing (testers
    // 2026-12-07: a part given back at a cut derailed against it).
    simulation::Train shown(setups);
    simulation::Train under(std::vector<simulation::CarSetup>{{.definition = &stock.engine}});
    check(shown.place(*network, 1, 600.0, true, &error), "pusher: the shown cars placed: " + error);
    check(under.place(*network, 1, shown.rear_end()->offset() + 0.25, true, &error), "pusher: ours placed into them: " + error);
    std::array<simulation::Train*, 2> overlapping{&under, &shown};
    bool collided = false;
    for (int i = 0; i < 20; ++i) {
        for (const auto& result : simulation::resolve_contacts(overlapping, passive))
            if (result.outcome == simulation::ContactOutcome::collision) collided = true;
        under.step();
    }
    check(!collided && !under.derailed(), "pusher: the other's place already into ours is no collision");
    // The force on a train: it moves towards its front while pushed at its
    // rear, and the push lapses without a new one.
    simulation::Train pushed_train(setups);
    check(pushed_train.place(*network, 1, 2500.0, true, &error), "pusher: placed: " + error);
    for (int i = 0; i < 20; ++i) {
        pushed_train.set_push(false, 200000.0f, 0.3);
        pushed_train.step();
    }
    const double moving = pushed_train.speed();
    check(moving > 0.05, "pusher: pushed at its rear it moves on (" + std::to_string(moving) + " m/s)");
    // The last push holds 0.3 s, then none: the cars' mean speed (their
    // springs pass it on among them) no longer grows.
    const auto mean = [&] {
        double sum = 0.0;
        for (const auto& car : pushed_train.cars()) sum += car.velocity;
        return sum / static_cast<double>(pushed_train.cars().size());
    };
    for (int i = 0; i < 8; ++i) pushed_train.step();
    const double lapsed = mean();
    for (int i = 0; i < 20; ++i) pushed_train.step();
    check(!pushed_train.pushed() && mean() <= lapsed + 1e-4,
          "pusher: no more pushes, no more force (" + std::to_string(lapsed) + " -> " + std::to_string(mean()) + " m/s)");
}

int main() {
    test_units();
    const Stock stock;
    test_charge_by_length(stock);
    test_end_cock(stock);
    test_sections_418(stock);
    test_emergency_front_once(stock);
    test_passenger_service_steps(stock);
    test_held_emergency_once(stock);
    test_epk_against_feed(stock);
    test_254_release_hold(stock);
    test_equalising_leak(stock);
    test_horn_air(stock);
    test_parse(stock);
    test_brakes(stock);
    test_buffer_stop(stock);
    test_turn_around(stock);
    test_sway(stock);
    test_body_settles(stock);
    test_travel_after_stop(stock);
    test_save_restore(stock, simulation::BrakeModel::rts);
    test_save_restore(stock, simulation::BrakeModel::realistic);
    test_save_restore(stock, simulation::BrakeModel::realistic, true);
    test_save_restore(stock, simulation::BrakeModel::realistic, false, true);
    test_module_blocks(stock);
    test_restore_other_consist(stock);
    test_restore_without_place(stock);
    test_rail_joints(stock);
    test_slide_off(stock);
    test_overturn(stock);
    test_hit(stock);
    test_no_derailment(stock);
    test_joint_forces(stock);
    test_brake_shoes(stock);
    test_adhesion(stock);
    test_uncouple(stock);
    test_contacts(stock);
    test_light_contacts();
    test_air_carried_over_couplings(stock);
    test_pusher(stock);
    test_couple_asks(stock);
    test_world_others(stock);
    test_step_world(stock);
    test_car_ids(stock);
    test_ept();
    test_ept_own_requests();
    test_ept_emergency();
    test_realistic_air(stock);
    test_physical_air(stock);
    test_device_data(stock);
    test_auto_mode();
    test_brake_condition(stock);
    test_set_air_realistic(stock);
    test_distributor_stability(stock);
    test_draft_gears();
    test_car_menu(stock);
    test_broken_and_sand(stock);
    test_wheel_slip(stock);
    test_wheel_flats(stock);
    test_engine_keys();
    test_trailer_cables();
    if (failures == 0) std::cout << "train tests passed\n";
    return failures == 0 ? 0 : 1;
}
