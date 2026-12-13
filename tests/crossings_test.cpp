// Level crossings: openRTS's approach section and RTS's own distance / speed,
// side by side on a synthetic track. The crossing has one rail item at 1000 m
// of a straight 5 km track; the train is placed by its front.
#include <cmath>
#include <iostream>
#include <memory>
#include <string>

#include <openrts/formats/rolling_stock.hpp>
#include <openrts/formats/route_world.hpp>
#include <openrts/formats/track_database.hpp>
#include <openrts/formats/track_sections.hpp>
#include <openrts/simulation/crossings.hpp>
#include <openrts/simulation/track_network.hpp>
#include <openrts/simulation/train.hpp>

namespace {

using namespace openrts;

int failures = 0;

void check(const bool condition, const std::string& what) {
    if (!condition) {
        std::cerr << "FAIL: " << what << '\n';
        ++failures;
    }
}

// A straight 5 km track with one level crossing item at 1000 m.
std::unique_ptr<simulation::TrackNetwork> crossing_track() {
    std::string placements;
    for (int i = 0; i < 10; ++i) placements += "1 0 0 0 0 1 1 00 0 0 0 0 " + std::to_string(i * 500.0) + " 0 0 0 ";
    const std::string database = "SIMISA@@@@@@@@@@JINX0T0t______\nTrackDB ( Serial ( 1 ) TrackNodes ( 3\n"
                                 "TrackNode ( 1 TrVectorNode ( TrVectorSections ( 10 " + placements
        + ") TrItemRefs ( 1 TrItemRef ( 0 ) ) ) TrPins ( 1 1 TrPin ( 2 1 ) TrPin ( 3 1 ) ) )\n"
          "TrackNode ( 2 TrEndNode ( 0 ) UiD ( 0 0 0 0 0 0 0 0 0 0 0 0 ) TrPins ( 1 0 TrPin ( 1 1 ) ) )\n"
          "TrackNode ( 3 TrEndNode ( 0 ) UiD ( 0 0 0 0 0 0 0 0 0 0 0 0 ) TrPins ( 1 0 TrPin ( 1 0 ) ) )\n"
          ") TrItemTable ( 1\n"
          "LevelCrItem ( TrItemId ( 0 ) TrItemSData ( 1000 00000002 ) )\n"
          ") )\n";
    const std::string sections = "SIMISA@@@@@@@@@@JINX0T0t______\nTrackSections ( 1\n"
                                 "    TrackSection ( 1 SectionSize ( 1.5 500 ) )\n)\nTrackShapes ( 0 )\n";
    auto library = formats::parse_track_sections(sections);
    auto db = formats::parse_track_database(database);
    if (!library.ok() || !db.ok()) return nullptr;
    return std::make_unique<simulation::TrackNetwork>(std::move(db), std::move(library));
}

const std::string engine_text = R"(Wagon ( loco Type ( Engine ) Mass ( 80t ) Size ( 3m 4m 20m ) WheelRadius ( 0.6m )
    Coupling ( Spring ( Stiffness ( 1e6 1e6 ) Damping ( 1e6 1e6 ) Break ( 1e7 1e7 ) r0 ( 0.1m 0.1m ) ) )
    Friction ( 1000 1 0 0 1 ) Adheasion ( 0.2 0.3 2 0 )
    BrakeEquipmentType ( "Triple_valve, Auxilary_reservoir" ) BrakeSystemType ( "Air_single_pipe" )
    MaxBrakeForce ( 100kN ) TripleValveRatio ( 2.5 ) MaxReleaseRate ( 20 ) MaxApplicationRate ( 30 )
    MaxAuxilaryChargingRate ( 2 ) BrakeCylinderPressureForMaxBrakeBrakeForce ( 55 ) )
Engine ( loco Type ( Electric ) MaxPower ( 2000kW ) MaxForce ( 200kN ) MaxVelocity ( 100km/h ) AirBrakesMainResVolume ( 30 ) ))";

formats::WorldObjectPlacement crossing_object() {
    formats::WorldObjectPlacement object{.kind = formats::WorldObjectKind::level_crossing, .uid = 42};
    object.rail_items = {0};
    object.road_items = {7};
    object.crossing_parameters = {25.0f, 50.0f};
    object.crossing_timing = {60.0f, 60.0f, 5.0f};
    object.crossing_tracks = 1;
    return object;
}

void test_manual_open_and_close(simulation::TrackNetwork& network) {
    simulation::CrossingSystem system(network);
    system.add(crossing_object());
    check(system.manual_close(42), "manual close command accepted");
    for (int i = 0; i < 10; ++i) system.update({}, 1.0);
    check(system.info(42) && !system.info(42)->closed &&
          system.info(42)->state == simulation::CrossingState::warned,
          "10-second warning ends but the crossing is not CLOSED while barriers are still moving");
    for (int i = 0; i < 3; ++i) system.update({}, 1.0);
    check(system.info(42) && !system.info(42)->closed,
          "the field state remains WARNED until the barrier reaches its lower stop");
    system.update({}, 1.0);
    check(system.info(42) && system.info(42)->barriers_fully_closed && system.info(42)->closed,
          "CLOSED is reported only after the barriers are fully lowered");
    check(system.manual_open(42), "manual open command accepted when no train or route occupies the crossing");
    system.update({}, 1.0);
    check(system.info(42) && system.info(42)->state == simulation::CrossingState::warned &&
          !system.info(42)->closed,
          "manual open reports a transition until the barriers are fully raised");
    check(system.info(42) && system.info(42)->barrier_position < 1.0,
          "manual open starts raising the barriers");
}

void test_approach(const formats::WagonDefinition& engine, simulation::TrackNetwork& network) {
    simulation::CrossingSystem system(network);
    system.add(crossing_object());
    const auto* info = system.info(42);
    check(info != nullptr, "the crossing is added");
    if (!info) return;
    check(info->position.has_value(), "the crossing exposes its rail position for the Track control schematic");
    check(std::abs(info->half_width - 5.0) < 1e-9, "one track without coordinates: half width 5 m, as a two-track one by coordinates");
    check(std::abs(info->barrier_time - 7.0) < 1e-9, "approach mode: the gates' 7..9 s, here the 7 s floor");
    check(system.state(7) == simulation::CrossingState::open, "no train: open");

    simulation::Train train({{.definition = &engine}});
    const simulation::Train* trains[] = {&train};
    std::string error;
    check(train.place(network, 1, 1000.0, true, &error), "train placed on the crossing: " + error);
    system.update(trains, 600.0);
    check(system.closed(7), "a train that has never moved still holds the crossing it stands on");
    check(train.place(network, 1, 500.0, true, &error), "train placed at 500 m: " + error);
    system.update(trains, 600.0);
    check(!system.warned(7) && !system.closed(7), "a train that has never moved holds nothing ahead of it");
    train.add_velocity(10.0f);
    system.update(trains, 1.0);
    check(system.warned(7) && !system.closed(7), "the approach section warns at once, the barriers wait");

    for (int i = 0; i < 8; ++i) system.update(trains, 1.0);
    check(!system.closed(7), "the 10-second close delay has not elapsed");
    system.update(trains, 1.0);
    check(system.info(42) && system.info(42)->state == simulation::CrossingState::warned &&
          !system.closed(7), "10 s after warning: barrier movement has started, not yet CLOSED");
    for (int i = 0; i < 5; ++i) system.update(trains, 1.0);
    check(system.closed(7), "the barriers are fully lowered after their 5-second travel");

    // Occupancy keeps the crossing closed; the release timer starts only
    // after the whole train has cleared the crossing.
    check(train.place(network, 1, 1000.0, true, &error), "train stopped on the crossing: " + error);
    system.update(trains, 0.0);
    check(system.closed(7), "a stopped train on the crossing holds it closed");

    check(train.place(network, 1, 1500.0, true, &error), "train moved past the crossing: " + error);
    system.update(trains, 0.0);
    for (int i = 0; i < 7; ++i) system.update(trains, 1.0);
    check(system.closed(7), "the release delay runs before it opens");
    system.update(trains, 1.0);
    check(system.info(42) && system.info(42)->state == simulation::CrossingState::warned &&
          !system.closed(7), "after the 8-second release relay, opening travel is still WARNED");
    for (int i = 0; i < 4; ++i) system.update(trains, 1.0);
    check(!system.closed(7) && !system.warned(7), "the barriers are fully raised after their 5-second travel");

    // Backing into the approach section from the far side: the rear leads.
    check(train.place(network, 1, 1500.0, true, &error), "train placed beyond the crossing: " + error);
    train.add_velocity(-10.0f);
    system.update(trains, 1.0);
    check(system.warned(7) && !system.closed(7), "backing in: the rear's approach section warns");
    for (int i = 0; i < 8; ++i) system.update(trains, 1.0);
    check(!system.closed(7), "backing in: close delay is still running");
    system.update(trains, 1.0);
    check(system.info(42) && system.info(42)->state == simulation::CrossingState::warned &&
          !system.closed(7), "backing in: barrier movement starts after the 10-second warning");
    for (int i = 0; i < 5; ++i) system.update(trains, 1.0);
    check(system.closed(7), "backing in: barriers fully lowered after their travel time");
}


} // namespace

int main() {
    const auto network = crossing_track();
    check(network != nullptr, "crossing track builds");
    if (!network) return 1;
    const auto engine = formats::parse_wagon(engine_text);
    check(engine.ok(), "the test engine parses");
    if (!engine.ok()) return 1;

    test_approach(engine, *network);
    test_manual_open_and_close(*network);

    if (failures == 0) std::cout << "crossings: all checks passed\n";
    return failures == 0 ? 0 : 1;
}
