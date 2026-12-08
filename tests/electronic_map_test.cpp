// openRTS's КЛУБ's electronic map (simulation/electronic_map) on Kuban's
// route database: its station tracks placed on the track; a train coming up
// to Албаши from Староминская with a track entered gets the map's target and
// distance, a number no station has and 99 "без ЭК"; driven through the
// station as the switches lie, a track entered that it does not take leaves
// the ЭК at the other track's signal and comes back near a station with it.
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <vector>
#include <iostream>
#include <set>
#include <string>

#include <openrts/core/installation.hpp>
#include <openrts/core/vfs.hpp>
#include <openrts/formats/route_database.hpp>
#include <openrts/formats/signal_config.hpp>
#include <openrts/simulation/electronic_map.hpp>
#include <openrts/simulation/milepost.hpp>
#include <openrts/simulation/track_traveller.hpp>

using namespace openrts;

namespace {

int failures = 0;

void check(const bool condition, const std::string& what) {
    if (!condition) {
        ++failures;
        std::cerr << "FAILED: " << what << '\n';
    }
}

simulation::TrackPoint at(const formats::RoutePosition& p) { return {.tile_x = p.tile_x, .tile_z = p.tile_z, .x = p.x, .y = p.y, .z = p.z}; }

const formats::RoutePoint* point(const formats::RouteDatabase& database, const std::string& station, const std::string& name) {
    for (const auto& p : database.points)
        if (p.station == station && p.name == name) return &p;
    return nullptr;
}

struct Drive {
    std::uint32_t number{};
    simulation::EkState state;
    bool matched_at_start = false;
    double on_at = -1.0;   // m driven when the ЭК came first (with a target)
    double off_at = -1.0;  // and when "без ЭК" came after it
    double back_at = -1.0; // and when the ЭК came back
    std::size_t targets{};
};

} // namespace

// A look at one case (not a check): OPENRTS_EK_PROBE="<route>|<station>|<track
// name>|<number>" drives from the middle of that station track both ways
// with the number entered and prints what the map gives.
int probe(const std::filesystem::path& root, std::string spec) {
    // "@<file>": the spec in a UTF-8 file (the environment's is the code page's).
    if (!spec.empty() && spec[0] == '@') {
        std::ifstream in(std::filesystem::path(spec.substr(1)), std::ios::binary);
        std::getline(in, spec);
        while (!spec.empty() && (spec.back() == '\r' || spec.back() == '\n')) spec.pop_back();
    }
    std::vector<std::string> part;
    for (std::size_t from = 0;;) {
        const auto bar = spec.find('|', from);
        part.push_back(spec.substr(from, bar == std::string::npos ? std::string::npos : bar - from));
        if (bar == std::string::npos) break;
        from = bar + 1;
    }
    if (part.size() < 4) return 2;
    core::Vfs vfs;
    core::mount_installation(vfs, root, core::load_installation_config(root));
    vfs.build_index();
    const auto route = core::VirtualPath::parse("ROUTES/" + part[0]);
    std::string error;
    auto network = route ? simulation::TrackNetwork::load(vfs, *route, &error) : nullptr;
    if (!network) return 2;
    const auto database = formats::load_route_database(vfs, *route);
    const auto config = formats::load_signal_config(vfs, *route);
    const auto probe_units = formats::rts_signal_units(network->database(), database);
    std::vector<simulation::MapSignal> signals;
    std::set<std::uint32_t> normal;
    const auto& db = network->database();
    for (std::uint32_t n = 0; n < network->node_count(); ++n) {
        const auto* node = network->node(n);
        if (!node || node->kind != formats::TrackNodeKind::vector) continue;
        for (const auto& entry : node->items) {
            const auto& item = db.items[entry.item];
            if (item.kind != formats::TrackItemKind::signal) continue;
            const auto* type = config.find_type(item.name);
            if (!type || type->function != formats::SignalFunction::normal) continue;
            if (entry.item < probe_units.size() && probe_units[entry.item] >= 0 && static_cast<std::size_t>(probe_units[entry.item]) < database.signal_units.size() && simulation::shunting_signal_name(database.signal_units[static_cast<std::size_t>(probe_units[entry.item])].name)) continue;
            signals.push_back({.object = entry.item, .node = n, .offset = entry.offset, .forward = item.signal_direction == 0});
            normal.insert(entry.item);
        }
    }
    const simulation::ElectronicMap map(*network, database, signals);
    const auto number = static_cast<std::uint32_t>(std::stoul(part[3]));
    const auto item_unit = formats::rts_signal_units(db, database);
    const auto label = [&](const std::uint32_t object) {
        const auto* track = map.track_of(object);
        std::string name;
        if (object < item_unit.size() && item_unit[object] >= 0 && static_cast<std::size_t>(item_unit[object]) < database.signal_units.size())
            name = " " + database.signal_units[static_cast<std::size_t>(item_unit[object])].name;
        return std::to_string(object) + name + (track ? " (" + track->station + " " + track->name + ")" : std::string());
    };
    if (part[2] == "?") {
        for (const auto& track : map.tracks())
            if (track.station.find(part[1]) != std::string::npos) std::cout << track.station << " | " << track.name << " | " << track.number << "\n";
        return 0;
    }
    // "routes": the station's routes laid (first paths), their ends, signals
    // and switches off the straight.
    if (part[2] == "routes") {
        for (const auto& r : map.routes()) {
            if (r.station != part[1] || r.alternative != 0) continue;
            std::cout << (r.reverse ? "  (reverse) " : "  ") << r.name << " | " << r.from << " -> " << r.to << " | parity " << r.parity
                      << (r.from_line ? " from-line" : "") << (r.to_line ? " to-line" : "") << (r.main_track ? " main" : "")
                      << (r.shunting ? " shunting" : "") << " | " << static_cast<int>(r.length) << " m |";
            for (const auto& s : r.signals) std::cout << ' ' << label(s.object) << '@' << static_cast<int>(s.distance);
            std::cout << " | turns";
            for (const auto& t : r.turns) std::cout << ' ' << static_cast<int>(t.distance);
            std::cout << '\n';
        }
        return 0;
    }
    for (const auto& track : map.tracks()) {
        if (track.station != part[1] || track.name != part[2] || track.spans.empty()) continue;
        const auto& span = track.spans[track.spans.size() / 2];
        for (const bool way : {true, false}) {
            std::cout << "== " << track.station << " " << track.name << (way ? " forward" : " back") << ", " << number << " entered\n";
            simulation::TrackTraveller t(*network, span.node, 0.5 * (span.from + span.to), way);
            simulation::EkState state;
            std::uint32_t last = ~0u;
            bool was = false;
            double moved = 0.0;
            double prev_turn = -1.0;
            float prev_speed = 0.0f;
            for (int step = 0; step < 2400; ++step) {
                const auto ahead = simulation::look_ahead(*network, t.node(), t.offset(), t.forward(), 5.0,
                                                          [](const formats::TrackItem& item) { return item.kind == formats::TrackItemKind::signal; });
                std::vector<std::uint32_t> passed;
                for (const auto& item : ahead.items) {
                    const bool facing = (db.items[item.item].signal_direction == 0) == item.facing_forward;
                    if (facing && normal.contains(item.item) && item.distance > 0.0) passed.push_back(item.item);
                }
                const auto target = map.update(state, *network, t.node(), t.offset(), t.forward(), number, passed);
                for (const auto p : passed) std::cout << "  passed " << label(p) << " at " << static_cast<int>(moved) << "\n";
                // The map's way's switches off the straight (the КЛУБ's 40 km/h): printed as passed.
                if (target.matched) {
                    const auto w = map.way(*network, t.node(), t.offset(), t.forward(), number);
                    const double first = w.turns.empty() ? -1.0 : w.turns.front().distance;
                    if (prev_turn >= 0.0 && prev_turn <= 5.0 && (first < 0.0 || first > prev_turn))
                        std::cout << "  switch off the straight at " << static_cast<int>(moved + prev_turn) << ", " << static_cast<int>(prev_speed * 3.6f + 0.5f)
                                  << " km/h" << std::endl;
                    prev_turn = first;
                    prev_speed = w.turns.empty() ? 0.0f : w.turns.front().speed;
                }
                // A fifth part "from-to": every step there.
                if (part.size() > 4) {
                    const auto dash = part[4].find('-');
                    const double from = std::stod(part[4].substr(0, dash)), to = std::stod(part[4].substr(dash + 1));
                    if (moved >= from && moved <= to)
                        std::cout << "    " << static_cast<int>(moved) << ": node " << t.node() << " at " << static_cast<int>(t.offset())
                                  << (t.forward() ? " fwd" : " back") << ", "
                                  << (target.has_target ? label(target.object) + " in " + std::to_string(static_cast<int>(target.distance)) : std::string("-"))
                                  << (target.matched ? "" : " без ЭК") << '\n';
                }
                if (target.matched != was || (target.has_target && target.object != last)) {
                    std::cout << "  at " << static_cast<int>(moved) << ": "
                              << (!target.matched ? std::string("без ЭК")
                                  : target.has_target ? "target " + label(target.object) + " in " + std::to_string(static_cast<int>(target.distance)) + " m"
                                                      : std::string("no target"))
                              << " (line " << map.line_number(t.node()) << ")\n";
                    was = target.matched;
                    last = target.has_target ? target.object : ~0u;
                }
                if (!t.move(5.0).ok()) break;
                moved += 5.0;
            }
        }
    }
    return 0;
}

int main(int argc, char* argv[]) {
    if (argc < 2) {
        std::cout << "electronic_map_test: no RTS folder given, skipped\n";
        return 0;
    }
    {
        std::string spec;
#ifdef _WIN32
        char* value = nullptr;
        std::size_t length = 0;
        if (_dupenv_s(&value, &length, "OPENRTS_EK_PROBE") == 0 && value) spec = value;
        std::free(value);
#else
        if (const char* value = std::getenv("OPENRTS_EK_PROBE")) spec = value;
#endif
        if (!spec.empty()) return probe(argv[1], spec);
    }
    const std::filesystem::path root = argv[1];
    core::Vfs vfs;
    core::mount_installation(vfs, root, core::load_installation_config(root));
    vfs.build_index();
    const auto route = core::VirtualPath::parse("ROUTES/Kuban_RTS");
    std::string error;
    auto network = route ? simulation::TrackNetwork::load(vfs, *route, &error) : nullptr;
    if (!network) {
        std::cout << "electronic_map_test: no Kuban_RTS (" << error << "), skipped\n";
        return 0;
    }
    const auto database = formats::load_route_database(vfs, *route);
    const auto config = formats::load_signal_config(vfs, *route);
    // The train signals from the TDB: a NORMAL type, the way it faces.
    std::vector<simulation::MapSignal> signals;
    std::set<std::uint32_t> normal;
    const auto& db = network->database();
    // The shunting signals (М36) left out, as the game's map_signals.
    const auto signal_units = formats::rts_signal_units(db, database);
    const auto shunting = [&](const std::uint32_t item) {
        return item < signal_units.size() && signal_units[item] >= 0 && static_cast<std::size_t>(signal_units[item]) < database.signal_units.size()
               && simulation::shunting_signal_name(database.signal_units[static_cast<std::size_t>(signal_units[item])].name);
    };
    for (std::uint32_t n = 0; n < network->node_count(); ++n) {
        const auto* node = network->node(n);
        if (!node || node->kind != formats::TrackNodeKind::vector) continue;
        for (const auto& entry : node->items) {
            const auto& item = db.items[entry.item];
            if (item.kind != formats::TrackItemKind::signal) continue;
            const auto* type = config.find_type(item.name);
            if (!type || type->function != formats::SignalFunction::normal || shunting(entry.item)) continue;
            signals.push_back({.object = entry.item, .node = n, .offset = entry.offset, .forward = item.signal_direction == 0});
            normal.insert(entry.item);
        }
    }
    const simulation::ElectronicMap map(*network, database, signals);
    std::size_t station_tracks = 0;
    for (const auto& p : database.points) station_tracks += p.type == 2 && simulation::ElectronicMap::track_number(p.name) ? 1 : 0;
    std::cout << "map: " << map.tracks().size() << " of " << station_tracks << " station tracks placed, " << signals.size()
              << " train signals\n";
    check(map.tracks().size() + 2 >= station_tracks, "the station tracks placed on the track");
    // A switch's speed by its shape (GLOBAL tsection.dat), + 3 km/h as the
    // routes' posts (2026-11-29): a 3° B point 43, 4.7° (482 m) 43, 5°
    // (655 m) 83, 3.0° (1239 m) 123, a slip 43 (no 25 by its name).
    {
        const auto& lib = network->sections();
        const auto kmh = [&](const std::uint32_t shape) {
            return static_cast<int>(simulation::switch_speed(lib.shape(shape), lib) * 3.6f + 0.5f);
        };
        check(kmh(38046) == 43 && kmh(21994) == 43 && kmh(70) == 83 && kmh(21500) == 123 && kmh(22022) == 43,
              "switch speeds by shape: " + std::to_string(kmh(38046)) + " " + std::to_string(kmh(21994)) + " " + std::to_string(kmh(70)) + " "
                  + std::to_string(kmh(21500)) + " " + std::to_string(kmh(22022)));
    }
    check(simulation::ElectronicMap::track_number("1БП") == 1 && simulation::ElectronicMap::track_number("21") == 21
              && simulation::ElectronicMap::track_number("Н Албаши") == 0 && simulation::ElectronicMap::track_number("99") == 0,
          "the track numbers of the names");

    // The station routes' table (MapRoute, 2026-12-04): every route laid;
    // Албаши's "Н => НМ1 => 3 путь" from the line to its track 3 through
    // the entry Н, the route signal НМI and the track's exit Н3 (past the
    // track's point), off the straight at one facing switch, 43 km/h.
    {
        check(map.table_routes() > 0 && map.routes().size() >= map.table_routes(),
              "the station routes laid: " + std::to_string(map.routes().size()) + " ways of " + std::to_string(map.table_routes()) + " routes");
        const auto table_units = formats::rts_signal_units(db, database);
        const auto signal_name = [&](const std::uint32_t object) -> std::string {
            if (object >= table_units.size() || table_units[object] < 0) return "?";
            return database.signal_units[static_cast<std::size_t>(table_units[object])].name;
        };
        const simulation::MapRoute* into3 = nullptr;
        for (const auto& r : map.routes())
            if (r.station == "Албаши" && r.name == "Н => НМ1 => 3 путь" && !r.reverse) into3 = &r;
        check(into3 != nullptr, "Албаши's route Н => НМ1 => 3 путь laid");
        if (into3) {
            // One name a signal: the test's signals are the TDB's heads
            // (НМI's three, Н3's two), the game's one a signal (map_signals).
            std::string names, last;
            for (const auto& s : into3->signals) {
                const auto name = signal_name(s.object);
                if (name != last) names += (names.empty() ? "" : " ") + name;
                last = name;
            }
            check(names == "Н НМI Н3", "its signals in order: " + names);
            check(into3->from_line && into3->to_track && map.tracks()[*into3->to_track].name == "3"
                      && map.tracks()[*into3->to_track].station == "Албаши",
                  "from the line to Албаши's track 3");
            check(into3->turns.size() == 1 && into3->turns[0].facing && std::abs(into3->turns[0].speed * 3.6f - 43.0f) < 0.5f,
                  "one facing switch off the straight, 43 km/h: " + std::to_string(into3->turns.size()));
            if (into3->to_track) {
                const auto into = map.routes_into(*into3->to_track);
                check(std::find(into.begin(), into.end(), into3) != into.end(), "among the routes into track 3");
                bool out = false;
                for (const auto* r : map.routes_out_of(*into3->to_track)) out = out || r->to_line;
                check(out, "a route out of track 3 onto the line");
            }
        }
    }

    // Albashi's entry from Староминская, the way into the station: the one
    // its track 1 is ahead on.
    const auto* entry = point(database, "Албаши", "Н Староминская-Тимашевская");
    check(entry != nullptr, "Албаши's entry in the database");
    if (!entry) return 1;
    const auto located = network->locate(at(entry->point1.position), 10.0, 2.0);
    check(located.has_value(), "the entry on the track");
    if (!located) return 1;
    bool inwards = true;
    {
        simulation::EkState probe;
        const auto one = map.update(probe, *network, located->node, located->offset, true, 1, {});
        simulation::EkState other;
        const auto two = map.update(other, *network, located->node, located->offset, false, 1, {});
        inwards = one.has_target && (!two.has_target || one.distance < two.distance);
    }
    // 2 km out on the line.
    simulation::TrackTraveller train(*network, located->node, located->offset, inwards);
    train.reverse();
    train.move(2000.0);
    train.reverse();

    // A number no station has, and 99: "без ЭК".
    {
        simulation::EkState state;
        check(!map.update(state, *network, train.node(), train.offset(), train.forward(), 77, {}).matched, "77: no station has it");
        simulation::EkState s99;
        check(!map.update(s99, *network, train.node(), train.offset(), train.forward(), 99, {}).matched, "99: без ЭК");
    }

    // Driven through Albashi as the switches lie (MainRoute), with each
    // station track's number entered.
    std::set<std::uint32_t> albashi, derevyankovka;
    for (const auto& t : map.tracks()) {
        if (t.station == "Албаши") albashi.insert(t.number);
        if (t.station == "Деревянковка") derevyankovka.insert(t.number);
    }
    check(albashi.size() >= 2, "Albashi's tracks on the map");
    for (const auto number : albashi) {
        simulation::TrackTraveller t = train;
        Drive drive{.number = number};
        std::uint32_t last_target = ~0u;
        double last_distance = 0.0;
        int stuck = 0;    // times the same target's distance stood
        int standing = 0; // steps running it has not fallen
        double moved = 0.0;
        bool was_matched = true;
        std::string log;
        for (int step = 0; step < 6000 && moved < 26000.0; ++step) {
            // The signals the front passes this step, as the switches lie.
            constexpr double stride = 5.0;
            const auto ahead = simulation::look_ahead(*network, t.node(), t.offset(), t.forward(), stride,
                                                      [](const formats::TrackItem& item) { return item.kind == formats::TrackItemKind::signal; });
            std::vector<std::uint32_t> passed;
            for (const auto& item : ahead.items) {
                const bool facing = (db.items[item.item].signal_direction == 0) == item.facing_forward;
                if (facing && normal.contains(item.item) && item.distance > 0.0) passed.push_back(item.item);
            }
            const auto target = map.update(drive.state, *network, t.node(), t.offset(), t.forward(), number, passed);
            // OPENRTS_EK_TRACE="<number>|<from>-<to>" (m driven): the table's
            // state each step there.
            if (static const std::string trace = [] {
                    const char* v = std::getenv("OPENRTS_EK_TRACE");
                    return std::string(v ? v : "");
                }();
                !trace.empty()) {
                const auto bar = trace.find('|'), dash = trace.find('-');
                if (std::stoul(trace.substr(0, bar)) == number && moved >= std::stod(trace.substr(bar + 1, dash - bar - 1))
                    && moved <= std::stod(trace.substr(dash + 1))) {
                    const auto& s = drive.state;
                    std::string chain;
                    for (const auto r : s.chain) chain += " [" + map.routes()[r].station + " " + map.routes()[r].name + "]";
                    std::cout << "    " << moved << ": table " << s.table << " along " << static_cast<int>(s.along) << chain
                              << (s.exit_until ? " until " + std::to_string(*s.exit_until) : std::string()) << " -> "
                              << (target.matched ? "ЭК" : "без ЭК") << (target.has_target ? " " + std::to_string(target.object) + " in "
                                                                                                    + std::to_string(static_cast<int>(target.distance))
                                                                                              : std::string())
                              << '\n';
                }
            }
            if (step == 0) drive.matched_at_start = target.matched && target.has_target;
            if (drive.on_at < 0.0 && target.matched && target.has_target) drive.on_at = moved;
            for (const auto p : passed) {
                const auto* track = map.track_of(p);
                log += "  passed " + std::to_string(p) + (track ? " (" + track->station + " " + track->name + ")" : std::string()) + " at "
                       + std::to_string(static_cast<int>(moved)) + "\n";
            }
            // Standing: 3 steps (15 m) running without a metre less.
            if (target.matched && target.has_target && target.object == last_target && target.distance > last_distance - 1.0) {
                if (++standing == 3 && stuck++ < 3)
                    log += "  stuck at " + std::to_string(static_cast<int>(target.distance)) + " m at " + std::to_string(static_cast<int>(moved)) + "\n";
            } else {
                standing = 0;
            }
            if (target.has_target) last_distance = target.distance;
            if (target.has_target && target.object != last_target) {
                ++drive.targets;
                const auto* track = map.track_of(target.object);
                log += "  target " + std::to_string(target.object) + (track ? " (" + track->station + " " + track->name + ")" : std::string())
                       + " in " + std::to_string(static_cast<int>(target.distance)) + " m" + (target.matched ? "" : " без ЭК") + "\n";
                last_target = target.object;
            }
            if (!target.matched && was_matched) {
                log += "  без ЭК from " + std::to_string(static_cast<int>(moved)) + " m\n";
                if (drive.off_at < 0.0 && drive.on_at >= 0.0) drive.off_at = moved;
            } else if (target.matched && !was_matched) {
                log += "  ЭК again from " + std::to_string(static_cast<int>(moved)) + " m\n";
                if (drive.back_at < 0.0 && drive.off_at >= 0.0) drive.back_at = moved;
            }
            was_matched = target.matched;
            if (!t.move(stride).ok()) break;
            moved += stride;
        }
        std::cout << "track " << number << ": " << stuck << " steps stuck\n" << log;
        const std::string name = "track " + std::to_string(number);
        // The distance counts down as the train runs, past a nearer signal
        // of the entered track too (the testers' 2026-11-21: it stood at 2 m).
        check(stuck == 0, name + ": the distance never stands while the train runs");
        // Track 1 (MainRoute) and 2 (its line track abreast) at once; a side
        // track only in front of the signal its turn lies beyond, Albashi's
        // entry here (2 km out the block signal at 570 m before it: the
        // testers' 2026-11-21).
        if (number <= 2) {
            check(drive.matched_at_start, name + ": the ЭК with a target on the line before the station");
        } else {
            check(!drive.matched_at_start && drive.on_at >= 500.0 && drive.on_at < 2000.0,
                  name + ": \"без ЭК\" up to the block signal, the ЭК in front of the entry");
        }
        check(drive.targets >= 2, name + ": the targets change along the way");
        if (number == 1) {
            // The main line: the train keeps to it, the ЭК all the way.
            check(drive.off_at < 0.0, name + ": the ЭК all the way (the train on track 1)");
        } else if (number == 2) {
            // The other main track: out of Albashi by track 1 the ЭК goes on
            // along the line's track 2 (the testers' 2026-11-21).
            check(drive.off_at < 0.0 || drive.off_at > 24000.0, name + ": the ЭК on along the line's track 2 out of Albashi by track 1");
        } else {
            // Another track: the train goes on along track 1. By the table
            // (testers 2026-12-05, rule 6: "ЧМ4 → Ч2") the ЭК goes to the
            // first signal past the track's own (its route signal ЧМ, abreast
            // at 4100 m): the exit Ч2 of park А (5500 m), "без ЭК" past it.
            check(drive.off_at > 5000.0 && drive.off_at < 6000.0, name + ": \"без ЭК\" past the exit after the track's route signal");
            // Back before Деревянковка's entry where it has the track, else not.
            if (derevyankovka.contains(number)) check(drive.back_at > 9000.0, name + ": back before Деревянковка, which has it");
            else check(drive.back_at < 0.0, name + ": not back (Деревянковка has none)");
        }
    }
    // Standing on Albashi's track 1 with another of its tracks entered (the
    // testers' case, 2026-11-20: the train at its platform, the switches set
    // for it): that track's signal, as the real КЛУБ-У's map by its
    // coordinate, not track 1's (nor the next station's track of the number).
    for (const auto& one : map.tracks()) {
        if (one.station != "Албаши" || one.name != "1" || one.spans.empty()) continue;
        const auto& span = one.spans[one.spans.size() / 2];
        const double middle = 0.5 * (span.from + span.to);
        for (const auto number : albashi) {
            if (number == 1) continue;
            int targets = 0;
            for (const bool way : {true, false}) {
                simulation::EkState state;
                const auto target = map.update(state, *network, span.node, middle, way, number, {});
                const auto* track = target.has_target ? map.track_of(target.object) : nullptr;
                std::cout << "on Албаши 1, track " << number << (way ? " forward: " : " back: ")
                          << (!target.matched ? std::string("без ЭК")
                              : track ? track->station + " " + track->name + " in " + std::to_string(static_cast<int>(target.distance)) + " m"
                                      : std::string("signal ") + std::to_string(target.object))
                          << "\n";
                if (!target.has_target) continue;
                ++targets;
                check(target.matched && track && track->station == "Албаши" && track->number == number,
                      "on Албаши 1, track " + std::to_string(number) + ": its signal");
            }
            check(targets > 0, "on Албаши 1, track " + std::to_string(number) + ": a target");
        }
        break;
    }
    // On the line (the testers' 2026-11-21): 2 km out before Albashi the
    // train's line track has its station track's number; the other line
    // track's number entered gives that track's next train signal abreast
    // (its back to the train), and on along it as the train runs: driven
    // 4 km away from Albashi, each target on that track ahead of the front.
    {
        std::unordered_map<std::uint32_t, simulation::MapSignal> placed;
        for (const auto& s : signals) placed[s.object] = s;
        const auto own = map.line_number(train.node());
        std::cout << "on the line 2 km out: line track " << own << "\n";
        check(own != 0, "the line before Albashi has its track's number");
        simulation::TrackTraveller t = train;
        t.reverse();
        const std::uint32_t other = own == 1 ? 2 : 1;
        simulation::EkState state;
        std::uint32_t last_target = ~0u;
        double last_distance = 0.0;
        int targets = 0, on_other = 0, backs = 0, nearer = 0, steps = 0, matched = 0;
        for (double moved = 0.0; moved < 4000.0; moved += 10.0) {
            const auto target = map.update(state, *network, t.node(), t.offset(), t.forward(), other, {});
            ++steps;
            if (target.matched && target.has_target) {
                ++matched;
                if (target.object != last_target) {
                    ++targets;
                    const auto it = placed.find(target.object);
                    const bool its = it != placed.end() && map.line_number(it->second.node) == other;
                    on_other += its ? 1 : 0;
                    std::cout << "  target " << target.object << (its ? " on line " + std::to_string(other) : std::string(" elsewhere"))
                              << " in " << static_cast<int>(target.distance) << " m at +" << static_cast<int>(moved) << "\n";
                    // Its back to the train: it faces the other way along its node
                    // than the train runs abreast of it.
                    if (it != placed.end()) {
                        const auto a = network->point(t.node(), t.offset());
                        const auto b = network->point(it->second.node, it->second.offset);
                        if (a && b) {
                            const double train_heading = a->heading + (t.forward() ? 0.0 : 3.14159265358979323846);
                            const double faces = b->heading + (it->second.forward ? 0.0 : 3.14159265358979323846);
                            const bool back = std::cos(faces - train_heading) < 0.0;
                            backs += back ? 1 : 0;
                            std::cout << "    " << (back ? "its back to the train" : "facing the train") << ", " << db.items[target.object].name
                                      << " on node " << it->second.node << "\n";
                        }
                    }
                } else if (target.distance < last_distance) {
                    ++nearer;
                }
                last_target = target.object;
                last_distance = target.distance;
            }
            if (!t.move(10.0).ok()) break;
        }
        std::cout << "line " << other << " entered on line " << own << ": " << matched << " of " << steps << " steps matched, " << targets
                  << " targets, " << on_other << " on line " << other << ", " << backs << " with their backs\n";
        check(matched == steps, "the other line track entered: the ЭК all the way");
        check(targets >= 2 && on_other == targets, "its targets are the other line track's signals, one after another");
        check(backs == targets, "their backs to the train (the other way's block signals)");
        check(nearer > steps / 2, "each counts down as the train runs");
    }
    // The coordinate (Engine::CurrentMilepost, simulation/milepost.hpp):
    // driven 3 km on from 2 km out before Albashi, every 500 m it moves by
    // about 0.5 km (the kilometre posts' numbers, one way or the other).
    {
        simulation::TrackTraveller t = train;
        simulation::MilepostState state;
        float last = -1.0f;
        int steps = 0, moved_right = 0;
        for (int k = 0; k <= 6; ++k) {
            simulation::update_milepost(state, *network, t.node(), t.offset(), t.forward());
            const float km = simulation::car_milepost(state, 0.0);
            std::cout << "coordinate at +" << k * 500 << " m: " << km << (state.decreasing ? " (falling)" : "") << "\n";
            if (last >= 0.0f && km >= 0.0f) {
                ++steps;
                if (std::abs(std::abs(km - last) - 0.5f) < 0.1f) ++moved_right; // the posts are not 1000 m apart everywhere
            }
            last = km;
            if (!t.move(500.0).ok()) break;
        }
        check(steps >= 4 && moved_right == steps, "the coordinate moves 0.5 km in 500 m");
    }
    // Краснодар-1 by the stations' routes' table (testers 2026-12-05): each
    // run with its routes' switches thrown their way, the train driven as
    // they lie, the events (the ЭК on or off, a new target) printed.
    {
        const auto units = formats::rts_signal_units(db, database);
        const auto name_of = [&](const std::uint32_t object) -> std::string {
            if (object >= units.size() || units[object] < 0) return std::to_string(object);
            return database.signal_units[static_cast<std::size_t>(units[object])].name;
        };
        const auto route_named = [&](const std::string& name) -> const simulation::MapRoute* {
            for (const auto& r : map.routes())
                if (r.station == "Краснодар-1" && r.name == name && !r.reverse && r.alternative == 0) return &r;
            return nullptr;
        };
        struct Event {
            double at{};
            bool matched = false;
            std::string target;
        };
        struct Run {
            std::vector<Event> events;
            std::vector<double> turns; // where the way's switches off the straight are (m driven), at `turns_at`
        };
        // From `before` m short of the first route's start through `names`
        // with `number` entered (`then` once signal `switch_past` is passed).
        const auto run = [&](const std::string& title, const std::vector<std::string>& names, const double before, const std::uint32_t number,
                             const std::string& switch_past, const std::uint32_t then, const double turns_at) {
            Run out;
            std::vector<const simulation::MapRoute*> routes;
            for (const auto& n : names) {
                const auto* r = route_named(n);
                check(r != nullptr, "Краснодар-1's route " + n);
                if (!r) return out;
                routes.push_back(r);
            }
            for (const auto* r : routes)
                for (const auto& j : r->leg.junctions) network->throw_junction(j.junction, j.branch);
            const auto start = routes.front()->leg.at(0.0);
            if (!start) return out;
            simulation::TrackTraveller t(*network, start->node, start->offset, start->forward);
            t.reverse();
            t.move(before);
            t.reverse();
            std::cout << "Краснодар-1, " << title << ":\n";
            simulation::EkState state;
            std::uint32_t entered = number;
            bool switch_now = false;
            std::string last = "?";
            bool was = false;
            double moved = 0.0;
            for (int step = 0; step < 2000; ++step) {
                if (switch_now) {
                    entered = then;
                    switch_now = false;
                    std::cout << "  at " << moved << ": " << then << " entered\n";
                }
                const auto ahead = simulation::look_ahead(*network, t.node(), t.offset(), t.forward(), 5.0,
                                                          [](const formats::TrackItem& item) { return item.kind == formats::TrackItemKind::signal; });
                std::vector<std::uint32_t> passed;
                for (const auto& item : ahead.items) {
                    const bool facing = (db.items[item.item].signal_direction == 0) == item.facing_forward;
                    if (facing && normal.contains(item.item) && item.distance > 0.0) passed.push_back(item.item);
                }
                const auto target = map.update(state, *network, t.node(), t.offset(), t.forward(), entered, passed);
                const std::string name = target.has_target ? name_of(target.object) : "-";
                if (step == 0 || target.matched != was || name != last) {
                    out.events.push_back({moved, target.matched, name});
                    std::cout << "  at " << moved << ": " << (target.matched ? "ЭК, " + name : std::string("без ЭК"));
                    if (target.has_target) std::cout << " in " << static_cast<int>(target.distance) << " m";
                    std::cout << '\n';
                }
                if (out.turns.empty() && moved >= turns_at && target.matched) {
                    const auto way = map.way(state, *network, t.node(), t.offset(), t.forward(), entered);
                    for (const auto& turn : way.turns) out.turns.push_back(moved + turn.distance);
                    std::cout << "  the way's switches off the straight at";
                    for (const auto d : out.turns) std::cout << ' ' << static_cast<int>(d);
                    std::cout << '\n';
                }
                for (const auto p : passed)
                    if (!switch_past.empty() && name_of(p) == switch_past && entered != then) switch_now = true;
                was = target.matched;
                last = name;
                if (!t.move(5.0).ok() || moved > before + 6000.0) break;
                moved += 5.0;
            }
            return out;
        };
        const auto first_on = [](const Run& r) -> const Event* {
            for (const auto& e : r.events)
                if (e.matched && e.target != "-") return &e;
            return nullptr;
        };
        const auto off_after = [](const Run& r, const double from) -> const Event* {
            for (const auto& e : r.events)
                if (!e.matched && e.at > from) return &e;
            return nullptr;
        };
        const auto targets = [](const Run& r) {
            std::string out;
            for (const auto& e : r.events)
                if (e.matched && e.target != "-" && (out.empty() || out.substr(out.rfind(' ') + 1) != e.target)) out += " " + e.target;
            return out;
        };
        if (route_named("Ч => ЧМ2 => 12 путь")) {
            // Even from the line, 12 entered: its route from the line (rule
            // 11a); "без ЭК" up to the entry Ч (the signal before S = ЧМII, the
            // route signal it leads onto 12 from: rule 6), the ЭК to ЧМII and
            // ЧМ12, "без ЭК" past the signal after ЧМ12; the limits at its
            // switches off the straight (1952 m on: 1500 + 1952).
            const auto r = run("even from the line, 12 entered", {"Ч => ЧМ2 => 12 путь"}, 1500.0, 12, {}, 0, 1600.0);
            const auto* on = first_on(r);
            check(!r.events.empty() && !r.events.front().matched, "Краснодар-1, 12 from the line: без ЭК before the entry");
            check(on && on->at > 1500.0 && on->at < 1540.0 && on->target == "ЧМII", "Краснодар-1, 12: the ЭК past the entry Ч, to ЧМII");
            check(targets(r).find(" ЧМII ЧМ12") == 0, "Краснодар-1, 12: ЧМII, then ЧМ12:" + targets(r));
            const auto* off = off_after(r, on ? on->at : 0.0);
            check(off && off->at > 1500.0 + 4050.0, "Краснодар-1, 12: без ЭК only past ЧМ12");
            check(!r.turns.empty() && std::abs(r.turns.front() - (1500.0 + 1952.0)) < 15.0,
                  "Краснодар-1, 12: the first switch off the straight of its route " + std::to_string(r.turns.empty() ? -1.0 : r.turns.front()));
        }
        if (route_named("НМ7 => Н1")) {
            // Odd from its own track 7, 7 entered (rule 13): by default onto
            // 1, the ЭК to НМ7, then НI (the first signal past its own),
            // "без ЭК" past НI.
            const auto r = run("odd from 7, 7 entered", {"НМ7 => Н1", "Н1 => Н Краснодар-2"}, 200.0, 7, {}, 0, 1e9);
            check(!r.events.empty() && r.events.front().matched && r.events.front().target == "НМ7", "Краснодар-1, on 7: the ЭК to НМ7");
            check(targets(r).find(" НМ7 НI") == 0, "Краснодар-1, on 7: НМ7, then НI:" + targets(r));
            const auto* off = off_after(r, 0.0);
            check(off && off->at > 200.0 + 2400.0 && off->at < 200.0 + 2500.0, "Краснодар-1, on 7: без ЭК past НI");
        }
        if (route_named("ЧМ1 => 12 путь")) {
            // Even with 1 entered, 12 entered past ЧМI (rule 14): planned
            // again from track 1, the route it started on: ЧМ1 => 12, the ЭК
            // to ЧМ12 at once.
            const auto r = run("even with 1, 12 entered past ЧМI", {"Ч => ЧМ1", "ЧМ1 => 12 путь"}, 1500.0, 1, "ЧМI", 12, 1e9);
            const Event* after = nullptr;
            for (const auto& e : r.events)
                if (e.at >= 1500.0 + 1650.0 && !after) after = &e;
            check(after && after->matched && after->target == "ЧМ12", "Краснодар-1, 12 entered past ЧМI: the ЭК to ЧМ12 at once");
        }
    }
    // Pavlovsk_RTS, Краснодарская 1 (node 2848) past its exit Н1: the way to
    // Данилово's 1 straight on as the switches lie, not over the crossover
    // onto the other main track a metre shorter (testers 2026-11-29: 40
    // km/h at once past Н1). The way from 6А (2917) to 1 still turns.
    if (const auto pavlovsk = core::VirtualPath::parse("ROUTES/Pavlovsk_RTS")) {
        auto net = simulation::TrackNetwork::load(vfs, *pavlovsk, &error);
        if (net && net->node(2848) && net->node(2917)) {
            const auto db_p = formats::load_route_database(vfs, *pavlovsk);
            const simulation::ElectronicMap map_p(*net, db_p, {});
            const auto out = map_p.way(*net, 2848, 75.0, false, 1);
            const double first = out.turns.empty() ? -1.0 : out.turns.front().distance;
            std::cout << "Краснодарская 1 past Н1: way " << out.parts.size() << " parts, first turn at " << first << " m\n";
            check(!out.parts.empty() && (first < 0.0 || first > 5000.0), "past Н1 the ЭК's way runs straight on (Pavlovsk_RTS)");
            const auto side = map_p.way(*net, 2917, 280.0, false, 1);
            check(!side.turns.empty() && side.turns.front().distance < 300.0, "from 6А onto 1 the way turns at its switch (Pavlovsk_RTS)");
        } else {
            std::cout << "electronic_map_test: no Pavlovsk_RTS, its check skipped\n";
        }
    }
    if (failures == 0) std::cout << "electronic_map_test: ok\n";
    return failures == 0 ? 0 : 1;
}
