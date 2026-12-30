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
#include <openrts/net/crossings.hpp>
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
    formats::WorldObjectPlacement object{.kind = formats::WorldObjectKind::level_crossing, .uid = 42,
        .shape_file = "R-rrcros_1track_no_bar.s"};
    object.rail_items = {0};
    object.road_items = {7};
    object.crossing_parameters = {25.0f, 50.0f};
    object.crossing_timing = {60.0f, 60.0f, 5.0f};
    object.crossing_tracks = 1;
    return object;
}

void test_crossing_station_flag_roundtrip() {
    const net::CrossingStatePacket source{
        .uid = 42,
        .state = 1,
        .flags = net::crossing_train_approaching,
        .directions = static_cast<std::uint8_t>(net::crossing_even_direction | net::crossing_station),
        .barrier_position = 0.5f,
        .close_remaining = 2.0f,
        .approach_distance = 321.0f,
        .glyph = net::CrossingGlyphKind::railway_crossing,
    };
    const auto decoded = net::decode_crossing_state(net::encode_crossing_state(source));
    check(decoded.has_value(), "station crossing state packet decodes");
    if (decoded) {
        check((decoded->directions & net::crossing_station) != 0,
              "station/line classification survives network serialization");
        check((decoded->directions & net::crossing_even_direction) != 0,
              "direction indication survives with station classification");
        check(std::abs(decoded->approach_distance - 321.0f) < 1e-4f,
              "live train distance survives crossing state network serialization");
        check(decoded->glyph == net::CrossingGlyphKind::railway_crossing,
              "crossing glyph identity survives network serialization");
        auto legacy_body = net::encode_crossing_state(source);
        legacy_body.pop_back(); // the pre-glyph 19-byte state packet
        const auto legacy = net::decode_crossing_state(legacy_body);
        check(legacy.has_value() && legacy->glyph == net::CrossingGlyphKind::railway_crossing,
              "legacy state packet receives the default shared glyph");
        auto invalid_glyph = net::encode_crossing_state(source);
        invalid_glyph.back() = 0;
        check(!net::decode_crossing_state(invalid_glyph).has_value(),
              "unknown crossing glyph identifiers are rejected");
    }
}

void test_approach(const formats::WagonDefinition& engine, simulation::TrackNetwork& network) {
    simulation::CrossingSystem system(network);
    system.add(crossing_object());
    const auto* info = system.info(42);
    check(info != nullptr, "the crossing is added");
    if (!info) return;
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
    check(info->approach_distance > 0.0, "the panel receives the live distance to the crossing");
    check(info->approach_even != info->approach_odd, "only the approached-side detector is illuminated");

    for (int i = 0; i < 13; ++i) system.update(trains, 1.0);
    check(system.closed(7), "14 s of warning: closed");

    train.add_velocity(-10.0f);
    system.update(trains, 10.0);
    check(system.closed(7), "a stopped train in the section holds it closed");

    check(train.place(network, 1, 1500.0, true, &error), "train moved past the crossing: " + error);
    train.add_velocity(10.0f);
    for (int i = 0; i < 7; ++i) system.update(trains, 1.0);
    check(system.closed(7), "the release delay runs before it opens");
    system.update(trains, 1.0);
    check(!system.closed(7) && !system.warned(7), "8 s after the train left: open");

    // Backing into the approach section from the far side: the rear leads.
    check(train.place(network, 1, 1500.0, true, &error), "train placed beyond the crossing: " + error);
    train.add_velocity(-10.0f);
    system.update(trains, 1.0);
    check(system.warned(7) && !system.closed(7), "backing in: the rear's approach section warns");
    for (int i = 0; i < 13; ++i) system.update(trains, 1.0);
    check(system.closed(7), "backing in: closed after the warning");
}

void test_rts(const formats::WagonDefinition& engine, simulation::TrackNetwork& network) {
    simulation::CrossingSettings settings;
    settings.mode = simulation::CrossingMode::rts;
    simulation::CrossingSystem system(network, settings);
    system.add(crossing_object());
    const auto* info = system.info(42);
    check(info != nullptr && std::abs(info->barrier_time - 5.0) < 1e-9, "RTS mode: the route's own gate time");
    if (!info) return;

    simulation::Train train({{.definition = &engine}});
    const simulation::Train* trains[] = {&train};
    std::string error;
    check(train.place(network, 1, 500.0, true, &error), "RTS train placed at 500 m: " + error);
    system.update(trains, 600.0);
    check(!system.warned(7) && !system.closed(7), "RTS: a train that has never moved marks nothing ahead");
    train.add_velocity(10.0f);
    system.update(trains, 1.0);
    check(system.warned(7) && !system.closed(7), "500 m at 10 m/s: 50 s, warned but not closed");

    check(train.place(network, 1, 820.0, true, &error), "RTS line-crossing train placed at 820 m: " + error);
    train.add_velocity(10.0f);
    system.update(trains, 1.0);
    check(system.closed(7), "a line crossing closes automatically from train approach without a dispatcher route");
    check(system.warned(7), "line crossing reports warning while automatically closed");

    check(train.place(network, 1, 500.0, true, &error), "RTS line-crossing train moved clear of the approach: " + error);
    train.add_velocity(-10.0f);
    for (int i = 0; i < 8; ++i) system.update(trains, 1.0);
    check(!system.closed(7) && !system.warned(7),
          "line crossing releases after the 8-second approach-clear delay");

    check(train.place(network, 1, 1200.0, true, &error), "RTS train behind, moving back: " + error);
    train.add_velocity(-10.0f);
    system.update(trains, 1.0);
    check(system.closed(7), "backing towards it: closed from the rear's distance");
}


void test_recoil_does_not_reverse_heading(const formats::WagonDefinition& engine, simulation::TrackNetwork& network) {
    simulation::CrossingSystem system(network);
    system.add(crossing_object());
    simulation::Train train({{.definition = &engine}});
    const simulation::Train* trains[] = {&train};
    std::string error;
    check(train.place(network, 1, 1500.0, true, &error), "recoil test train placed beyond crossing: " + error);

    // Establish a confirmed direction away from the crossing, then allow a
    // short coupler recoil. It must not turn the train's heading around.
    train.add_velocity(10.0f);
    system.update(trains, 0.2);
    train.add_velocity(-20.0f);
    system.update(trains, 0.05);
    check(!system.warned(7) && !system.closed(7),
          "sub-metre recoil does not retrigger the crossing behind the train");

    // A sustained reverse movement beyond the configured confirmation
    // distance is a real direction change and must activate the approach.
    train.add_velocity(-10.0f);
    system.update(trains, 0.1);
    for (int i = 0; i < 10; ++i) system.update(trains, 0.1);
    check(system.warned(7), "confirmed reverse movement activates the crossing approach");
}

void test_route_reservation_closes_crossing(simulation::TrackNetwork& network) {
    simulation::CrossingSystem system(network);
    system.add(crossing_object());
    const simulation::Train* no_trains[] = {nullptr};
    const std::uint32_t reserved_items[] = {0};

    system.set_route_reserved_items(reserved_items);
    check(system.info(42) && system.info(42)->route_reserved,
          "a held route immediately marks its crossing as reserved");
    system.update(no_trains, 9.0, nullptr, nullptr);
    check(system.warned(7) && !system.closed(7),
          "a route reservation starts the crossing warning even with no train on the track");
    system.update(no_trains, 1.0, nullptr, nullptr);
    check(system.closed(7),
          "a crossing covered by a set route reaches the closed state after the warning");

    system.set_route_reserved_items({});
    system.update(no_trains, 0.1, nullptr, nullptr);
    check(!system.info(42)->route_reserved,
          "cancelling the route removes the crossing reservation on the next update");
}

void test_custom_controls(const formats::WagonDefinition& engine, simulation::TrackNetwork& network) {
    simulation::CrossingSystem system(network);
    system.add(crossing_object());
    const simulation::Train* no_trains[] = {nullptr};

    check(system.set_zg_enabled(42, true), "ZG can be enabled for a crossing");
    system.update(no_trains, 0.0, nullptr, nullptr);
    check(!system.closed(7), "enabling ZG alone does not close an empty crossing");

    check(system.manual_close(42), "manual close is accepted on an empty crossing");
    system.update(no_trains, 9.0, nullptr, nullptr);
    check(system.warned(7) && !system.closed(7), "manual close keeps the 10-second warning interval");
    system.update(no_trains, 1.0, nullptr, nullptr);
    check(system.closed(7), "manual close lowers the crossing after 10 seconds");
    check(system.manual_open(42), "manual open is accepted when no train is approaching");
    check(!system.warned(7) && !system.closed(7), "manual open releases the crossing");

    simulation::Train train({{.definition = &engine}});
    const simulation::Train* trains[] = {&train};
    std::string error;
    check(train.place(network, 1, 1000.0, true, &error), "emergency test train placed on crossing: " + error);
    system.update(trains, 0.0, nullptr, nullptr);
    check(system.emergency_open(42), "emergency open can be requested while the crossing is occupied");
    system.update(trains, 1.0, nullptr, nullptr);
    check(system.closed(7), "emergency mode never raises barriers under an occupying train");

    check(train.place(network, 1, 1500.0, true, &error), "emergency test train moved clear: " + error);
    train.add_velocity(10.0f);
    system.update(trains, 1.0, nullptr, nullptr);
    check(!system.closed(7) && !system.warned(7), "emergency mode releases the road after the train clears");
    check(system.reset_emergency_mode(42), "emergency mode can be reset");
}

} // namespace

int main() {
    const auto network = crossing_track();
    check(network != nullptr, "crossing track builds");
    if (!network) return 1;
    const auto engine = formats::parse_wagon(engine_text);
    check(engine.ok(), "the test engine parses");
    if (!engine.ok()) return 1;

    test_crossing_station_flag_roundtrip();
    test_approach(engine, *network);
    test_rts(engine, *network);
    test_recoil_does_not_reverse_heading(engine, *network);
    test_route_reservation_closes_crossing(*network);
    test_custom_controls(engine, *network);

    if (failures == 0) std::cout << "crossings: all checks passed\n";
    return failures == 0 ? 0 : 1;
}
