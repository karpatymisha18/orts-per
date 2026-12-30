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
#include <iterator>
#include <optional>
#include <map>
#include <set>
#include <string>
#include <tuple>

#include <openrts/core/installation.hpp>
#include <openrts/core/vfs.hpp>
#include <openrts/formats/route_database.hpp>
#include <openrts/formats/route_world.hpp>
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

// A route's ЭК map as the game's: the train signals of the TDB (a NORMAL
// type, the shunting ones left out) and the route database's table.
struct EkMap {
    simulation::TrackNetwork* net = nullptr;
    formats::RouteDatabase database;
    std::vector<std::int32_t> units;
    std::set<std::uint32_t> normal;
    std::map<std::uint32_t, simulation::MapSignal> where; // the map's signals by item
    simulation::ElectronicMap map;

    EkMap(const core::Vfs& vfs, const core::VirtualPath& route, simulation::TrackNetwork& network)
        : net(&network), database(formats::load_route_database(vfs, route)), units(simulation::signal_units_by_item(network, database)) {
        const auto config = formats::load_signal_config(vfs, route);
        const auto& db = network.database();
        // OPENRTS_EK_OBJECTS=1: one map signal a world signal object, its
        // first train head's, as the game's map_signals (a back-to-back
        // pair on one mast: the second head none of the map's).
        std::set<std::uint32_t> later_heads;
        if (std::getenv("OPENRTS_EK_OBJECTS")) {
            if (const auto world = route.resolve("WORLD")) {
                for (const auto& entry : vfs.list(*world)) {
                    const auto file = std::string(entry.path.filename());
                    if (file.size() < 2 || core::fold_case(file.substr(file.size() - 2)) != ".w") continue;
                    const auto tile = formats::load_world_tile(vfs, entry.path);
                    for (const auto& object : tile.objects) {
                        if (object.kind != formats::WorldObjectKind::signal) continue;
                        bool first = true;
                        for (const auto& unit : object.signal_units) {
                            if (unit.track_item >= db.items.size()) continue;
                            const auto* type = config.find_type(db.items[unit.track_item].name);
                            if (!type || type->function != formats::SignalFunction::normal || simulation::shunting_signal_name(name(unit.track_item))) continue;
                            if (!first) later_heads.insert(unit.track_item);
                            first = false;
                        }
                    }
                }
            }
        }
        std::vector<simulation::MapSignal> signals;
        for (std::uint32_t n = 0; n < network.node_count(); ++n) {
            const auto* node = network.node(n);
            if (!node || node->kind != formats::TrackNodeKind::vector) continue;
            for (const auto& placed : node->items) {
                const auto& item = db.items[placed.item];
                if (item.kind != formats::TrackItemKind::signal) continue;
                const auto* type = config.find_type(item.name);
                if (!type || type->function != formats::SignalFunction::normal || simulation::shunting_signal_name(name(placed.item))) continue;
                if (later_heads.contains(placed.item)) continue;
                signals.push_back({.object = placed.item, .node = n, .offset = placed.offset, .forward = item.signal_direction == 0,
                                   .name = name(placed.item)});
                where[placed.item] = signals.back();
                normal.insert(placed.item);
            }
        }
        map = simulation::ElectronicMap(network, database, std::move(signals));
    }

    [[nodiscard]] std::string name(const std::uint32_t item) const {
        if (item >= units.size() || units[item] < 0 || static_cast<std::size_t>(units[item]) >= database.signal_units.size()) return {};
        return database.signal_units[static_cast<std::size_t>(units[item])].name;
    }

    [[nodiscard]] const simulation::MapRoute* route(const std::string& station, const std::string& name_of) const {
        for (const auto& r : map.routes())
            if (r.station == station && r.name == name_of && !r.reverse && r.alternative == 0) return &r;
        return nullptr;
    }
};

// What the ЭК shows from m (from the place driven to) on: a target or "без ЭК".
using EkEvents = std::vector<std::pair<double, std::string>>;

// The ЭК driven up to `at` from `lead` m before it (back the way a train
// comes there: the switches it trails thrown for it), then `past` m on,
// `first` entered, `then` from `switch_at` m before `at`; the events
// printed and returned (their m from `at`, < 0 before it). `turns`: the
// switch limits on the ЭК's way (ElectronicMap::way), summed over the steps.
EkEvents drive_ek(EkMap& ek, const simulation::TrackLocation& at, const double lead, const double past, const std::uint32_t first,
                  const std::uint32_t then, const double switch_at, const std::string& title, std::size_t* turns = nullptr,
                  const double step = 5.0, const std::uint32_t again = 0, const double again_at = 0.0) {
    EkEvents events;
    auto& net = *ek.net;
    simulation::TrackTraveller t(net, at.node, at.offset, at.forward);
    t.reverse();
    const auto back = t.move(lead);
    for (const auto& j : back.junctions)
        if (!j.facing) net.throw_junction(j.junction, j.branch);
    t.reverse();
    const auto& db = net.database();
    simulation::EkState state;
    std::string last = "?";
    std::string signals_passed;
    std::vector<std::string> shown; // each event as printed: an unnamed signal by its item, the metres to it then
    // Steps other than 5 m: the signals passed as the game gives them,
    // within 1.5 steps ahead (one signal two steps running).
    const bool game_steps = step != 5.0;
    const double window = game_steps ? 1.5 * step : 5.0;
    for (double moved = 0.0; moved < back.moved + past; moved += step) {
        const double here = moved - back.moved;
        // `again` (not 0) entered from `again_at` m past `at` on.
        const std::uint32_t entered = here < -switch_at ? first : again != 0 && here >= again_at ? again : then;
        const auto ahead = simulation::look_ahead(net, t.node(), t.offset(), t.forward(), window,
                                                  [](const formats::TrackItem& item) { return item.kind == formats::TrackItemKind::signal; });
        std::vector<std::uint32_t> passed;
        for (const auto& item : ahead.items) {
            const bool facing = (db.items[item.item].signal_direction == 0) == item.facing_forward;
            if (facing && ek.normal.contains(item.item) && (game_steps ? item.distance >= 0.0 : item.distance > 0.0)) passed.push_back(item.item);
        }
        for (const auto p : passed) signals_passed += " " + std::to_string(static_cast<int>(here)) + " " + ek.name(p) + ";";
        const auto target = ek.map.update(state, net, t.node(), t.offset(), t.forward(), entered, passed);
        if (turns) *turns += ek.map.way(state, net, t.node(), t.offset(), t.forward(), entered).turns.size();
        const std::string name = !target.matched ? std::string("без ЭК") : target.has_target ? ek.name(target.object) : std::string("-");
        if (name != last) {
            events.emplace_back(here, name);
            // Its back to the train: it faces trains running the other way.
            std::string back;
            if (const auto it = target.has_target ? ek.where.find(target.object) : ek.where.end(); it != ek.where.end()) {
                const auto a = net.point(t.node(), t.offset());
                const auto b = net.point(it->second.node, it->second.offset);
                constexpr double pi = 3.14159265358979323846;
                if (a && b && std::cos((b->heading + (it->second.forward ? 0.0 : pi)) - (a->heading + (t.forward() ? 0.0 : pi))) < 0.0)
                    back = ", back";
            }
            shown.push_back((name.empty() ? "#" + std::to_string(target.object) : name)
                            + (target.has_target ? " (" + std::to_string(static_cast<int>(target.distance)) + " m" + back + ")" : std::string()));
        }
        last = name;
        if (!t.move(step).ok()) break;
    }
    std::cout << title << ", " << first << " entered, " << then << " " << switch_at << " m before:";
    for (std::size_t i = 0; i < events.size(); ++i) std::cout << ' ' << static_cast<int>(events[i].first) << ' ' << shown[i] << ';';
    std::cout << std::endl << "  signals passed:" << signals_passed << std::endl;
    return events;
}

// What the ЭК shows `m` metres from the place driven to.
std::string shown_at(const EkEvents& events, const double m) {
    std::string shown = "?";
    for (const auto& [at_m, what] : events)
        if (at_m <= m) shown = what;
    return shown;
}

// The ЭК a train standing at `at` gets with `number` entered, the КЛУБ just started.
std::string standing(EkMap& ek, const simulation::TrackLocation& at, const std::uint32_t number) {
    simulation::EkState state;
    const auto target = ek.map.update(state, *ek.net, at.node, at.offset, at.forward, number, {});
    return !target.matched ? std::string("без ЭК") : target.has_target ? ek.name(target.object) : std::string("-");
}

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
    const auto probe_units = simulation::signal_units_by_item(*network, database);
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
    // "units": the route database's signal units within 10 m of each TDB
    // signal item listed after the number (route|station|units|0|item...).
    if (part[2] == "units") {
        // "=<text>": the units whose name holds it, with their TDB items.
        if (part.size() > 4 && part[4].starts_with("=")) {
            const auto text = part[4].substr(1);
            for (std::size_t u = 0; u < database.signal_units.size(); ++u) {
                if (database.signal_units[u].name.find(text) == std::string::npos) continue;
                std::cout << "unit " << u << " '" << database.signal_units[u].name << "':";
                bool any = false;
                for (std::size_t j = 0; j < probe_units.size(); ++j)
                    if (probe_units[j] == static_cast<std::int32_t>(u)) {
                        std::cout << " " << j << " " << db.items[j].name << (normal.contains(static_cast<std::uint32_t>(j)) ? "(normal)" : "");
                        any = true;
                    }
                if (!any) {
                    // The nearest signal items, and their own unit.
                    const auto& unit = database.signal_units[u];
                    std::vector<std::pair<double, std::size_t>> near;
                    for (std::size_t j = 0; j < db.items.size(); ++j) {
                        const auto& item = db.items[j];
                        if (item.kind != formats::TrackItemKind::signal || !item.has_position) continue;
                        const double dx = (item.tile_x - unit.position.tile_x) * 2048.0 + item.x - unit.position.x;
                        const double dz = (item.tile_z - unit.position.tile_z) * 2048.0 + item.z - unit.position.z;
                        const double d = std::sqrt(dx * dx + dz * dz + (item.y - unit.position.y) * (item.y - unit.position.y));
                        if (d < 60.0) near.emplace_back(d, j);
                    }
                    std::sort(near.begin(), near.end());
                    for (std::size_t m = 0; m < near.size() && m < 3; ++m) {
                        const auto j = near[m].second;
                        const auto own = probe_units[j];
                        std::cout << " [" << j << " " << db.items[j].name << (normal.contains(static_cast<std::uint32_t>(j)) ? "(normal)" : "") << " at "
                                  << static_cast<int>(near[m].first * 100.0) / 100.0 << " m, its unit "
                                  << (own >= 0 ? "'" + database.signal_units[static_cast<std::size_t>(own)].name + "'" : std::string("none")) << "]";
                    }
                }
                std::cout << "\n";
            }
            return 0;
        }
        for (std::size_t k = 4; k < part.size(); ++k) {
            const auto n = static_cast<std::uint32_t>(std::stoul(part[k]));
            if (n >= db.items.size()) continue;
            const auto& item = db.items[n];
            std::cout << "item " << n << " " << item.name << " matched unit " << (n < probe_units.size() ? probe_units[n] : -1) << ":\n";
            for (std::size_t u = 0; u < database.signal_units.size(); ++u) {
                const auto& unit = database.signal_units[u];
                const double dx = (item.tile_x - unit.position.tile_x) * 2048.0 + item.x - unit.position.x;
                const double dz = (item.tile_z - unit.position.tile_z) * 2048.0 + item.z - unit.position.z;
                const double d = std::sqrt(dx * dx + dz * dz + (item.y - unit.position.y) * (item.y - unit.position.y));
                if (d > 10.0) continue;
                std::cout << "  unit " << u << " '" << unit.name << "' at " << d << " m; items there:";
                for (std::size_t j = 0; j < db.items.size(); ++j) {
                    const auto& other = db.items[j];
                    if (other.kind != formats::TrackItemKind::signal || !other.has_position || other.tile_x != unit.position.tile_x
                        || other.tile_z != unit.position.tile_z)
                        continue;
                    if (std::abs(other.x - unit.position.x) <= 0.2 && std::abs(other.y - unit.position.y) <= 0.2 && std::abs(other.z - unit.position.z) <= 0.2)
                        std::cout << " " << j << (normal.contains(static_cast<std::uint32_t>(j)) ? "(normal)" : "");
                }
                std::cout << "\n";
            }
        }
        return 0;
    }
    const simulation::ElectronicMap map(*network, database, signals);
    const auto number = static_cast<std::uint32_t>(std::stoul(part[3]));
    const auto item_unit = simulation::signal_units_by_item(*network, database);
    const auto label = [&](const std::uint32_t object) {
        const auto* track = map.track_of(object);
        std::string name;
        if (object < item_unit.size() && item_unit[object] >= 0 && static_cast<std::size_t>(item_unit[object]) < database.signal_units.size())
            name = " " + database.signal_units[static_cast<std::size_t>(item_unit[object])].name;
        return std::to_string(object) + name + (track ? " (" + track->station + " " + track->name + ")" : std::string());
    };
    // "conflicts": the line nodes two stations' tracks led different numbers
    // onto, with the station routes whose way runs over each.
    if (part[2] == "conflicts") {
        for (const auto& c : map.line_conflicts()) {
            std::cout << "node " << c.node << " (" << static_cast<int>(network->node(c.node) ? network->node(c.node)->length : 0.0) << " m): "
                      << c.number << " from " << c.station << ", " << c.other << " from " << c.other_station << "\n";
            std::set<std::string> on;
            for (const auto& r : map.routes())
                for (const auto& span : r.leg.spans)
                    if (span.node == c.node) on.insert(r.station + ": " + r.name);
            for (const auto& name : on) std::cout << "    " << name << "\n";
        }
        return 0;
    }
    if (part[2] == "?") {
        for (const auto& track : map.tracks())
            if (track.station.find(part[1]) != std::string::npos) std::cout << track.station << " | " << track.name << " | " << track.number << "\n";
        return 0;
    }
    // "heads": the world's signal objects with a head of that name (the
    // station field), their heads in order (the КЛУБ and the ALSN name an
    // object by its first head's TDB item), each item's database name.
    if (part[2] == "heads") {
        const auto world = route->resolve("WORLD");
        if (!world) return 2;
        for (const auto& entry : vfs.list(*world)) {
            const auto name = std::string(entry.path.filename());
            if (name.size() < 2 || core::fold_case(name.substr(name.size() - 2)) != ".w") continue;
            const auto tile = formats::load_world_tile(vfs, entry.path);
            for (const auto& object : tile.objects) {
                if (object.kind != formats::WorldObjectKind::signal) continue;
                bool named = false;
                for (const auto& unit : object.signal_units)
                    if (unit.track_item < item_unit.size() && (label(unit.track_item) + " ").find(" " + part[1] + " ") != std::string::npos) named = true;
                if (!named) continue;
                std::cout << name << " uid " << object.uid << ":";
                for (const auto& unit : object.signal_units) {
                    std::cout << " [" << unit.sub_object << "] " << label(unit.track_item);
                    if (unit.track_item < db.items.size()) std::cout << " {" << db.items[unit.track_item].name << "}";
                }
                std::cout << "\n";
            }
        }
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
            // The speed posts on its way (limits, km/h; either way they face).
            std::cout << " | posts";
            for (const auto& span : r.leg.spans) {
                const auto* n = network->node(span.node);
                if (!n) continue;
                const double lo = (std::min)(span.from, span.to), hi = (std::max)(span.from, span.to);
                for (const auto& placed : n->items) {
                    const auto& item = db.items[placed.item];
                    if (item.kind != formats::TrackItemKind::speed_post || placed.offset < lo || placed.offset > hi) continue;
                    const auto post = formats::speed_post(item);
                    if (!post || !post->limit) continue;
                    std::cout << ' ' << (post->resume ? std::string("end") : std::to_string(static_cast<int>(post->speed * 3.6f + 0.5f))) << '@'
                              << static_cast<int>(span.start + std::abs(placed.offset - span.from));
                }
            }
            std::cout << '\n';
        }
        return 0;
    }
    // "through|<number>|<route>|<route>...": a train driven straight through
    // along the station's routes named (their switches thrown), from 12 km
    // before the first one's start (the ЭК's state from the way there, the
    // КЛУБ not started on the line) to 2500 m past the last one's end, the
    // number entered: what the ЭК shows from 3 km before (its back to the
    // train marked, the line track of its place), the switch limits on its
    // way passed, the line track under the train.
    if (part[2] == "through" && part.size() > 4) {
        EkMap ek(vfs, *route, *network);
        std::vector<const simulation::MapRoute*> legs;
        double length = 0.0;
        for (std::size_t k = 4; k < part.size(); ++k) {
            const auto* r = ek.route(part[1], part[k]);
            if (!r) {
                std::cout << "no route " << part[k] << "\n";
                return 2;
            }
            legs.push_back(r);
            length += r->length;
        }
        for (const auto* r : legs)
            for (const auto& j : r->leg.junctions) network->throw_junction(j.junction, j.branch);
        const auto start = legs.front()->leg.at(0.0);
        if (!start) return 2;
        simulation::TrackTraveller t(*network, start->node, start->offset, start->forward);
        t.reverse();
        const auto back = t.move(12000.0);
        for (const auto& j : back.junctions)
            if (!j.facing) network->throw_junction(j.junction, j.branch);
        t.reverse();
        const auto print = [&](const int here) { return here >= -3000; };
        std::cout << "== " << part[1] << ", through";
        for (std::size_t k = 4; k < part.size(); ++k) std::cout << (k > 4 ? " + " : " ") << part[k];
        std::cout << ", " << number << " entered (m from the first route's start)\n";
        simulation::EkState state;
        std::string last = "?";
        std::uint32_t line = ~0u;
        double prev_turn = -1.0;
        float prev_speed = 0.0f;
        // OPENRTS_EK_STEP=<m>: smaller steps, the signals passed as the game
        // gives them (within 1.5 steps ahead: one signal two steps running).
        double step = 5.0;
        double window = 5.0;
        if (const char* value = std::getenv("OPENRTS_EK_STEP"); value && std::atof(value) > 0.0) {
            step = std::atof(value);
            window = 1.5 * step;
        }
        // OPENRTS_EK_PAST=<m>: how far on past the last route (2500).
        double past = 2500.0;
        if (const char* value = std::getenv("OPENRTS_EK_PAST"); value && std::atof(value) > 0.0) past = std::atof(value);
        // OPENRTS_EK_RENUMBER=<m>:<number>[,<m>:<number>...]: another number
        // entered from that many metres from the first route's start on.
        std::vector<std::pair<double, std::uint32_t>> renumber;
        if (const char* value = std::getenv("OPENRTS_EK_RENUMBER")) {
            std::string text = value;
            for (std::size_t from = 0; from < text.size();) {
                const auto comma = text.find(',', from);
                const auto item = text.substr(from, comma == std::string::npos ? std::string::npos : comma - from);
                if (const auto colon = item.find(':'); colon != std::string::npos)
                    renumber.emplace_back(std::stod(item.substr(0, colon)), static_cast<std::uint32_t>(std::stoul(item.substr(colon + 1))));
                if (comma == std::string::npos) break;
                from = comma + 1;
            }
        }
        auto number_now = number;
        for (double moved = 0.0; moved < back.moved + length + past; moved += step) {
            const int here = static_cast<int>(moved - back.moved);
            for (const auto& [at, n] : renumber)
                if (here >= at && number_now != n && here < at + step + 0.5) {
                    number_now = n;
                    if (print(here)) std::cout << "  " << here << ": " << n << " entered\n";
                }
            const auto number = number_now;
            const auto ahead = simulation::look_ahead(*network, t.node(), t.offset(), t.forward(), window,
                                                      [](const formats::TrackItem& item) { return item.kind == formats::TrackItemKind::signal; });
            std::vector<std::uint32_t> passed;
            for (const auto& item : ahead.items) {
                const bool facing = (db.items[item.item].signal_direction == 0) == item.facing_forward;
                if (facing && ek.normal.contains(item.item) && (window != step ? item.distance >= 0.0 : item.distance > 0.0)) passed.push_back(item.item);
            }
            if (const auto now = ek.map.line_number(t.node()); now != line || here == -3000) {
                if (print(here)) std::cout << "  " << here << ": " << (now == 0 ? std::string("off the line (station)") : "on line track " + std::to_string(now)) << "\n";
                line = now;
            }
            for (const auto p : passed)
                if (print(here)) std::cout << "  " << here << ": passed " << label(p) << "\n";
            const auto target = ek.map.update(state, *network, t.node(), t.offset(), t.forward(), number, passed);
            if (target.matched) {
                const auto w = ek.map.way(state, *network, t.node(), t.offset(), t.forward(), number);
                const double first = w.turns.empty() ? -1.0 : w.turns.front().distance;
                if (prev_turn >= 0.0 && prev_turn <= 5.0 && (first < 0.0 || first > prev_turn) && print(here))
                    std::cout << "  " << here << ": switch limit passed, " << static_cast<int>(prev_speed * 3.6f + 0.5f) << " km/h\n";
                prev_turn = first;
                prev_speed = w.turns.empty() ? 0.0f : w.turns.front().speed;
            } else {
                prev_turn = -1.0;
            }
            std::string name = !target.matched ? std::string("без ЭК") : target.has_target ? label(target.object) : std::string("no target");
            if (target.has_target) {
                if (const auto it = ek.where.find(target.object); it != ek.where.end()) {
                    const auto a = network->point(t.node(), t.offset());
                    const auto b = network->point(it->second.node, it->second.offset);
                    constexpr double pi = 3.14159265358979323846;
                    if (a && b && std::cos((b->heading + (it->second.forward ? 0.0 : pi)) - (a->heading + (t.forward() ? 0.0 : pi))) < 0.0)
                        name += ", its back";
                    if (const auto l = ek.map.line_number(it->second.node); l != 0) name += ", line " + std::to_string(l);
                }
            }
            // The train's direction as the map knows it (the КЛУБ's sign by it).
            name += state.parity > 0 ? " [even]" : state.parity < 0 ? " [odd]" : "";
            // OPENRTS_EK_CHAIN: the route it runs and the chain planned.
            if (std::getenv("OPENRTS_EK_CHAIN"))
                name += " <line " + std::to_string(ek.map.line_number(t.node())) + (state.latched_off ? ", latched off at " + state.left_at : std::string()) +
                        (state.inside.empty() ? std::string() : ", inside " + state.inside) +
                        (state.done_at.empty() ? std::string() : ", done " + state.done_at) + ">";
            if (std::getenv("OPENRTS_EK_CHAIN") && state.table) {
                const auto& routes = ek.map.routes();
                name += " {";
                if (state.route && *state.route < routes.size()) name += routes[*state.route].station + ": " + routes[*state.route].name;
                for (const auto c : state.chain)
                    if (c < routes.size()) name += " | " + routes[c].name;
                name += "}";
            }
            if ((name != last || here == -3000) && print(here))
                std::cout << "  " << here << ": " << name
                          << (target.has_target ? " in " + std::to_string(static_cast<int>(target.distance)) + " m" : std::string()) << "\n";
            last = name;
            if (!t.move(step).ok()) break;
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
    const auto signal_units = simulation::signal_units_by_item(*network, database);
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
        const auto table_units = simulation::signal_units_by_item(*network, database);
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
        std::uint32_t last_target = ~0u, first_object = ~0u;
        double last_distance = 0.0;
        int targets = 0, on_other = 0, backs = 0, nearer = 0, steps = 0, matched = 0;
        for (double moved = 0.0; moved < 4000.0; moved += 10.0) {
            const auto target = map.update(state, *network, t.node(), t.offset(), t.forward(), other, {});
            ++steps;
            if (target.matched && target.has_target) {
                ++matched;
                if (target.object != last_target) {
                    if (targets == 0) first_object = target.object;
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
        // On that line track itself the same way: its wrong track, all its
        // signals backs to the train (the testers' scheme 1, orange: past
        // the exit 1, 3, ... with their backs, then the next entry; asked
        // again 2026-12-09), its number entered.
        if (const auto it = placed.find(first_object); it != placed.end()) {
            simulation::TrackTraveller w(*network, it->second.node, it->second.offset, !it->second.forward);
            w.move(-300.0);
            simulation::EkState wrong;
            std::uint32_t shown = ~0u;
            std::cout << "on line " << other << " itself (its wrong track), " << other << " entered:";
            for (double moved = 0.0; moved < 6000.0; moved += 10.0) {
                const auto target = map.update(wrong, *network, w.node(), w.offset(), w.forward(), other, {});
                const std::uint32_t now = !target.matched ? 0xFFFFFFFEu : target.has_target ? target.object : 0xFFFFFFFDu;
                if (now != shown) {
                    std::string back;
                    if (const auto s = placed.find(target.object); target.has_target && s != placed.end()) {
                        const auto a = network->point(w.node(), w.offset());
                        const auto b = network->point(s->second.node, s->second.offset);
                        if (a && b && std::cos((b->heading + (s->second.forward ? 0.0 : 3.14159265358979323846))
                                               - (a->heading + (w.forward() ? 0.0 : 3.14159265358979323846))) < 0.0)
                            back = ", back";
                    }
                    std::cout << " +" << static_cast<int>(moved) << ' '
                              << (!target.matched ? std::string("без ЭК") : target.has_target ? std::to_string(target.object) : std::string("-"))
                              << (target.has_target ? " (" + std::to_string(static_cast<int>(target.distance)) + " m" + back + ")" : std::string()) << ';';
                    shown = now;
                }
                if (!w.move(10.0).ok()) break;
            }
            std::cout << "\n";
        }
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
        const auto units = simulation::signal_units_by_item(*network, database);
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
            // Немцово (testers 2026-12-05, request 2026-12-05-13): an even
            // train on 2 before ЧМ2, another track of the station entered:
            // the train taken to stand on it abreast of itself, the ЭК to
            // that track's own signal (4: ЧМ4, not "без ЭК"; 1: ЧМ1, not
            // ЧМ2). Driven along 2 out onto the line: the same, the number
            // entered before or 20 m before ЧМ2.
            EkMap ek(vfs, *pavlovsk, *net);
            const auto* exit2 = ek.route("Немцово", "ЧМ2 => Ч Околицы");
            check(exit2 != nullptr && !exit2->signals.empty(), "Немцово's route ЧМ2 => Ч Околицы (Pavlovsk_RTS)");
            if (exit2 && !exit2->signals.empty()) {
                for (const auto& j : exit2->leg.junctions) net->throw_junction(j.junction, j.branch);
                const auto chm2 = exit2->leg.at(exit2->signals.front().distance);
                const auto near = exit2->leg.at(exit2->signals.front().distance - 20.0);
                check(chm2 && near, "Немцово: ЧМ2 on its route");
                if (chm2 && near) {
                    for (const auto& [entered, wanted] : {std::pair{4u, "ЧМ4"}, std::pair{1u, "ЧМ1"}, std::pair{2u, "ЧМ2"}}) {
                        const auto got = standing(ek, *near, entered);
                        std::cout << "Немцово, on 2 before ЧМ2, " << entered << " entered: " << got << std::endl;
                        check(got == wanted, "Немцово, on 2, " + std::to_string(entered) + " entered: the ЭК to " + wanted + ", got " + got);
                    }
                    const auto a = drive_ek(ek, *chm2, 1500.0, 2500.0, 4, 4, 20.0, "Немцово, along 2 to ЧМ2");
                    check(shown_at(a, -10.0) == "ЧМ4", "Немцово, along 2 with 4 entered: ЧМ4 before ЧМ2, got " + shown_at(a, -10.0));
                    const auto b = drive_ek(ek, *chm2, 1500.0, 2500.0, 2, 4, 20.0, "Немцово, along 2 to ЧМ2");
                    check(shown_at(b, -30.0) == "ЧМ2" && shown_at(b, -10.0) == "ЧМ4",
                          "Немцово, along 2 with 2, then 4: ЧМ2, then ЧМ4, got " + shown_at(b, -30.0) + ", " + shown_at(b, -10.0));
                    const auto c = drive_ek(ek, *chm2, 1500.0, 2500.0, 2, 1, 20.0, "Немцово, along 2 to ЧМ2");
                    check(shown_at(c, -10.0) == "ЧМ1", "Немцово, along 2 with 2, then 1: ЧМ1, got " + shown_at(c, -10.0));
                }
            }
            // Игнатово (testers 2026-12-08, request 2026-12-08-3): an even
            // train on the right line track 2 into the station and through
            // along 2, 1 entered: the ЭК as on the wrong track 1, from ЧД
            // along 1 straight on and out onto line track 1 (not the real
            // Ч over the crossover onto 1, then ЧМ1 => Ч1А back onto 2), and
            // no switch limits with 1 or 2 entered.
            const auto* in2 = ek.route("Игнатово", "Ч => 2 путь");
            const auto* out2 = ek.route("Игнатово", "ЧМ2 => Ч2А => 2Ч Павловск-1");
            const auto* in1 = ek.route("Игнатово", "ЧД => 1 путь");
            check(in2 && out2 && in1 && !in2->signals.empty(), "Игнатово's routes Ч => 2 путь, ЧМ2 => Ч2А => 2Ч Павловск-1, ЧД => 1 путь (Pavlovsk_RTS)");
            if (in2 && out2 && in1 && !in2->signals.empty()) {
                const auto line_of = [&](const simulation::MapRoute& r, const double at) {
                    const auto p = r.leg.at(at);
                    return p ? ek.map.line_number(p->node) : 0u;
                };
                std::cout << "Игнатово: Ч from line track " << line_of(*in2, 0.0) << ", ЧД from " << line_of(*in1, 0.0) << ", out of 2 onto "
                          << line_of(*out2, out2->length) << std::endl;
                check(line_of(*in2, 0.0) == 2 && line_of(*in1, 0.0) == 1, "Игнатово: Ч from line track 2, ЧД from 1");
                for (const auto* r : {in2, out2})
                    for (const auto& j : r->leg.junctions) net->throw_junction(j.junction, j.branch);
                const auto ch = in2->leg.at(in2->signals.front().distance);
                check(ch.has_value(), "Игнатово: Ч on its route");
                if (ch) {
                    std::size_t turns = 0;
                    const auto a = drive_ek(ek, *ch, 2000.0, 6000.0, 1, 1, 0.0, "Игнатово, an even train along 2", &turns);
                    std::set<std::string> shown;
                    for (const auto& [m, what] : a) shown.insert(what);
                    // ЧД, ЧМ1, Ч1А, then line 1's 2-1 (was: Ч, ЧМ1, Ч1А, then 2-2 of line 2).
                    check(shown.contains("ЧД") && shown.contains("ЧМ1") && shown.contains("Ч1А") && shown.contains("2-1") && !shown.contains("Ч") &&
                              !shown.contains("ЧМ2") && !shown.contains("Ч2А") && !shown.contains("2-2") && !shown.contains("без ЭК"),
                          "Игнатово, an even train along 2 with 1 entered: the ЭК from ЧД along 1 (ЧМ1, Ч1А) out onto line track 1 (2-1)");
                    check(turns == 0, "Игнатово, 1 entered: no switch limits on the ЭК's way (" + std::to_string(turns) + ")");
                    // On line 2 before the station, line 1 beside: no odd
                    // signal (Н1, the exit of 1 backs to the train, was
                    // shown from 1 km out); backs to it, block signals only
                    // (testers 2026-12-09).
                    std::string odd;
                    for (const auto& [m, what] : a)
                        if (what.starts_with("Н")) odd += " " + what;
                    check(odd.empty(), "Игнатово, an even train with 1 entered: no Н signals shown (got" + odd + ")");
                    check(shown_at(a, -20.0) == "ЧД", "Игнатово, 1 entered: ЧД ahead before the entry, got " + shown_at(a, -20.0));
                    // ЧД at once past line 1's last block signal backs to
                    // the train (some 1061 m out on this route), however
                    // far that is: no threshold (testers 2026-12-09).
                    check(shown_at(a, -1050.0) == "ЧД" && shown_at(a, -1070.0) != "ЧД",
                          "Игнатово, 1 entered: ЧД from line 1's last block signal on, got " + shown_at(a, -1070.0) + ", " + shown_at(a, -1050.0));
                    std::size_t own = 0;
                    (void)drive_ek(ek, *ch, 2000.0, 6000.0, 2, 2, 0.0, "Игнатово, an even train along 2", &own);
                    check(own == 0, "Игнатово, 2 entered: no switch limits on the ЭК's way (" + std::to_string(own) + ")");
                }
            }
            // An even train out of Игнатово along line track 1 (its wrong
            // track) to Павловск-I, 1 entered (testers 2026-12-09: from the
            // exit of A to the entry of B): what the ЭК shows on the way.
            const auto* out1 = ek.route("Игнатово", "ЧМ1 => Ч1А");
            const auto* line1 = ek.route("Игнатово", "Ч1А => 1Ч Павловск-1");
            const auto* into = ek.route("Павловск-I", "1Ч => ЧМ1А");
            if (out1 && line1 && into && !out1->signals.empty()) {
                for (const auto* r : {out1, line1, into})
                    for (const auto& j : r->leg.junctions) net->throw_junction(j.junction, j.branch);
                if (const auto chm1 = out1->leg.at(out1->signals.front().distance))
                    (void)drive_ek(ek, *chm1, 300.0, 6500.0, 1, 1, 0.0, "Игнатово to Павловск-I, an even train along line track 1 (the wrong one)");
            }
            // The testers' scheme 1, orange (2026-12-04, asked again
            // 2026-12-09): an even train out of Сеченово by Ч1 along line
            // track 1, the wrong one, into Игнатово by ЧД, 1 entered.
            const auto* sech = ek.route("Сеченово", "Ч1 => ЧД Игнатово");
            const auto* chd = ek.route("Игнатово", "ЧД => 1 путь");
            if (sech && chd && !sech->signals.empty()) {
                for (const auto* r : {sech, chd})
                    for (const auto& j : r->leg.junctions) net->throw_junction(j.junction, j.branch);
                if (const auto ch1 = sech->leg.at(sech->signals.front().distance)) {
                    (void)drive_ek(ek, *ch1, 300.0, 25000.0, 1, 1, 0.0, "Сеченово Ч1 to Игнатово ЧД, an even train along line track 1 (the wrong one)");
                    // Where it runs: the line track under it every 500 m.
                    simulation::TrackTraveller w(*net, ch1->node, ch1->offset, ch1->forward);
                    std::cout << "  line under it:";
                    for (int k = 0; k <= 50; ++k) {
                        std::cout << ' ' << k * 500 << ':' << ek.map.line_number(w.node());
                        if (!w.move(500.0).ok()) break;
                    }
                    std::cout << std::endl;
                }
            }
        } else {
            std::cout << "electronic_map_test: no Pavlovsk_RTS, its check skipped\n";
        }
    }
    // Chernyshevsk_RTS, Дачная (request 2026-12-05-13): a through station
    // whose even entries from Берёзка (Ч => 4..7) the table has but cannot
    // lay, its routes out by Ч4..Ч7 starting a few metres before them. An
    // even train on 5 far from Ч5 (no route under it yet), or running onto
    // 5 from Берёзка, another of 4-7 entered: that track abreast, its exit
    // the target (before: "без ЭК").
    if (const auto chernyshevsk = core::VirtualPath::parse("ROUTES/Chernyshevsk_RTS")) {
        auto net = simulation::TrackNetwork::load(vfs, *chernyshevsk, &error);
        if (net) {
            EkMap ek(vfs, *chernyshevsk, *net);
            const auto* exit5 = ek.route("Дачная", "Ч5 => Ч Староволжский");
            check(exit5 != nullptr && !exit5->signals.empty(), "Дачная's route Ч5 => Ч Староволжский (Chernyshevsk_RTS)");
            const auto ch5 = exit5 && !exit5->signals.empty() ? exit5->leg.at(exit5->signals.front().distance) : std::nullopt;
            if (ch5) {
                for (const auto& j : exit5->leg.junctions) net->throw_junction(j.junction, j.branch);
                // 400 m before Ч5 on 5.
                simulation::TrackTraveller t(*net, ch5->node, ch5->offset, ch5->forward);
                t.reverse();
                t.move(400.0);
                t.reverse();
                const simulation::TrackLocation on5{.node = t.node(), .offset = t.offset(), .forward = t.forward()};
                for (const auto& [entered, wanted] : {std::pair{6u, "Ч6"}, std::pair{4u, "Ч4"}, std::pair{7u, "Ч7"}, std::pair{5u, "Ч5"}}) {
                    const auto got = standing(ek, on5, entered);
                    std::cout << "Дачная, on 5 400 m before Ч5, " << entered << " entered: " << got << std::endl;
                    check(got == wanted, "Дачная, on 5, " + std::to_string(entered) + " entered: the ЭК to " + wanted + ", got " + got);
                }
                // Ч6 and Ч7 stand 46 m short of Ч5 (their routes out 596 m to
                // its 550): past them abreast the next signal on, ПЧ (rule 13).
                const auto a = drive_ek(ek, *ch5, 2500.0, 1500.0, 6, 6, 0.0, "Дачная, along 5 to Ч5");
                check(shown_at(a, -600.0) == "Ч6" && shown_at(a, -60.0) == "Ч6" && shown_at(a, -10.0) == "ПЧ",
                      "Дачная, on 5 with 6 entered: Ч6, then ПЧ, got " + shown_at(a, -600.0) + ", " + shown_at(a, -60.0) + ", " + shown_at(a, -10.0));
                const auto b = drive_ek(ek, *ch5, 2500.0, 1500.0, 5, 7, 300.0, "Дачная, along 5 to Ч5");
                check(shown_at(b, -310.0) == "Ч5" && shown_at(b, -100.0) == "Ч7",
                      "Дачная, along 5 with 5, then 7: Ч5, then Ч7, got " + shown_at(b, -310.0) + ", " + shown_at(b, -100.0));
            }
            // Казарка (request 2026-12-09-4): an even train through on 2 with
            // 3 entered, in the game's steps of some cm. Past Ч2, Ч3 abreast,
            // then the first signal past it, 8, "без ЭК" past 8 (rule 13).
            // The chain was lost where the route out of 3 begins a little
            // ahead of the front abreast: "без ЭК" at Ч3 at once.
            // Рзд. Ейский (request 2026-12-09-4): an even train out of 3 with 3
            // entered, the ЭК up to the first signal past Ч3; 1 entered short
            // of it, then 3 again: the ЭК up to that signal once more (was
            // "без ЭК"), on the routes out and past their end.
            const auto* exit3 = ek.route("Рзд. Ейский", "Ч3 => Ч Богуровка");
            const auto* onto3 = ek.route("Рзд. Ейский", "Ч => 3 путь");
            check(exit3 && onto3 && !exit3->signals.empty(), "Рзд. Ейский's routes Ч => 3 путь, Ч3 => Ч Богуровка (Chernyshevsk_RTS)");
            const auto ch3 = exit3 && !exit3->signals.empty() ? exit3->leg.at(exit3->signals.front().distance) : std::nullopt;
            if (onto3 && ch3) {
                for (const auto* r : {onto3, exit3})
                    for (const auto& j : r->leg.junctions) net->throw_junction(j.junction, j.branch);
                const auto plain = drive_ek(ek, *ch3, 1600.0, 2500.0, 3, 3, 0.0, "Рзд. Ейский, out of 3", nullptr, 0.25);
                std::string next_one = shown_at(plain, 50.0);
                double ends = 0.0;
                for (const auto& [m, what] : plain)
                    if (m > 0.0 && what == "без ЭК" && ends == 0.0) ends = m;
                check(next_one != "без ЭК" && next_one != "Ч3" && ends > 400.0,
                      "Рзд. Ейский, out of 3 with 3: the ЭК to the next signal past Ч3, got " + next_one + ", без ЭК from " + std::to_string(ends));
                for (const auto& [one, back] : {std::pair{100.0, 150.0}, std::pair{150.0, 350.0}}) {
                    const auto r = drive_ek(ek, *ch3, 1600.0, 2500.0, 3, 1, -one, "Рзд. Ейский, out of 3, 1 at " + std::to_string(one) + " m, 3 again at " +
                                                                                          std::to_string(back) + " m", nullptr, 0.25, 3, back);
                    check(shown_at(r, back + 5.0) == next_one && shown_at(r, ends - 5.0) == next_one && shown_at(r, ends + 5.0) == "без ЭК",
                          "Рзд. Ейский, 3, 1, 3 again at " + std::to_string(back) + " m: " + next_one + " up to it, got " + shown_at(r, back + 5.0) + ", " +
                              shown_at(r, ends - 5.0) + ", " + shown_at(r, ends + 5.0));
                }
            }
            const auto* onto2 = ek.route("Казарка", "Ч => 2 путь");
            const auto* exit2 = ek.route("Казарка", "Ч2 => Ч Рзд. 35 км");
            check(onto2 && exit2 && !exit2->signals.empty(), "Казарка's routes Ч => 2 путь, Ч2 => Ч Рзд. 35 км (Chernyshevsk_RTS)");
            const auto ch2 = exit2 && !exit2->signals.empty() ? exit2->leg.at(exit2->signals.front().distance) : std::nullopt;
            if (onto2 && ch2) {
                for (const auto* r : {onto2, exit2})
                    for (const auto& j : r->leg.junctions) net->throw_junction(j.junction, j.branch);
                for (const double step : {5.0, 0.25}) {
                    const auto k = drive_ek(ek, *ch2, 1600.0, 1500.0, 3, 3, 0.0, "Казарка, along 2, step " + std::to_string(step), nullptr, step);
                    check(shown_at(k, -100.0) == "Ч3" && shown_at(k, 150.0) == "Ч3" && shown_at(k, 300.0) == "8" && shown_at(k, 1450.0) == "без ЭК",
                          "Казарка, along 2 with 3 entered, step " + std::to_string(step) + ": Ч3, then 8, then без ЭК, got " + shown_at(k, -100.0) +
                              ", " + shown_at(k, 150.0) + ", " + shown_at(k, 300.0) + ", " + shown_at(k, 1450.0));
                }
            }
            // The line tracks' numbers (requests 2026-12-23-5, -6): 1 m past
            // a route's end onto the line and `on` m further along it.
            const auto line_past = [&](const simulation::MapRoute* r, const double on) -> std::pair<std::uint32_t, bool> {
                if (!r) return {99, false};
                for (const auto& j : r->leg.junctions) net->throw_junction(j.junction, j.branch);
                const auto end = r->leg.at(r->length);
                if (!end) return {99, false};
                simulation::TrackTraveller t(*net, end->node, end->offset, end->forward);
                if (!t.move(on).ok()) return {98, false};
                return {ek.map.line_number(t.node()), ek.map.single_line(t.node())};
            };
            // Базарово - Промышленная: the odd track (block signals 9 .. 1)
            // led out of Базарово's 2 was numbered 2, the even one 1: by the
            // block signals' parity now.
            const auto odd = line_past(ek.route("Базарово", "Н2 => Н Промышленная"), 3000.0);
            const auto even = line_past(ek.route("Базарово", "Н1 => НД Промышленная"), 3000.0);
            std::cout << "Базарово - Промышленная: out of 2 line " << odd.first << ", out of 1 line " << even.first << std::endl;
            check(odd == std::pair{1u, false} && even == std::pair{2u, false},
                  "Базарово - Промышленная: the odd track 1, the even 2, a double line (Chernyshevsk_RTS)");
            // Б/п 1453 км - Агрогородок: its odd track, reached at both ends
            // off a switch's MainRoute, had no number, the even one beside it
            // was taken as a single line.
            const auto post_odd = line_past(ek.route("Б/п 1453 км", "Н => Н Агрогородок"), 1500.0);
            const auto post_even = line_past(ek.route("Агрогородок", "Ч2 => Ч Б/п 1453 км"), 1500.0);
            // A single line: 1 whatever its stations' tracks (Лесной Посёлок's 2н).
            const auto single = line_past(ek.route("Лесной Посёлок", "Н2 => Н Б/п 1453 км"), 1500.0);
            std::cout << "Б/п 1453 км - Агрогородок: odd line " << post_odd.first << (post_odd.second ? " single" : "") << ", even line "
                      << post_even.first << (post_even.second ? " single" : "") << "; Лесной Посёлок - Б/п 1453 км: line " << single.first
                      << (single.second ? " single" : "") << std::endl;
            check(post_odd == std::pair{1u, false} && post_even == std::pair{2u, false},
                  "Б/п 1453 км - Агрогородок: the odd track 1, the even 2, a double line (Chernyshevsk_RTS)");
            check(single == std::pair{1u, true}, "Лесной Посёлок - Б/п 1453 км: a single line, 1 (Chernyshevsk_RTS)");
            // Рзд. Карабулак (request 2026-12-23-5): an odd train out of 3 with
            // 3 entered: past Н3 the block signal 5, "без ЭК" past it. «Н3 =>
            // Н Анисовая» is laid from the start of 3, НМ3 in the middle of 3
            // its first signal: it was taken as 3's exit, "без ЭК" right past Н3.
            const auto* into_k3 = ek.route("Рзд. Карабулак", "Н => 3 путь");
            const auto* out_k3 = ek.route("Рзд. Карабулак", "Н3 => Н Анисовая");
            check(into_k3 && out_k3, "Рзд. Карабулак's routes Н => 3 путь, Н3 => Н Анисовая (Chernyshevsk_RTS)");
            std::optional<simulation::TrackLocation> k_h3;
            if (out_k3)
                for (const auto& s : out_k3->signals)
                    if (ek.name(s.object) == "Н3") k_h3 = out_k3->leg.at(s.distance);
            if (into_k3 && k_h3) {
                for (const auto* r : {into_k3, out_k3})
                    for (const auto& j : r->leg.junctions) net->throw_junction(j.junction, j.branch);
                const auto k = drive_ek(ek, *k_h3, 1500.0, 2500.0, 3, 3, 0.0, "Рзд. Карабулак, out of 3");
                double off = 0.0;
                for (const auto& [m, what] : k)
                    if (m > 0.0 && what == "без ЭК" && off == 0.0) off = m;
                check(shown_at(k, -50.0) == "Н3" && shown_at(k, 50.0) == "5" && off > 1000.0,
                      "Рзд. Карабулак, out of 3 with 3: Н3, then 5, без ЭК past 5, got " + shown_at(k, -50.0) + ", " + shown_at(k, 50.0) +
                          ", без ЭК from " + std::to_string(off));
            }
            // The route's ЭК corrections (request 2026-12-23-7): openRTS's own
            // packs/ek/Chernyshevsk_RTS.json5. A train standing at the start of
            // a route out of a station track, odd, with a number entered.
            {
                const auto at_start = [&](const char* station, const char* name) -> std::optional<simulation::TrackLocation> {
                    const auto* r = ek.route(station, name);
                    if (!r) return std::nullopt;
                    return r->leg.at(5.0);
                };
                const auto bazarovo = at_start("Базарово", "Н2 => Н Промышленная");
                const auto nizhnevolzhsk = at_start("Нижневолжск", "НМ2С => НМ2В");
                const auto promyshlennaya = at_start("Промышленная", "НМ2 => 2 путь");
                check(bazarovo && nizhnevolzhsk && promyshlennaya, "the routes Базарово Н2 => Н Промышленная, Нижневолжск НМ2С => НМ2В, "
                                                                     "Промышленная НМ2 => 2 путь (Chernyshevsk_RTS)");
                std::ifstream in(std::filesystem::path(OPENRTS_SOURCE_DIR) / "packs" / "ek" / "Chernyshevsk_RTS.json5", std::ios::binary);
                const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
                std::string error;
                const auto corrections = simulation::parse_ek_corrections(text, &error);
                check(corrections.has_value(), "packs/ek/Chernyshevsk_RTS.json5 read: " + error);
                if (bazarovo && nizhnevolzhsk && promyshlennaya && corrections) {
                    const auto before = standing(ek, *bazarovo, 1);
                    std::vector<std::string> notes;
                    ek.map.set_corrections(*corrections, &notes);
                    for (const auto& note : notes) check(false, "packs/ek/Chernyshevsk_RTS.json5: " + note);
                    const auto b1 = standing(ek, *bazarovo, 1), b101 = standing(ek, *bazarovo, 101);
                    const auto n1 = standing(ek, *nizhnevolzhsk, 1), n2 = standing(ek, *nizhnevolzhsk, 2);
                    const auto p1 = standing(ek, *promyshlennaya, 1), p2 = standing(ek, *promyshlennaya, 2);
                    std::cout << "Chernyshevsk_RTS's ЭК corrections: Базарово on 2 with 1 " << before << " -> " << b1 << ", with 101 " << b101
                              << "; Нижневолжск on 2С with 1 " << n1 << ", with 2 " << n2 << "; Промышленная on 2А with 1 " << p1 << ", with 2 "
                              << p2 << std::endl;
                    check(before != "Н2" && b1 == "Н2" && b101 == "Н1", "Базарово on 2: 1 its own Н2 with the corrections, 101 Н1 (Chernyshevsk_RTS)");
                    check(n1 == "НМ2С" && n2 == "НМ1С", "Нижневолжск on 2С: 1 НМ2С, 2 НМ1С (Chernyshevsk_RTS)");
                    check(p1 == "НМ2" && p2 == "НМ1", "Промышленная on 2А: 1 НМ2, 2 НМ1 (Chernyshevsk_RTS)");
                    ek.map.set_corrections({});
                    check(standing(ek, *bazarovo, 1) == before, "Базарово on 2 with 1: as before once the corrections are dropped");
                }
                // A malformed file: not taken, said why.
                check(!simulation::parse_ek_corrections("{ stations: { \"А\": { \"x\": \"1\" } } }", &error) && !error.empty(),
                      "a corrections file with a number not a number: not taken");
                check(!simulation::parse_ek_corrections("{ codes: { \"101\": 200 } }", &error), "a code for a number past 98: not taken");
                check(simulation::ek_corrections_path("ROUTES/Chernyshevsk_RTS") == "GLOBAL/OPENRTS/EK/Chernyshevsk_RTS.json5",
                      "the corrections file's path");
            }
        } else {
            std::cout << "electronic_map_test: no Chernyshevsk_RTS, its check skipped" << std::endl;
        }
    }
    // Novokuznetsk's б/п 343 км (testers 2026-12-09): a block post whose
    // routes are all through ones (from the line on to the line). An even
    // train with 1 entered: ЧД, then Ч1 along 1 (was: Ч2, the route along 2
    // taken, the one along 1 ending at a wrong track's signal); with 2: Ч,
    // then Ч2.
    if (const auto novokuznetsk = core::VirtualPath::parse("ROUTES/Novokuznetsk")) {
        auto net = simulation::TrackNetwork::load(vfs, *novokuznetsk, &error);
        if (net) {
            EkMap ek(vfs, *novokuznetsk, *net);
            // Back-to-back block signals (testers 2026-12-09, "4+УКСПС" not
            // in the КЛУБ's line): each head its own unit, the one facing the
            // other way the unit the dispatcher's console wrote 20 m along
            // (simulation::signal_units_by_item). Every unit named "…УКСПС"
            // on a head; at Зеньково's approach 4216 and 4214 named, their
            // partners 4217 and 4215 (the wrong-track heads) not.
            std::size_t named = 0, unhung = 0;
            std::vector<char> hung(ek.database.signal_units.size(), 0);
            for (const auto u : ek.units)
                if (u >= 0 && static_cast<std::size_t>(u) < hung.size()) hung[static_cast<std::size_t>(u)] = 1;
            for (std::size_t u = 0; u < ek.database.signal_units.size(); ++u) {
                if (ek.database.signal_units[u].name.find("УКСПС") == std::string::npos) continue;
                ++named;
                if (!hung[u]) ++unhung;
            }
            std::cout << "Novokuznetsk: " << named << " units named …УКСПС, " << unhung << " on no head" << std::endl;
            check(named > 0 && unhung == 0, "Novokuznetsk: every unit named …УКСПС on a head, " + std::to_string(unhung) + " of " +
                                                 std::to_string(named) + " on none");
            check(ek.name(4216) == "1+УКСПС" && ek.name(4217).empty() && ek.name(4214) == "4+УКСПС" && ek.name(4215).empty(),
                  "Novokuznetsk: 4216 1+УКСПС, 4217 none, 4214 4+УКСПС, 4215 none, got " + ek.name(4216) + ", " + ek.name(4217) + ", " +
                      ek.name(4214) + ", " + ek.name(4215));
            const auto* along1 = ek.route("б/п 343 км", "ЧД => Ч1 => ЧД Зеньково");
            const auto* along2 = ek.route("б/п 343 км", "Ч => Ч2 => Ч Зеньково");
            check(along1 && along2 && along1->signals.size() >= 2 && along2->signals.size() >= 2,
                  "б/п 343 км's routes ЧД => Ч1 => ЧД Зеньково, Ч => Ч2 => Ч Зеньково (Novokuznetsk)");
            if (along1 && along2 && along1->signals.size() >= 2 && along2->signals.size() >= 2) {
                for (const auto& [route, number, entry, exit] :
                     {std::tuple{along1, 1u, "ЧД", "Ч1"}, std::tuple{along2, 2u, "Ч", "Ч2"}}) {
                    for (const auto& j : route->leg.junctions) net->throw_junction(j.junction, j.branch);
                    const auto at = route->leg.at(route->signals.front().distance);
                    if (!at) continue;
                    const auto e = drive_ek(ek, *at, 1500.0, 900.0, number, number, 0.0,
                                            "б/п 343 км, an even train along " + std::to_string(number), nullptr, 0.4);
                    check(shown_at(e, -200.0) == entry && shown_at(e, 300.0) == exit,
                          "б/п 343 км, an even train with " + std::to_string(number) + " entered: " + entry + ", then " + exit + ", got " +
                              shown_at(e, -200.0) + ", " + shown_at(e, 300.0));
                }
                // On to Зеньково along line 2 with 1 entered (testers 2026-12-09:
                // "Ч", should be ЧД): one line node each way with a station
                // track's end on it, now numbered: line 1's block signals
                // abreast (the heads facing the train), past its last one
                // (about 2870 m past Ч2) Зеньково's ЧД, not its Ч.
                for (const auto& j : along2->leg.junctions) net->throw_junction(j.junction, j.branch);
                if (const auto ch2 = along2->leg.at(along2->signals.back().distance)) {
                    const auto z = drive_ek(ek, *ch2, 1500.0, 3500.0, 1, 1, 0.0, "б/п 343 км to Зеньково, an even train along 2", nullptr, 0.4);
                    check(shown_at(z, 2000.0) != "Ч" && shown_at(z, 2950.0) == "ЧД" && shown_at(z, 3100.0) == "ЧД",
                          "б/п 343 км to Зеньково along 2, 1 entered: line 1's block signal, then Зеньково's ЧД, got " + shown_at(z, 2000.0) + ", " +
                              shown_at(z, 2950.0) + ", " + shown_at(z, 3100.0));
                }
            }
        } else {
            std::cout << "electronic_map_test: no Novokuznetsk, its check skipped" << std::endl;
        }
    }
    // Uspensk's Пост 890 км (testers 2026-12-13): its switch joins the single
    // line from Песчаная Балка to Федосово's double one. The post's routes
    // from I and II to the single line: II numbered 2 and I 1 (Федосово's),
    // the single line 1 (Песчаная Балка's); before, II had none.
    if (const auto uspensk = core::VirtualPath::parse("ROUTES/Uspensk_RTS")) {
        std::string load_error;
        if (auto net = simulation::TrackNetwork::load(vfs, *uspensk, &load_error)) {
            const EkMap ek(vfs, *uspensk, *net);
            const auto* from2 = ek.route("ПОСТ 890 КМ", "ЧII => Ч Песчаная Балка");
            const auto* from1 = ek.route("ПОСТ 890 КМ", "ЧI => Ч Песчаная Балка");
            check(from2 && from1 && !from2->leg.spans.empty() && !from1->leg.spans.empty(), "Uspensk: Пост 890 км's routes ЧII and ЧI => Ч Песчаная Балка");
            if (from2 && from1 && !from2->leg.spans.empty() && !from1->leg.spans.empty()) {
                const auto two = ek.map.line_number(from2->leg.spans.front().node);
                const auto one = ek.map.line_number(from1->leg.spans.front().node);
                const auto single = ek.map.line_number(from2->leg.spans.back().node);
                check(two == 2 && one == 1 && single == 1, "Uspensk, Пост 890 км: II, I and the single line numbered 2, 1, 1, got " + std::to_string(two) +
                                                               ", " + std::to_string(one) + ", " + std::to_string(single));
            }
            // Out of Малохитовка's 4 onto line 2 (Ч4 => Ч Федосово) or the wrong
            // track 1 (Ч4 => ЧД Федосово), 4 entered, 1 entered 200 m on, on the
            // route still (testers 2026-12-13): line 1's block signal «1» with
            // its back to the train at once, not Федосово's ЧД 3 km on.
            for (const char* laid : {"Ч4 => Ч Федосово", "Ч4 => ЧД Федосово"}) {
                const auto* out = ek.route("МАЛОХИТОВКА", laid);
                check(out != nullptr, std::string("Uspensk: Малохитовка's ") + laid);
                if (!out) continue;
                for (const auto& j : out->leg.junctions) net->throw_junction(j.junction, j.branch);
                const auto start = out->leg.at(0.0);
                if (!start) continue;
                simulation::TrackTraveller t(*net, start->node, start->offset, start->forward);
                t.reverse();
                const auto back = t.move(300.0);
                for (const auto& j : back.junctions)
                    if (!j.facing) net->throw_junction(j.junction, j.branch);
                t.reverse();
                const auto& tdb = net->database();
                simulation::EkState state;
                std::string at_250, at_450;
                for (double moved = 0.0; moved < back.moved + 460.0; moved += 5.0) {
                    const double here = moved - back.moved;
                    const auto ahead = simulation::look_ahead(*net, t.node(), t.offset(), t.forward(), 5.0,
                                                              [](const formats::TrackItem& item) { return item.kind == formats::TrackItemKind::signal; });
                    std::vector<std::uint32_t> passed;
                    for (const auto& item : ahead.items)
                        if ((tdb.items[item.item].signal_direction == 0) == item.facing_forward && ek.normal.contains(item.item) && item.distance > 0.0)
                            passed.push_back(item.item);
                    const auto target = ek.map.update(state, *net, t.node(), t.offset(), t.forward(), here < 200.0 ? 4u : 1u, passed);
                    const std::string shown = !target.matched ? "без ЭК" : target.has_target ? ek.name(target.object) : "-";
                    if (here >= 250.0 && at_250.empty()) at_250 = shown;
                    if (here >= 450.0 && at_450.empty()) at_450 = shown;
                    if (!t.move(5.0).ok()) break;
                }
                check(at_250 == "1" && at_450 == "1", std::string("Uspensk, out of Малохитовка by ") + laid + ", 1 entered: «1» with its back, got " + at_250 +
                                                          " at 250 m, " + at_450 + " at 450 m");
            }
        } else {
            std::cout << "electronic_map_test: no Uspensk_RTS, its check skipped" << std::endl;
        }
    }
    // The corrections' forks (testers 2026-12-23, `branches`): a station,
    // its main neighbour (or one a side), the others, the reach; a
    // malformed entry not taken, said why.
    {
        const auto parsed = simulation::parse_ek_corrections(
            "{ branches: { \"А\": { main: \"Б\", others: [\"В\", \"Г\"], reach: 600 }, \"Д\": { main: [\"Е\", \"Ж\"] } } }", &error);
        check(parsed && parsed->branches.size() == 2 && parsed->branches.at("А").main == std::vector<std::string>{"Б"}
                  && parsed->branches.at("А").others == std::vector<std::string>{"В", "Г"} && parsed->branches.at("А").reach == 600.0
                  && parsed->branches.at("Д").main.size() == 2 && parsed->branches.at("Д").others.empty()
                  && parsed->branches.at("Д").reach == simulation::EkCorrections::Branches::default_reach,
              "a corrections file's branches read");
        for (const char* wrong : {"{ branches: { \"А\": { main: \"Б\", other: [\"В\"] } } }", "{ branches: { \"А\": { others: [\"В\"] } } }",
                                  "{ branches: { \"А\": { main: \"Б\", reach: -5 } } }", "{ branches: { \"А\": { main: 3 } } }",
                                  "{ branches: [\"А\"] }"}) {
            error.clear();
            check(!simulation::parse_ek_corrections(wrong, &error) && !error.empty(), std::string("a malformed fork not taken: ") + wrong);
        }
    }
    // К1 at a fork (testers 2026-12-23, as the real КЛУБ-У's): Pavlovsk's
    // Данилово, its even trains' lines out of track 1 to Краснодарская (a
    // double line, the main one; «Ч1 => ЧД Краснодарская» onto its track 1)
    // and to Новоданилово (a single line through track 16: «Ч1 => Ч16 => Ч
    // Новоданилово [Н/Э]»), both line track 1 there. Each route's neighbour
    // found along the line from its end. Without a fork in the corrections,
    // 1 entered took Новоданилово whatever way the train went (Ч16 past Ч1:
    // the main line's wrong track behind the single line, the shortest);
    // with a test file's (Данилово: main Краснодарская, others Новоданилово,
    // reach 200 m) the ЭК leads to Краснодарская, К1 on track 1 onto
    // Новоданилово (Ч16 past Ч1), again back, again onto it; 300 m past Ч1
    // not taken; out of Данилово the other way one line; "без ЭК" and
    // without the file not taken.
    if (const auto pavlovsk = core::VirtualPath::parse("ROUTES/Pavlovsk_RTS")) {
        std::string load_error;
        if (auto net = simulation::TrackNetwork::load(vfs, *pavlovsk, &load_error)) {
            EkMap ek(vfs, *pavlovsk, *net);
            const auto* to_main = ek.route("Данилово", "Ч1 => ЧД Краснодарская");
            const auto* to_branch = ek.route("Данилово", "Ч1 => Ч16 => Ч Новоданилово [Н/Э]");
            const auto* odd = ek.route("Данилово", "Н1 => Н Павловск-3");
            const bool laid = to_main && to_branch && odd && !to_main->signals.empty() && !to_branch->signals.empty() && !odd->signals.empty();
            check(laid, "Pavlovsk: Данилово's routes Ч1 => ЧД Краснодарская, Ч1 => Ч16 => Ч Новоданилово [Н/Э], Н1 => Н Павловск-3");
            if (laid) {
                const auto joined = [](const std::vector<std::string>& names) {
                    std::string s;
                    for (const auto& n : names) s += (s.empty() ? "" : ", ") + n;
                    return s;
                };
                const auto leads_to = [](const simulation::MapRoute* r, const std::string& name) {
                    return std::find(r->toward.begin(), r->toward.end(), name) != r->toward.end();
                };
                std::cout << "Pavlovsk, Данилово: Ч1 => ЧД Краснодарская toward " << joined(to_main->toward) << "; Ч1 => Ч16 => Ч Новоданилово toward "
                          << joined(to_branch->toward) << "; Н1 => Н Павловск-3 toward " << joined(odd->toward) << std::endl;
                check(!to_main->toward.empty() && to_main->toward.front() == "Краснодарская" && !leads_to(to_main, "Новоданилово"),
                      "Данилово's Ч1 => ЧД Краснодарская leads to Краснодарская, got " + joined(to_main->toward));
                check(!to_branch->toward.empty() && to_branch->toward.front() == "Новоданилово" && !leads_to(to_branch, "Краснодарская"),
                      "Данилово's Ч1 => Ч16 => Ч Новоданилово leads to Новоданилово, got " + joined(to_branch->toward));
                check(!odd->toward.empty() && !leads_to(odd, "Краснодарская") && !leads_to(odd, "Новоданилово"),
                      "Данилово's Н1 => Н Павловск-3 leads the other way, got " + joined(odd->toward));

                // Driven along `route` (its switches thrown) from `from` m to `to` m
                // of it, `number` entered, К1 at the metres of `k1` (each after
                // the step before): what the ЭК shows and the route out it plans
                // at the metres of `at`, each К1's answer and the route out then.
                struct Answer {
                    simulation::EkBranch branch{};
                    std::string to;
                    double past{};
                    std::string leads;
                };
                struct K1Drive {
                    std::vector<std::string> shown, leads;
                    std::vector<Answer> answers;
                };
                const auto drive = [&](const simulation::MapRoute& route, const double from, const double to, const std::uint32_t number,
                                       const std::vector<double>& k1, const std::vector<double>& at) {
                    K1Drive out;
                    for (const auto& j : route.leg.junctions) net->throw_junction(j.junction, j.branch);
                    const auto start = route.leg.at(from);
                    if (!start) return out;
                    simulation::TrackTraveller t(*net, start->node, start->offset, start->forward);
                    const auto& tdb = net->database();
                    simulation::EkState state;
                    std::size_t next_k1 = 0, next_at = 0;
                    const auto last_route = [&]() { return state.chain.empty() ? std::string("-") : ek.map.routes()[state.chain.back()].name; };
                    for (double here = from; here <= to; here += 5.0) {
                        const auto ahead = simulation::look_ahead(*net, t.node(), t.offset(), t.forward(), 5.0,
                                                                  [](const formats::TrackItem& item) { return item.kind == formats::TrackItemKind::signal; });
                        std::vector<std::uint32_t> passed;
                        for (const auto& item : ahead.items)
                            if ((tdb.items[item.item].signal_direction == 0) == item.facing_forward && ek.normal.contains(item.item) && item.distance > 0.0)
                                passed.push_back(item.item);
                        const bool pressed = here > from && next_k1 < k1.size() && here >= k1[next_k1];
                        if (pressed) {
                            ++next_k1;
                            state.branch_requests = 1;
                        }
                        const auto target = ek.map.update(state, *net, t.node(), t.offset(), t.forward(), number, passed);
                        if (pressed) out.answers.push_back({target.branch, target.branch_to, target.branch_past, last_route()});
                        for (; next_at < at.size() && here >= at[next_at]; ++next_at) {
                            out.shown.push_back(!target.matched ? std::string("без ЭК") : target.has_target ? ek.name(target.object) : std::string("-"));
                            out.leads.push_back(last_route());
                        }
                        if (!t.move(5.0).ok()) break;
                    }
                    return out;
                };
                const auto taken = [](const Answer& a, const std::string& to) { return a.branch == simulation::EkBranch::taken && a.to == to; };
                // A route out to Краснодарская (onto its track 1 or 2 by the number's rules).
                const auto krasnodarskaya = [](const std::string& name) {
                    return name.size() > 26 && name.compare(name.size() - 26, 26, "Краснодарская") == 0;
                };
                const double ch1 = to_main->signals.front().distance; // Ч1

                // Without the fork in the corrections: as before, К1 not taken.
                const auto before = drive(*to_branch, ch1 - 400.0, ch1 + 70.0, 1, {ch1 - 300.0}, {ch1 + 65.0});
                std::cout << "Данилово without the fork, 1 entered: past Ч1 " << (before.shown.empty() ? "?" : before.shown[0]) << " (route out "
                          << (before.leads.empty() ? "?" : before.leads[0]) << ")" << std::endl;
                check(before.answers.size() == 1 && before.answers[0].branch == simulation::EkBranch::no_fork, "Данилово without the fork: К1 not taken (no fork)");

                const auto corrections = simulation::parse_ek_corrections(
                    "{ branches: { \"Данилово\": { main: \"Краснодарская\", others: [\"Новоданилово\"], reach: 200 }, \"Нет такой\": { main: \"Данилово\" } } }",
                    &error);
                check(corrections.has_value(), "the test's corrections read: " + error);
                if (corrections) {
                    std::vector<std::string> notes;
                    ek.map.set_corrections(*corrections, &notes);
                    for (const auto& note : notes) std::cout << "Pavlovsk's test corrections: " << note << std::endl;
                    check(notes.size() == 1 && notes[0].find("Нет такой") != std::string::npos && ek.map.branches().size() == 1,
                          "the test's corrections: Данилово's fork taken, the station not on the map noted");

                    // Out by the main line, the train on the branch's route
                    // (the switches set for it): Ч1, then not Ч16.
                    const auto main_line = drive(*to_branch, ch1 - 400.0, ch1 + 70.0, 1, {}, {ch1 - 350.0, ch1 + 65.0});
                    std::cout << "Данилово, main Краснодарская, 1 entered: " << (main_line.shown.size() == 2 ? main_line.shown[0] + ", past Ч1 " + main_line.shown[1] : "?")
                              << " (route out " << (main_line.leads.empty() ? "?" : main_line.leads.back()) << ")" << std::endl;
                    check(main_line.shown.size() == 2 && main_line.shown[0] == "Ч1" && main_line.shown[1] != "Ч16" && main_line.shown[1] != "без ЭК"
                              && krasnodarskaya(main_line.leads[1]),
                          "Данилово, no К1: the ЭК out to Краснодарская, past Ч1 not Ч16");

                    // К1 three times on track 1: Новоданилово, Краснодарская,
                    // Новоданилово; past Ч1 Ч16.
                    const auto turned = drive(*to_branch, ch1 - 400.0, ch1 + 70.0, 1, {ch1 - 330.0, ch1 - 280.0, ch1 - 230.0}, {ch1 - 200.0, ch1 + 65.0});
                    for (const auto& a : turned.answers)
                        std::cout << "Данилово, К1: " << static_cast<int>(a.branch) << " " << a.to << " (route out " << a.leads << ")" << std::endl;
                    check(turned.answers.size() == 3 && taken(turned.answers[0], "Новоданилово") && taken(turned.answers[1], "Краснодарская")
                              && taken(turned.answers[2], "Новоданилово"),
                          "Данилово, К1 three times: Новоданилово, Краснодарская, Новоданилово");
                    check(turned.answers.size() == 3 && turned.answers[0].leads == to_branch->name && krasnodarskaya(turned.answers[1].leads)
                              && turned.answers[2].leads == to_branch->name,
                          "Данилово, К1: the routes out planned again at once");
                    check(turned.shown.size() == 2 && turned.shown[0] == "Ч1" && turned.shown[1] == "Ч16",
                          "Данилово, К1 onto Новоданилово: Ч1, past it Ч16, got " + (turned.shown.size() == 2 ? turned.shown[0] + ", " + turned.shown[1] : std::string("?")));

                    // 300 m past Ч1 on the main line's route, the reach 200 m: not taken
                    // (on the route or past its end on the line, "-": none planned).
                    const auto late = drive(*to_main, ch1 - 100.0, ch1 + 310.0, 1, {ch1 + 300.0}, {ch1 + 305.0});
                    check(late.answers.size() == 1 && late.answers[0].branch == simulation::EkBranch::too_far && std::abs(late.answers[0].past - 300.0) < 10.0
                              && (late.answers[0].leads == "-" || krasnodarskaya(late.answers[0].leads)),
                          "Данилово, К1 300 m past Ч1 (reach 200): not taken, got " +
                              (late.answers.empty() ? std::string("none") : std::to_string(static_cast<int>(late.answers[0].branch)) + " at " +
                                                                               std::to_string(static_cast<int>(late.answers[0].past)) + " m"));

                    // Out of Данилово the other way (to Павловск-3): one line.
                    const auto other_way = drive(*odd, 0.0, 15.0, 1, {10.0}, {});
                    check(other_way.answers.size() == 1 && other_way.answers[0].branch == simulation::EkBranch::one_line,
                          "Данилово, out the other way: К1 not taken (one line)");

                    // "Без ЭК" (no track entered): not taken.
                    const auto off = drive(*to_branch, ch1 - 400.0, ch1 - 390.0, 0, {ch1 - 395.0}, {});
                    check(off.answers.size() == 1 && off.answers[0].branch == simulation::EkBranch::ek_off, "Данилово, без ЭК: К1 not taken");
                    ek.map.set_corrections({});
                }
            }
        } else {
            std::cout << "electronic_map_test: no Pavlovsk_RTS, its fork check skipped" << std::endl;
        }
    }
    // Every route of the installation: no line node two stations' tracks
    // lead different numbers onto through a third one's switches (testers
    // 2026-12-13: Uspensk's Пост 890 км, track II Федосово's 2 and, through
    // the post's switch, Песчаная Балка's 1; Kievskij_hod's Солнечная's 2
    // through Внуково's throat). Left open and only listed: a single line
    // straight between two stations whose main tracks have different
    // numbers (both stations' routes on its node), and two tracks of one
    // station meeting in its throat. Each pair of stations and numbers once.
    {
        std::error_code io;
        std::vector<std::string> names;
        for (const auto& entry : std::filesystem::directory_iterator(root / "ROUTES", io))
            if (entry.is_directory(io)) names.push_back(entry.path().filename().string());
        std::sort(names.begin(), names.end());
        for (const auto& name : names) {
            const auto where = core::VirtualPath::parse("ROUTES/" + name);
            if (!where) continue;
            std::string load_error;
            auto net = simulation::TrackNetwork::load(vfs, *where, &load_error);
            if (!net) continue;
            const EkMap ek(vfs, *where, *net);
            std::map<std::uint32_t, std::set<std::string>> stations_on; // node -> the stations whose routes run on it
            for (const auto& r : ek.map.routes())
                for (const auto& span : r.leg.spans) stations_on[span.node].insert(r.station);
            std::set<std::tuple<int, std::string, std::uint32_t, std::string, std::uint32_t>> pairs;
            for (const auto& c : ek.map.line_conflicts()) {
                const auto& on = stations_on[c.node];
                const int kind = c.station == c.other_station ? 1 : on.contains(c.station) && on.contains(c.other_station) ? 2 : 0;
                pairs.insert({kind, c.station, c.number, c.other_station, c.other});
            }
            for (const auto& [kind, a, na, b, nb] : pairs) {
                const auto what = name + ": a line numbered " + std::to_string(na) + " from " + a + " and " + std::to_string(nb) + " from " + b;
                if (kind == 0) check(false, what + " (through another station's switches)");
                else std::cout << "electronic_map_test: note: " << what << (kind == 1 ? " (one station's throat)" : " (a single line between them)") << "\n";
            }
            std::cout << "electronic_map_test: " << name << ": " << ek.map.tracks().size() << " tracks, " << ek.map.line_conflicts().size()
                      << " line nodes numbered twice" << std::endl;
        }
    }
    if (failures == 0) std::cout << "electronic_map_test: ok\n";
    return failures == 0 ? 0 : 1;
}
