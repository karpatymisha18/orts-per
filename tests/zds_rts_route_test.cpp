// The ZDS converter's RTS route (tools/zds-convert route_writer): a main
// track's points fitted with arcs and straights, written as an RTS route and
// read back with openRTS's own readers, the line walked section by section
// with the simulation's evaluate_section. A made-up route (no ZDS content in
// the repository).

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <numbers>
#include <string>

#include <glm/geometric.hpp>
#include <glm/vec2.hpp>

#include <openrts/formats/bmp_tga.hpp>
#include <openrts/formats/electrification.hpp>
#include <openrts/formats/route_database.hpp>
#include <openrts/formats/route_world.hpp>
#include <openrts/formats/shape_binary.hpp>
#include <openrts/formats/shape_file.hpp>
#include <openrts/formats/signal_script.hpp>
#include <openrts/formats/signal_config.hpp>
#include <openrts/formats/track_database.hpp>
#include <openrts/formats/track_sections.hpp>
#include <openrts/formats/train_path.hpp>
#include <openrts/formats/zds_route.hpp>
#include <openrts/formats/zds_scenery.hpp>
#include <openrts/simulation/electrification.hpp>
#include <openrts/simulation/speed_limits.hpp>
#include <openrts/simulation/track_geometry.hpp>
#include <openrts/simulation/track_network.hpp>
#include <openrts/simulation/track_traveller.hpp>

#include "../tools/zds-convert/src/lamps.hpp"
#include "../tools/zds-convert/src/layout.hpp"
#include "../tools/zds-convert/src/convert.hpp"
#include "../tools/zds-convert/src/electrification.hpp"
#include "../tools/zds-convert/src/location.hpp"
#include "../tools/zds-convert/src/route_writer.hpp"
#include "../tools/zds-convert/src/shape_writer.hpp"
#include "../tools/zds-convert/src/signal_set.hpp"

namespace {

using namespace openrts;
namespace fs = std::filesystem;
constexpr double pi = std::numbers::pi;

int failures = 0;

bool near(const double a, const double b, const double tolerance = 1e-3) { return std::abs(a - b) <= tolerance; }

void check(const bool condition, const std::string& what) {
    if (!condition) {
        ++failures;
        std::cerr << "FAILED: " << what << "\n";
    }
}

std::string read(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

// A main track as ZDS lays one: 800 m straight north, a left curve of R1000
// as five 20 m chords leaving the straight at its heading, a straight on at
// the curve's end heading, two turnout-marked elements bent to the side, a
// straight. Heights fall 1 m a kilometre.
struct Chain {
    std::vector<glm::dvec3> points;
    std::vector<std::string> commands;
};

Chain made_up_track(const double x0) {
    Chain c;
    glm::dvec2 at{x0, 0.0};
    double heading = 0.0; // clockwise from +y
    double along = 0.0;
    const auto put = [&](const std::string& command) {
        c.points.push_back({at.x, at.y, -along * 0.001});
        c.commands.push_back(command);
    };
    const auto straight = [&](const double length, const std::string& command) {
        put(command);
        at += length * glm::dvec2{std::sin(heading), std::cos(heading)};
        along += length;
    };
    for (int i = 0; i < 8; ++i) straight(100.0, i == 0 ? "m:" : "0");
    // Chords of an arc of R1000 turning left: each turns the heading by
    // 20/1000 rad, its chord at the middle heading.
    const double turn = -20.0 / 1000.0;
    for (int i = 0; i < 5; ++i) {
        put("1000");
        const double chord = 2.0 * 1000.0 * std::sin(std::abs(turn) * 0.5);
        const double middle = heading + turn * 0.5;
        at += chord * glm::dvec2{std::sin(middle), std::cos(middle)};
        heading += turn;
        along += 20.0;
    }
    straight(100.0, "0");
    // Turnouts' marks: two 25 m chords off to the right and back.
    heading += 0.03;
    straight(25.0, "2-22");
    heading -= 0.03;
    straight(25.0, "2-22");
    straight(100.0, "0");
    c.points.push_back({at.x, at.y, -along * 0.001});
    return c;
}

// A track point as one place on the map, metres.
glm::dvec3 global(const simulation::TrackPoint& p) {
    return {p.tile_x * 2048.0 + p.x, p.y, p.tile_z * 2048.0 + p.z};
}

} // namespace

int main() {
    // --- the command column ---------------------------------------------
    check(zds::element_kind("0") == zds::ElementKind::straight && zds::element_kind("m:") == zds::ElementKind::straight &&
              zds::element_kind("---") == zds::ElementKind::straight,
          "0, m:, --- are straights");
    check(zds::element_kind("1000") == zds::ElementKind::curve && zds::element_kind("-2000") == zds::ElementKind::curve, "radii are curves");
    check(zds::element_kind("2-22") == zds::ElementKind::other && zds::element_kind("n:0/0") == zds::ElementKind::other &&
              zds::element_kind("-2") == zds::ElementKind::other,
          "turnouts' marks are neither");

    // --- the fit -------------------------------------------------------------
    const auto chain = made_up_track(3.75);
    std::vector<zds::ElementKind> kinds;
    for (const auto& command : chain.commands) kinds.push_back(zds::element_kind(command));
    const auto line = zds::fit_track(chain.points, kinds);
    check(line.size() == chain.commands.size(), "an element a ZDS element: " + std::to_string(line.size()));
    // Straights stay one straight; the curve's chords one arc of R1000 each.
    for (std::size_t i = 0; i < line.size() && i < kinds.size(); ++i) {
        const auto& sections = line[i].sections;
        if (kinds[i] == zds::ElementKind::straight)
            check(sections.size() == 1 && !sections[0].curved, "element " + std::to_string(i) + " a single straight");
        if (kinds[i] == zds::ElementKind::curve)
            check(sections.size() == 1 && sections[0].curved && std::abs(sections[0].radius - 1000.0) < 1.0 && sections[0].angle < 0.0,
                  "element " + std::to_string(i) + " one arc of R1000 to the left: " + std::to_string(sections.size()) + " sections, R " +
                      std::to_string(sections.empty() ? 0.0 : sections[0].radius));
    }
    // Every element ends where the next one starts, heading on (MSTS axes:
    // ZDS's x, z up, y along).
    for (std::size_t i = 0; i + 1 < line.size(); ++i) {
        double rest = 0.0;
        for (const auto& s : line[i].sections) rest += s.length;
        std::vector<zds::FittedElement> one{line[i]};
        const auto end = zds::point_along(one, rest);
        const auto& next = line[i + 1].sections.front();
        const double gap = glm::length(end.at - next.start);
        const double turn = std::abs(std::remainder(end.heading - next.heading, 2.0 * pi));
        check(gap < 0.001, "element " + std::to_string(i) + " meets the next one: " + std::to_string(gap) + " m");
        check(turn < 1e-6, "element " + std::to_string(i) + " meets it heading on: " + std::to_string(turn) + " rad");
        const auto& p = chain.points[i + 1];
        check(glm::length(next.start - glm::dvec3{p.x, p.z, p.y}) < 1e-6, "element " + std::to_string(i + 1) + " starts at its ZDS point");
    }

    // A turnout's S after a straight (Kyiv-Poltava's 1track1+22: 25 m
    // elements of turnout marks shifting the track 7.5 m, on the model's
    // centre line): the straight before it stays straight, the S leaves it
    // tangent to it.
    {
        std::vector<glm::dvec3> points;
        std::vector<zds::ElementKind> marks;
        for (int k = 0; k <= 4; ++k) points.push_back({0.0, 25.0 * k, 0.0});
        for (const double x : {1.0, 4.1, 6.6, 7.5}) points.push_back({x, 25.0 * static_cast<double>(points.size()), 0.0});
        for (int k = 0; k < 2; ++k) points.push_back({7.5, 25.0 * static_cast<double>(points.size()), 0.0});
        marks.assign(points.size() - 1, zds::ElementKind::other);
        const auto s = zds::fit_track(points, marks);
        double worst = 0.0;
        for (double along = 0.0; along <= 100.0; along += 2.5) worst = (std::max)(worst, std::abs(zds::point_along(s, along).at.x));
        check(worst < 0.01, "the straight before a turnout's S stays on its line: " + std::to_string(worst) + " m off");
        const auto at_start = zds::point_along(s, 100.0);
        check(std::abs(std::remainder(at_start.heading, 2.0 * pi)) < 1e-6, "the S leaves the straight tangent to it");
    }

    // --- an RTS route written and read back -----------------------------------
    formats::ZdsRoute route;
    route.name = "Test";
    const auto chain2 = made_up_track(-3.75);
    for (int t = 0; t < 2; ++t) {
        const auto& c = t == 0 ? chain : chain2;
        for (std::size_t i = 0; i + 1 < c.points.size(); ++i) {
            formats::ZdsTrackElement e;
            e.begin = {c.points[i].x, c.points[i].y, c.points[i].z};
            e.end = {c.points[i + 1].x, c.points[i + 1].y, c.points[i + 1].z};
            e.command = c.commands[i];
            e.voltage = 3;
            route.tracks[static_cast<std::size_t>(t)].push_back(e);
        }
    }
    const auto layout = zds::lay_out(route);
    const auto routes = fs::temp_directory_path() / "openrts_zds_rts_route_test" / "ROUTES";
    std::error_code ec;
    fs::remove_all(routes.parent_path(), ec);
    zds::RouteWriteOptions options{.routes_folder = routes, .route_id = "ZDS-Test", .name = "Test (ZDS)"};
    // The origin so that the line crosses a tile's edge (x 1024).
    options.origin_tile_x = 7;
    options.origin_tile_z = 9;
    options.mount_routes = {"ZDS_General"};
    const auto written = zds::write_route(route, layout, options);
    check(written.error.empty(), "the route written: " + written.error);
    const auto folder = written.folder;

    const auto database = formats::parse_track_database(read(folder / "ZDS-Test.tdb"));
    check(database.ok(), "the track database reads: " + database.error);
    // The electrification from ZDS's current (3 kV all along): a substation
    // and its section, a wire over both tracks' nodes.
    {
        const auto types = formats::parse_electric_types(read(folder / "ZDS-Test.electrotype"));
        const auto electro = formats::parse_electro_database(read(folder / "ZDS-Test.electrodb"));
        check(types.ok() && electro.ok(), "the electrification reads: " + types.error + electro.error);
        check(types.supply_types.size() == 1 && types.supply_types[0].voltage == 3300.0f && types.supply_types[0].frequency == 0.0f, "3.3 kV DC");
        check(types.substations.size() == 1 && electro.sections.size() == 1 && electro.sections[0].sources.size() == 1 &&
                  electro.sections[0].sources[0].substation == types.substations[0].id,
              "a substation and its section");
        std::size_t wired = 0;
        for (const auto& node : electro.nodes) {
            wired += node.catenary.size() == 1 && node.catenary[0].start <= 0.0f && node.catenary[0].length < 0.0f ? 1 : 0;
            check(node.electricity.size() == 1 && !electro.sections.empty() && node.electricity[0].section == electro.sections[0].id,
                  "node " + std::to_string(node.node) + " in the section");
        }
        check(wired == 2, "a wire over both tracks' nodes: " + std::to_string(wired));
        check(written.substations == 1 && written.dc && !written.ac, "the counts");
    }
    auto library = formats::parse_track_sections(read(folder / "tsection.dat"));
    check(library.error.empty() && !library.sections.empty(), "the route's tsection.dat reads: " + library.error);
    // The line the game gives an engine there (simulation::Electrification):
    // live, 3.3 kV DC less the drop from the substation, on both tracks.
    {
        formats::RouteElectrification files;
        files.electrified = true;
        files.types = formats::parse_electric_types(read(folder / "ZDS-Test.electrotype"));
        files.database = formats::parse_electro_database(read(folder / "ZDS-Test.electrodb"));
        files.has_types = files.types.ok();
        files.has_database = files.database.ok();
        const simulation::TrackNetwork network(database, library);
        const simulation::Electrification overhead(std::move(files), network);
        std::size_t live = 0;
        std::string seen;
        for (std::uint32_t n = 1; n < network.node_count(); ++n) {
            const auto* node = network.node(n);
            if (!node || node->kind != formats::TrackNodeKind::vector) continue;
            const auto where = network.point(n, node->length * 0.5);
            if (!where) continue;
            const auto at = overhead.at(n, node->length * 0.5, *where, nullptr);
            seen += " " + std::to_string(static_cast<int>(at.state)) + "/" + std::to_string(at.supply.voltage);
            live += at.state == simulation::LineState::live && at.supply.voltage > 3000.0f && at.supply.voltage <= 3300.0f &&
                            at.supply.frequency == 0.0f
                        ? 1
                        : 0;
        }
        check(overhead.mode() == simulation::Electrification::Mode::sections && live == 2, "the game's line live, 3.3 kV DC, on both tracks:" + seen);
    }
    check(database.nodes.size() == 7, "two lines of an end, a vector, an end node: " + std::to_string(database.nodes.size()) + " entries");
    for (std::size_t n = 1; n < database.nodes.size(); ++n) {
        const auto& node = database.nodes[n];
        if (node.kind != formats::TrackNodeKind::vector) continue;
        // Its two pins to end nodes that pin it back.
        bool linked = node.pins.size() == 2;
        for (const auto& pin : node.pins) {
            const auto* other = pin.node < database.nodes.size() ? &database.nodes[pin.node] : nullptr;
            linked = linked && other && other->kind == formats::TrackNodeKind::end && other->pins.size() == 1 && other->pins[0].node == n;
        }
        check(linked, "vector node " + std::to_string(n) + " pinned to its two ends, they to it");
        const auto& t = n < 4 ? chain : chain2;
        // Walk it: each section's end is the next one's start.
        for (std::size_t k = 0; k < node.sections.size(); ++k) {
            const auto& placement = node.sections[k];
            const auto* section = library.section(placement.section);
            check(section != nullptr, "section " + std::to_string(placement.section) + " is in the route's tsection.dat");
            if (!section) continue;
            const auto end = simulation::evaluate_section(placement, *section, section->length);
            const auto there = global(end);
            glm::dvec3 expected{};
            float expected_heading = end.heading;
            if (k + 1 < node.sections.size()) {
                const auto next = simulation::section_start(node.sections[k + 1]);
                expected = global(next);
                expected_heading = next.heading;
            } else {
                const auto& p = t.points.back();
                expected = {p.x + 7 * 2048.0, p.z, p.y + 9 * 2048.0};
            }
            const double gap = glm::length(there - expected);
            check(gap < 0.01, "node " + std::to_string(n) + " section " + std::to_string(k) + " ends at the next start: " + std::to_string(gap) +
                                  " m");
            check(std::abs(std::remainder(static_cast<double>(end.heading - expected_heading), 2.0 * pi)) < 1e-4,
                  "and heading on at it");
        }
    }
    // The tiles: the sections' tile and place agree with where they are.
    const auto& first = database.nodes[2].sections.front();
    check(first.tile_x == 7 && first.tile_z == 9 && std::abs(first.x - 3.75) < 1e-3 && std::abs(first.z) < 1e-3, "track 1 starts at ZDS's (3.75, 0)");
    bool crossed = false;
    for (const auto& s : database.nodes[2].sections) crossed = crossed || s.tile_z != 9;
    check(crossed, "the line goes over into the next tile row (z past 1024)");

    // The world: a Dyntrack an element in its tile's file.
    std::size_t dyntracks = 0;
    for (const auto& entry : fs::directory_iterator(folder / "WORLD")) {
        const auto tile = formats::load_world_tile(entry.path());
        check(tile.ok(), entry.path().filename().string() + " reads: " + tile.error);
        for (const auto& object : tile.objects) {
            if (object.kind != formats::WorldObjectKind::dynamic_track) continue;
            ++dyntracks;
            for (const auto& s : object.dynamic_track) check(library.section(s.section) != nullptr, "its sections are the route's");
        }
    }
    check(dyntracks == route.tracks[0].size() + route.tracks[1].size(),
          "a Dyntrack an element: " + std::to_string(dyntracks) + " of " + std::to_string(route.tracks[0].size() + route.tracks[1].size()));

    fs::path single_folder;
    // --- a single-track stretch: ZDS's track 2 on track 1's points ---------
    // Twelve 100 m straights north at x 3.75; track 2 the same up to point 5,
    // over to x -3.75 by point 6, back on track 1 by point 10.
    {
        formats::ZdsRoute single;
        single.name = "Single";
        for (int t = 0; t < 2; ++t) {
            for (int i = 0; i < 12; ++i) {
                const auto x = [&](const int p) { return t == 0 || p <= 5 || p >= 10 ? 3.75 : -3.75; };
                formats::ZdsTrackElement e;
                e.begin = {x(i), i * 100.0, 0.0};
                e.end = {x(i + 1), (i + 1) * 100.0, 0.0};
                e.command = "0";
                single.tracks[static_cast<std::size_t>(t)].push_back(e);
            }
        }
        zds::RouteWriteOptions single_options{.routes_folder = routes, .route_id = "ZDS-Single", .name = "Single (ZDS)"};
        const auto single_written = zds::write_route(single, zds::lay_out(single), single_options);
        single_folder = single_written.folder;
        // The converter's mark (convert() writes it): the route may be made again.
        std::ofstream(single_folder / zds::source_file) << "route Single\n";
        check(single_written.error.empty(), "the single-track route written: " + single_written.error);
        auto single_database = formats::parse_track_database(read(single_written.folder / "ZDS-Single.tdb"));
        auto single_library = formats::parse_track_sections(read(single_written.folder / "tsection.dat"));
        // Track 1: end, piece, junction (track 2 leaves at point 5), piece,
        // junction (it joins at point 10), piece, end; track 2's own piece.
        check(single_database.nodes.size() == 9, "eight nodes: " + std::to_string(single_database.nodes.size() - 1));
        std::size_t junctions = 0;
        for (const auto& node : single_database.nodes) junctions += node.kind == formats::TrackNodeKind::junction ? 1 : 0;
        check(junctions == 2, "two junctions: " + std::to_string(junctions));
        simulation::TrackNetwork network(std::move(single_database), std::move(single_library));
        for (const auto& issue : network.issues()) check(false, "network issue at node " + std::to_string(issue.node) + ": " + issue.message);
        // Its main routes keep right-hand running: up the numbers on track 1
        // at the junction where track 2 leaves ...
        simulation::TrackTraveller up(network, 2, 100.0, true);
        const auto up_move = up.move(700.0);
        check(up_move.ok() && up.node() == 4, "up the numbers through the first junction: track 1 (node " + std::to_string(up.node()) + ")");
        // ... down them onto track 2 at the junction where it joins.
        simulation::TrackTraveller down(network, 6, 150.0, false);
        const auto down_move = down.move(300.0);
        check(down_move.ok() && down.node() == 8, "down the numbers through the second junction: track 2 (node " + std::to_string(down.node()) + ")");
        // And from track 2 back onto the single track at the first one.
        simulation::TrackTraveller back(network, 8, 100.0, false);
        const auto back_move = back.move(300.0);
        check(back_move.ok() && back.node() == 2, "track 2 trails onto track 1's piece before (node " + std::to_string(back.node()) + ")");
        // Track 2's shared elements are not drawn twice.
        std::size_t drawn = 0;
        for (const auto& entry : fs::directory_iterator(single_written.folder / "WORLD"))
            for (const auto& object : formats::load_world_tile(entry.path()).objects) drawn += object.kind == formats::WorldObjectKind::dynamic_track ? 1 : 0;
        check(drawn == 12 + 5, "12 pieces of track 1, 5 of track 2's own: " + std::to_string(drawn));
    }

    // --- the place on the MSTS map, the mod, the folders -------------------
    {
        const auto kyiv = zds::msts_tile(50.4501, 30.5234);
        const auto moscow = zds::msts_tile(55.7558, 37.6173);
        const auto prague = zds::msts_tile(50.0755, 14.4378);
        check(kyiv && kyiv->x == -4963 && kyiv->z == 14872, "Kyiv's tile -4963 14872");
        check(moscow && moscow->x == -4723 && moscow->z == 15136, "Moscow's tile -4723 15136");
        check(prague && prague->x == -5559 && prague->z == 14853, "Prague's tile -5559 14853");
        for (const auto& place : zds::places()) {
            const auto tile = zds::msts_tile(place.latitude, place.longitude);
            const auto back = tile ? zds::msts_place(*tile) : std::nullopt;
            check(back && std::abs(back->latitude - place.latitude) < 0.02 && std::abs(back->longitude - place.longitude) < 0.03,
                  std::string(place.key) + "'s tile's centre is the place");
        }
        // South of 40 degrees 44' (the sinusoidal part) and back.
        const auto south = zds::msts_tile(30.0, 31.0);
        const auto south_back = south ? zds::msts_place(*south) : std::nullopt;
        check(south_back && std::abs(south_back->latitude - 30.0) < 0.02, "the sinusoidal part");

        const auto root = fs::temp_directory_path() / "openrts_zds_rts_route_test" / "rts";
        fs::create_directories(root / "ROUTES");
        std::string error;
        check(zds::register_mod(root, error) && zds::register_mod(root, error), "the mod registered twice: " + error);
        const auto ini = read(root / "openrts.ini");
        check(ini.find("[Mods]") != std::string::npos && ini.find("zds_routes") == ini.rfind("zds_routes"), "openrts.ini lists it once: " + ini);
        {
            std::ofstream out(root / "openrts.ini", std::ios::binary);
            out << "[VFS]\r\nHotReload = 1\r\n[Mods]\r\nopenrts_edits\r\n";
        }
        check(zds::register_mod(root, error), "the mod added to a [Mods] there");
        const auto edited = read(root / "openrts.ini");
        check(edited.find("[Mods]\r\nzds_routes\r\nopenrts_edits\r\n") != std::string::npos && edited.find("HotReload = 1") != std::string::npos,
              "first in the mods, the rest kept: " + edited);
        check(zds::mod_routes_folder(root) == root / "MODS_OPENRTS" / "zds_routes" / "ROUTES", "the mod's ROUTES");
        check(zds::existing_route(root / "ROUTES" / "none") == zds::Existing::none, "no folder");
        fs::create_directories(root / "ROUTES" / "Theirs");
        check(zds::existing_route(root / "ROUTES" / "Theirs") == zds::Existing::other, "someone's route is left alone");
        check(zds::existing_route(single_folder) == zds::Existing::converted, "the converter's own route may be made again");
        check(zds::default_route_id("Kyiv Poltava") == "ZDS-Kyiv_Poltava", "the folder name");
    }

    // --- the scenery: .dmd, objects.ref, route1.map, images, shapes --------
    {
        // A square of 2 m lying flat, 1 m up, its texture once over it.
        const auto model = formats::parse_zds_model(R"(New object
TriMesh()
numverts numfaces
   4        2
Mesh vertices:
	0 0 1
	2 0 1
	2 2 1
	0 2 1
end vertices
Mesh faces:
	1 2 3
	1 3 4
end faces
end mesh
New Texture:
numtverts numtvfaces
   4        2
Texture vertices:
	0 0 0
	1 0 0
	1 1 0
	0 1 0
end texture vertices
Texture faces:
	1 2 3
	1 3 4
end texture faces
end of texture
end of file
)");
        check(model.ok() && model.meshes.size() == 1 && model.meshes[0].faces.size() == 2 && model.meshes[0].uv_faces.size() == 2,
              "the .dmd reads: " + model.error);
        if (model.ok()) check(model.meshes[0].faces[0] == std::array<std::uint32_t, 3>{0, 1, 2}, "its faces counted from 0");

        // An animation's frames: the same object twice, its texture given
        // once after the last: one mesh, textured.
        const auto frames = formats::parse_zds_model(R"(New object
TriMesh()
numverts numfaces
   3        1
Mesh vertices:
	0 0 0
	1 0 0
	0 1 0
end vertices
Mesh faces:
	1 2 3
end faces
end mesh
New object
TriMesh()
numverts numfaces
   3        1
Mesh vertices:
	0 0 0
	1 0 0
	0 1 0
end vertices
Mesh faces:
	1 2 3
end faces
end mesh
New Texture:
numtverts numtvfaces
   3        1
Texture vertices:
	0 0 0
	1 0 0
	0 1 0
end texture vertices
Texture faces:
	1 2 3
end texture faces
end of texture
end of file
)");
        check(frames.ok() && frames.meshes.size() == 1 && frames.meshes[0].uv_faces.size() == 1,
              "frames of one geometry: one mesh, with the texture: " + std::to_string(frames.meshes.size()) + " meshes");

        const auto types = formats::parse_zds_object_types(";tracks\n[mipmap]\n[shadow]\n1track\t\\models\\1track.dmd\t\\textures\\track.bmp\n"
                                                           "[smooth]\n[not_shadow]\nhouse\t\\models\\house.dmd\t\\textures\\house.bmp\t\\textures\\house_night.bmp\n"
                                                           "house\t\\models\\house2.dmd\t\\textures\\house.bmp\n");
        const auto* track = types.find("1TRACK");
        const auto* house = types.find("house");
        check(track && !track->smooth && track->shadow && track->textures.size() == 1, "objects.ref: a type and its section flags");
        check(house && house->smooth && !house->shadow && house->model == "\\models\\house2.dmd", "a name given twice: the last");

        // route1.map keeps a name's first 20 characters.
        const auto long_names = formats::parse_zds_object_types("big_st_Boryspil_elevator\t\\models\\e.dmd\t\\textures\\e.tga\n");
        check(long_names.find("big_st_Boryspil_elev") && !long_names.find("big_st_Boryspil_ele") && !long_names.find("big_st_Boryspil_elevX"),
              "a map name cut to 20 characters finds its type");

        // Which way v counts: a BMP's from its bottom, a TGA's (rows from
        // the bottom) from its top, one stored from the top the other way.
        {
            const auto images = fs::temp_directory_path() / "openrts_zds_rts_route_test" / "images";
            fs::create_directories(images);
            const auto header = [&](const char* name, const std::size_t at, const std::initializer_list<unsigned char> bytes) {
                std::string head(26, '\0');
                std::size_t k = at;
                for (const auto b : bytes) head[k++] = static_cast<char>(b);
                std::ofstream(images / name, std::ios::binary) << head;
                return images / name;
            };
            check(zds::zds_v_from_bottom(header("a.bmp", 22, {2, 0, 0, 0})), "BMP of a positive height: v from the bottom");
            check(!zds::zds_v_from_bottom(header("b.bmp", 22, {0xFE, 0xFF, 0xFF, 0xFF})), "BMP of a negative height: v from the top");
            check(!zds::zds_v_from_bottom(header("c.tga", 17, {0x08})), "TGA, rows from the bottom: v from the top");
            check(zds::zds_v_from_bottom(header("d.tga", 17, {0x28})), "TGA, rows from the top: v from the bottom");
        }

        // A lamp where the night image glows: a pole with a lamp head at 8 m.
        {
            check(zds::lamp_like("Foonar_4L") && zds::lamp_like("ST_Light_tower") && !zds::lamp_like("dom1a"), "lamp names");
            formats::ZdsModel pole;
            auto& mesh = pole.meshes.emplace_back();
            mesh.vertices = {{0, 0, 0}, {0.2, 0, 0}, {0, 0.2, 8}, {-0.3, 1.0, 8}, {0.3, 1.0, 8}, {0, 1.3, 8}};
            mesh.faces = {{0, 1, 2}, {3, 4, 5}};
            mesh.uvs = {{0.25, 0.25}, {0.75, 0.75}};
            mesh.uv_faces = {{0, 0, 0}, {1, 1, 1}};
            formats::PngImage night{2, 2, std::vector<std::uint8_t>(16, 0)};
            for (std::size_t c = 0; c < 3; ++c) night.pixels[(1 * 2 + 1) * 4 + c] = 250; // the bottom right texel lit
            const auto lamps = zds::find_lamps(pole, night, false);
            check(lamps.size() == 1, "one lamp: " + std::to_string(lamps.size()));
            if (!lamps.empty()) {
                const auto& l = lamps[0];
                check(near(l.position[1], 7.85, 0.01) && near(l.position[2], 1.1, 0.01) && near(l.points_to[1], 0.0, 0.01),
                      "the lamp at its head (MSTS axes), lighting the ground below");
            }
            check(zds::find_lamps(pole, night, true).empty(), "v the other way: the pole's dark texel, no lamp");
        }

        const auto map = formats::parse_zds_map(";Name,X,Y,Z,AngleX,AngleY,AngleZ\n1track,3.75,100,-0.5,0.15,0,-8.6;\n\nbad,line;\n");
        check(map.ok() && map.objects.size() == 1 && map.warnings.size() == 1, "route1.map: one object, one line skipped");
        if (!map.objects.empty())
            check(map.objects[0].name == "1track" && near(map.objects[0].position.y, 100.0) && near(map.objects[0].angle_z, -8.6),
                  "its place and heading");

        // A 2 x 2 BMP of 24 bits (rows bottom up) and a TGA of 32 (RLE).
        std::string bmp = "BM";
        const auto u32 = [](std::string& s, std::uint32_t v) {
            for (int k = 0; k < 4; ++k) s.push_back(static_cast<char>((v >> (8 * k)) & 0xFFu));
        };
        const auto u16 = [](std::string& s, std::uint32_t v) {
            s.push_back(static_cast<char>(v & 0xFFu));
            s.push_back(static_cast<char>((v >> 8) & 0xFFu));
        };
        u32(bmp, 54 + 16);
        u32(bmp, 0);
        u32(bmp, 54);
        u32(bmp, 40);
        u32(bmp, 2);
        u32(bmp, 2);
        u16(bmp, 1);
        u16(bmp, 24);
        for (int k = 0; k < 6; ++k) u32(bmp, 0);
        // The bottom row: blue, green; the top row: red, white (B G R, 2 bytes of padding).
        const unsigned char rows[] = {255, 0, 0, 0, 255, 0, 0, 0, 0, 0, 255, 255, 255, 255, 0, 0};
        bmp.append(reinterpret_cast<const char*>(rows), sizeof rows);
        const auto decoded_bmp = formats::decode_bmp(bmp);
        check(decoded_bmp.ok() && decoded_bmp.image->width == 2, "the BMP reads: " + decoded_bmp.error);
        if (decoded_bmp.ok()) {
            const auto& p = decoded_bmp.image->pixels;
            check(p[0] == 255 && p[1] == 0 && p[2] == 0 && p[3] == 255, "its top left texel red (rows turned top down)");
            check(p[8] == 0 && p[9] == 0 && p[10] == 255, "its bottom left blue");
        }
        std::string tga(18, '\0');
        tga[2] = 10; // RLE true colour
        tga[12] = 2;
        tga[14] = 2;
        tga[16] = 32;
        tga[17] = 0x28; // top left origin, 8 alpha bits
        tga += static_cast<char>(0x83);                     // 4 texels of one colour
        tga += std::string{'\x10', '\x20', '\x30', '\x00'}; // B G R A: clear
        const auto decoded_tga = formats::decode_tga(tga);
        check(decoded_tga.ok() && decoded_tga.image->pixels.size() == 16 && decoded_tga.image->pixels[0] == 0x30 && decoded_tga.image->pixels[3] == 0,
              "the TGA reads, RLE and its alpha: " + decoded_tga.error);

        // The square as a shape, packed and as UTF-16; read back by openRTS.
        const auto shapes = fs::temp_directory_path() / "openrts_zds_rts_route_test" / "SHAPES";
        for (const bool packed : {true, false}) {
            zds::ShapeOptions options{.image = "square.ace", .alpha = zds::TextureAlpha::cutout};
            options.packed = packed;
            const auto name = std::string(packed ? "square_packed" : "square_text");
            const auto written = zds::write_shape(model, options, shapes, name);
            check(written.ok() && written.triangles == 2, name + " written: " + written.error);
            const auto body = formats::load_binary_shape_body(shapes / (name + ".s"));
            check(body.error.empty() && body.body.has_value(), name + " reads: " + body.error);
            if (!body.body) continue;
            const auto shape = formats::parse_binary_shape_model(*body.body);
            check(shape.error.empty() && shape.indices.size() == 6 && shape.images.size() == 1, name + " parses: " + shape.error);
            if (shape.indices.size() != 6 || shape.vertices.empty()) continue;
            // MSTS's axes: the square 1 m up (y), its front facing up: the
            // first triangle's cross(b - a, c - a) is +y, as MSTS's faces
            // (Kuban_RTS's rozklad.s).
            const auto at = [&](std::size_t k) {
                const auto& v = shape.vertices[shape.indices[k]].position;
                return glm::dvec3{v[0], v[1], v[2]};
            };
            check(near(at(0).y, 1.0) && near(at(1).y, 1.0), name + ": ZDS's z up is MSTS's y");
            const auto normal = glm::cross(at(1) - at(0), at(2) - at(0));
            check(normal.y > 0.0, name + ": the front faces up as in ZDS");
            check(shape.primitive_states.size() == 1 && shape.primitive_states[0].alpha_test_mode != 0, name + ": a cut-out image alpha-tested");
        }
    }

    // The route file and the paths.
    const auto definition = formats::parse_route_definition(read(folder / "ZDS-Test.trk"));
    check(definition.ok() && definition.route_id == "ZDS-Test" && definition.electrified && definition.start.has_value(),
          "the route file reads: " + definition.error);
    check(definition.mounted_routes == std::vector<std::string>{"ZDS_General"}, "it mounts the game's content (ORTSAddMountRoutePath)");
    for (const char* name : {"ZDS-Test_1.pat", "ZDS-Test_2.pat"}) {
        const auto path = formats::parse_train_path(read(folder / "PATHS" / name));
        check(path.ok() && path.points.size() == 2, std::string(name) + " reads: " + path.error);
    }

    // --- the track's items: signals, speed limits, platforms --------------
    // Two tracks of 12 elements of 100 m, single-track at both ends (track
    // 2 its own from point 5 to 10, 7.5 m to the left), as the Single route.
    {
        formats::ZdsRoute items;
        items.name = "Items";
        for (int t = 0; t < 2; ++t) {
            for (int i = 0; i < 12; ++i) {
                const auto x = [&](const int p) { return t == 0 || p <= 5 || p >= 10 ? 3.75 : -3.75; };
                formats::ZdsTrackElement e;
                e.begin = {x(i), i * 100.0, 0.0};
                e.end = {x(i + 1), (i + 1) * 100.0, 0.0};
                e.command = "0";
                items.tracks[static_cast<std::size_t>(t)].push_back(e);
            }
        }
        // A block signal on track 1 at point 3 (ZDS's model of it 5 m on,
        // 3 m to the right: it stands there), a home signal on track 2's own
        // run at point 7 (its trains come in at the element's end, 800 m).
        items.signals[0].push_back({.element = 3, .type = "ab_line", .liter = "1"});
        items.signals[1].push_back({.element = 7, .type = "ab_entr", .liter = "Н"});
        // Track 1: 60 km/h to point 5, 80 on; track 2 (from the far end):
        // 50 over its own run's 8 .. 6, 70 from 5 to the start.
        items.speeds[0] = {{.from = 0, .to = 5, .kmh = 60.0}, {.from = 6, .to = 11, .kmh = 80.0}};
        items.speeds[1] = {{.from = 8, .to = 6, .kmh = 50.0}, {.from = 5, .to = 0, .kmh = 70.0}};
        items.stations.push_back({.name = "Станция", .forward = 3, .backward = 7});
        const std::vector<zds::SceneryPlacement> scenery{
            {.shape = "signal_line.s", .position = {6.75, 0.0, 305.0}, .source = "signal_line", .caption = "1"},
            {.shape = "tree.s", .position = {-20.0, 0.0, 300.0}, .source = "tree"},
        };
        zds::SignalSet set;
        set.styles.emplace("main", zds::SignalStyle{.shape = "T_Signal_Head_YGR-new.s", .sub_objects = 1, .heads = {{0, "T_Head_YGR-new"}}, .side = 3.1});
        zds::RouteWriteOptions item_options{.routes_folder = routes, .route_id = "ZDS-Items", .name = "Items (ZDS)"};
        item_options.origin_tile_x = 0;
        item_options.origin_tile_z = 0;
        item_options.scenery = &scenery;
        item_options.signals = &set;
        const auto item_written = zds::write_route(items, zds::lay_out(items), item_options);
        check(item_written.error.empty(), "the route with items written: " + item_written.error);
        check(item_written.signals == 2 && item_written.signals_at_models == 1, "two signals, one at ZDS's model of it");
        check(item_written.speed_posts == 4 && item_written.platforms == 2, "four speed limits, two platforms");
        auto database = formats::parse_track_database(read(item_written.folder / "ZDS-Items.tdb"));
        auto library = formats::parse_track_sections(read(item_written.folder / "tsection.dat"));
        check(database.items.size() == 10, "ten track items: " + std::to_string(database.items.size()));
        std::size_t signal_items = 0, along = 0, against = 0, platform_items = 0;
        for (const auto& item : database.items) {
            if (item.kind == formats::TrackItemKind::signal) {
                ++signal_items;
                (item.signal_direction == 0 ? along : against) += 1;
                check(item.name == "T_Head_YGR-new", "the signal item's type");
            }
            if (item.kind == formats::TrackItemKind::platform) {
                ++platform_items;
                check(item.station == "Станция", "the platform's station: " + item.station);
            }
        }
        check(signal_items == 2 && along == 1 && against == 1, "a signal for each track's way");
        check(platform_items == 4, "two platforms of two items");
        simulation::TrackNetwork network(std::move(database), std::move(library));
        // Each item on a node, the signal moved to ZDS's model (5 m on).
        const auto& db = network.database();
        for (std::uint32_t n = 1; n < network.node_count(); ++n) {
            const auto* node = network.node(n);
            if (!node) continue;
            for (const auto& entry : node->items)
                if (db.items[entry.item].kind == formats::TrackItemKind::signal && db.items[entry.item].signal_direction == 0)
                    check(std::abs(entry.offset - 305.0) < 0.01, "track 1's signal at ZDS's model: " + std::to_string(entry.offset));
        }
        // The limits as a train meets them: track 1's trains up the node,
        // track 2's down it.
        simulation::SpeedLimits limits(network, 0.0f);
        // (The nodes run up the elements' numbers: north, +z.)
        const auto kmh = [&](const double x, const double z, const bool forward) {
            const auto at = network.locate({.tile_x = 0, .tile_z = 0, .x = x, .y = 0.0, .z = z}, 2.0);
            if (!at) return -1.0f;
            return limits.limit_at(at->node, at->offset, forward, simulation::TrainCategory::other) * 3.6f;
        };
        check(std::abs(kmh(3.75, 350.0, true) - 60.0f) < 0.5f, "track 1 at 350 m: 60 km/h, " + std::to_string(kmh(3.75, 350.0, true)));
        check(std::abs(kmh(3.75, 850.0, true) - 80.0f) < 0.5f, "track 1 at 850 m: 80 km/h, " + std::to_string(kmh(3.75, 850.0, true)));
        check(std::abs(kmh(-3.75, 750.0, false) - 50.0f) < 0.5f, "track 2 at 750 m: 50 km/h, " + std::to_string(kmh(-3.75, 750.0, false)));
        // (At 550 m track 2 crosses from 3.75 m to -3.75 m: x 0.)
        check(std::abs(kmh(0.0, 550.0, false) - 70.0f) < 0.5f, "track 2 at 550 m: 70 km/h, " + std::to_string(kmh(0.0, 550.0, false)));
        // The liters in the route database; ZDS's model left out, the tree kept.
        const auto names = formats::parse_route_database(read(item_written.folder / "ZDS-Items.rtsdb"));
        check(names.signal_units.size() == 2 && names.signal_units[0].name == "1" && names.signal_units[1].name == "Н",
              "the liters in the route database");
        std::size_t signal_objects = 0, models = 0, trees = 0;
        for (const auto& entry : fs::directory_iterator(item_written.folder / "WORLD")) {
            for (const auto& object : formats::load_world_tile(entry.path()).objects) {
                const auto file = object.shape_file.filename().string();
                if (object.kind == formats::WorldObjectKind::signal) ++signal_objects;
                if (file == "signal_line.s") ++models;
                if (file == "tree.s") ++trees;
            }
        }
        check(signal_objects == 2 && models == 0 && trees == 1, "two signal objects; ZDS's signal model left out, the tree kept");
    }

    // --- ZDS's own signal models lit by their configs ---------------------
    // A made-up config in ZDS's format (docs.zdsimulator.com/routes/signals):
    // three lenses, flag 4 swapping red and green, an offset.
    {
        const auto configs_folder = routes.parent_path() / "signals";
        fs::create_directories(configs_folder);
        std::ofstream(configs_folder / "signal_line.ini") << "; test\n"
                                                             "lens.y1=0 0 5.4 yellow\nlens.r=0 0 4.8 red\nlens.g=0 0 5.1 green\n"
                                                             "lens.r4=0 0 5.1 red\nlens.g4=0.1 -0.05 4.8 green 0.5\n"
                                                             "aspect.off=\naspect.red=r\naspect.yellow=y1\naspect.green=g\n"
                                                             "aspect.red[4]=r4\naspect.green[4]=g4 y1\naspect.green_clear[4]=g4\n"
                                                             "offset=0 -1 0 0\n";
        formats::ZdsRoute zds;
        zds.tracks[0].resize(12);
        zds.signals[0].push_back({.element = 3, .type = "ab_line", .liter = "6"});
        zds.signals[0].push_back({.element = 5, .type = "ab_line", .liter = "4", .flag = "4"});
        // A home signal before a crossover (100 km/h, then 40 over the
        // elements 8 and 9): two yellows.
        zds.signals[0].push_back({.element = 7, .type = "ab_entr", .liter = "Ч"});
        zds.speeds[0] = {{.from = 0, .to = 7, .kmh = 100.0}, {.from = 8, .to = 9, .kmh = 40.0}, {.from = 10, .to = 11, .kmh = 100.0}};
        zds.signals[1].push_back({.element = 7, .type = "ab_exit", .liter = "Н1"}); // signal_exit: no config here
        const auto records = zds::signal_records(zds);
        check(records.contains("signal_line") && records.contains("signal_enter") && records.contains("signal_pred") && records.contains("signal_exit"),
              "the default records");
        std::filesystem::copy_file(configs_folder / "signal_line.ini", configs_folder / "signal_enter.ini", fs::copy_options::overwrite_existing);
        std::vector<std::string> notes;
        const auto set = zds::zds_signal_set(zds, {{"signal_line", "signal_line.s"}, {"signal_enter", "signal_enter.s"}, {"signal_exit", "signal_exit.s"}},
                                             {{"signal_line", configs_folder / "signal_line.ini"}, {"signal_enter", configs_folder / "signal_enter.ini"}},
                                             {}, notes);
        check(set.ok() && set.zds() && set.zds_styles.size() == 3, "three kinds: signal_line with no flag and with flag 4, signal_enter");
        check(!notes.empty(), "the exit signal with no config is left out (noted)");
        const auto* home = set.style_of(zds.signals[0][2]);
        check(home && home->heads.front().second.ends_with("_D"), "the home signal before the crossover: its two-yellow kind");
        const auto* plain = set.style_of(zds.signals[0][0]);
        const auto* four = set.style_of(zds.signals[0][1]);
        check(plain && four && plain->shape == "signal_line.s" && plain->side == 2.5 && std::abs(plain->offset_y + 1.0) < 1e-9,
              "the model, 2.5 m to the right, the config's offset");
        check(!set.style_of(zds.signals[1][0]), "no style for the exit signal");
        const auto config = formats::parse_signal_config(set.sigcfg);
        check(config.ok(), "the sigcfg reads: " + config.error);
        const auto* type = four ? config.find_type(four->heads.front().second) : nullptr;
        check(type && type->draw_states.size() == 8, "the flag-4 type with eight draw states");
        if (type) {
            // Red is r4 (5.1 up); the green before a green (4) g4 alone, at
            // (-X, Z, -Y): (-0.1, 4.8, 0.05), a lens of half the size.
            const auto lit = [&](const std::uint32_t state) {
                std::vector<const formats::SignalLight*> out;
                for (const auto& s : type->draw_states)
                    if (s.index == state)
                        for (const auto& d : s.lights)
                            for (const auto& l : type->lights)
                                if (l.index == d.light) out.push_back(&l);
                return out;
            };
            const auto red = lit(0), green = lit(2), clear = lit(4);
            check(red.size() == 1 && red[0]->colour == "Red Light" && std::abs(red[0]->position[1] - 5.1f) < 1e-4f, "flag 4: red is r4");
            check(green.size() == 2, "flag 4: green before a yellow is green and yellow");
            check(clear.size() == 1 && clear[0]->colour == "Green Light" && std::abs(clear[0]->position[0] + 0.1f) < 1e-4f &&
                      std::abs(clear[0]->position[2] - 0.05f) < 1e-4f && std::abs(clear[0]->radius - 0.06f) < 1e-4f,
                  "flag 4: green before a green is g4 alone, at (-X, Z, -Y)");
            check(lit(3).empty(), "dark lights nothing");
        }
        const auto scripts = formats::compile_signal_scripts(set.sigscr, &config);
        // The scenery's signal models lit closed: a type a record with a config.
        check(set.closed_types.size() == 2 && set.closed_types.contains("signal_line") && set.closed_types.contains("signal_enter"),
              "a closed kind for each model with a config");
        const auto* closed = config.find_type(set.closed_types.count("signal_line") ? set.closed_types.at("signal_line") : std::string{});
        check(closed && closed->draw_states.size() == 1 && closed->lights.size() == 1 && closed->lights[0].colour == "Red Light",
              "the closed kind lights the red lens");
        check(scripts.scripts.size() == 5 && scripts.messages.empty(),
              "the scripts compile: " + std::to_string(scripts.scripts.size()) + (scripts.messages.empty() ? "" : ", " + scripts.messages.front()));
    }

    // The electrification on its own: track 1 300 elements of 100 m, no
    // wire on its first three, 25 kV, a neutral section of three, 25 kV, no
    // wire on its last five; track 2 25 kV all along.
    {
        zds::ElectrificationInput input;
        for (std::size_t t = 0; t < 2; ++t) {
            zds::NodeElements node{.node = static_cast<std::uint32_t>(t + 1), .track = t, .length = 30000.0};
            for (int e = 0; e < 300; ++e) {
                const bool dead = t == 0 && (e < 3 || (e >= 150 && e < 153) || e >= 295);
                input.voltage[t].push_back(dead ? 0 : 25);
                input.along[t].push_back(e * 100.0);
                input.at[t].push_back({t == 0 ? 3.75 : -3.75, 0.0, e * 100.0});
                input.ordinate[t].push_back(100000 + e * 100);
                node.elements.push_back({.index = static_cast<std::size_t>(e), .offset = e * 100.0, .length = 100.0});
            }
            input.along[t].push_back(30000.0);
            input.nodes.push_back(node);
        }
        input.stations.push_back({"Середина", {75, 75}});
        const auto made = zds::make_electrification(input);
        const auto types = formats::parse_electric_types(made.types);
        const auto electro = formats::parse_electro_database(made.database);
        check(types.ok() && electro.ok() && made.ac && !made.dc, "AC: it reads: " + types.error + electro.error);
        check(made.sections == 2 && electro.sections.size() == 2 && types.substations.size() == 2,
              "two sections either side of the neutral one: " + std::to_string(made.sections));
        if (types.substations.size() == 2)
            check(types.substations[0].name == "ТП Середина" && types.substations[1].name == "ТП 122 км" && types.substations[0].voltage == 27500.0f,
                  "substations at the station near the middle, else by the picket: " + types.substations[0].name + ", " + types.substations[1].name);
        const formats::NodeElectrification* one = nullptr;
        const formats::NodeElectrification* two = nullptr;
        for (const auto& node : electro.nodes) (node.node == 1 ? one : two) = &node;
        const auto piece = [](const formats::NodeElectrification* node, const std::size_t i, const std::uint32_t section, const double start) {
            return node && i < node->electricity.size() && node->electricity[i].section == section && near(node->electricity[i].start, start, 0.01);
        };
        check(one && one->electricity.size() == 5 && piece(one, 0, 0, 0.0) && piece(one, 1, 1, 300.0) && piece(one, 2, 0, 15000.0) &&
                  piece(one, 3, 2, 15300.0) && piece(one, 4, 0, 29500.0),
              "track 1: no wire, section 1, the neutral section, section 2, no wire");
        check(one && one->catenary.size() == 1 && near(one->catenary[0].start, 300.0, 0.01) && near(one->catenary[0].length, 29200.0, 0.01),
              "track 1's wire from 300 m to 29.5 km, over the neutral section");
        check(two && two->electricity.size() == 2 && piece(two, 0, 1, 0.0) && piece(two, 1, 2, 15200.0),
              "track 2 in track 1's sections, cut by the neutral section");
        check(two && two->catenary.size() == 1 && two->catenary[0].start <= 0.0f && two->catenary[0].length < 0.0f, "track 2's wire over the whole node");
    }
    // A docking line: 10 km of 25 kV, then 50 km of 3 kV in three sections.
    {
        zds::ElectrificationInput input;
        zds::NodeElements node{.node = 1, .track = 0, .length = 60000.0};
        for (int e = 0; e < 600; ++e) {
            input.voltage[0].push_back(e < 100 ? 25 : -3);
            input.along[0].push_back(e * 100.0);
            input.at[0].push_back({0.0, 0.0, e * 100.0});
            input.ordinate[0].push_back(e * 100);
            node.elements.push_back({.index = static_cast<std::size_t>(e), .offset = e * 100.0, .length = 100.0});
        }
        input.along[0].push_back(60000.0);
        input.nodes.push_back(node);
        const auto made = zds::make_electrification(input);
        const auto types = formats::parse_electric_types(made.types);
        const auto electro = formats::parse_electro_database(made.database);
        check(types.ok() && electro.ok() && made.ac && made.dc && types.supply_types.size() == 2 && types.catenary_types.size() == 2,
              "AC and DC: both kinds");
        check(made.sections == 4 && types.substations.size() == 4 && types.substations[0].electro_type == 1 && types.substations[1].electro_type == 2 &&
                  types.substations[1].voltage == 3300.0f,
              "an AC section, the DC in three: " + std::to_string(made.sections));
        check(electro.nodes.size() == 1 && electro.nodes[0].catenary.size() == 2 && electro.nodes[0].catenary[0].type == 1 &&
                  electro.nodes[0].catenary[1].type == 2 && near(electro.nodes[0].catenary[1].start, 10000.0, 0.01) &&
                  near(electro.nodes[0].catenary[1].length, 50000.0, 0.01),
              "the AC wire, then the DC one");
    }
    // Made again: the converter's old files it no longer makes removed, the
    // player's kept (his path, his electrification as he left it).
    {
        const auto base = fs::temp_directory_path() / "openrts_zds_rts_route_test" / "again";
        const auto zds_folder = base / "zds" / "Again";
        fs::create_directories(zds_folder);
        const auto write = [](const fs::path& file, const std::string& text) {
            std::ofstream out(file, std::ios::binary);
            out << text;
        };
        for (int t = 0; t < 2; ++t) {
            std::string text;
            char element[160];
            const double x = t == 0 ? 3.75 : -3.75;
            for (int i = 0; i < 30; ++i) {
                std::snprintf(element, sizeof element, "%.2f,%d,0,%.2f,%d,0,%d,%d,0,25,%d;\n", x, i * 100, x, (i + 1) * 100, i == 0 ? -1 : i,
                              i == 29 ? -2 : i + 2, 100000 + i * 100);
                text += element;
            }
            write(zds_folder / (t == 0 ? "route1.trk" : "route2.trk"), text);
        }
        write(zds_folder / "start_kilometers_Russian.dat", "Станция 15 15\n");
        zds::ConvertRequest request;
        request.source = {.name = "Again", .folder = zds_folder};
        request.routes_folder = base / "ROUTES";
        fs::create_directories(request.routes_folder);
        request.route_id = "ZDS-Again";
        request.name = "Again (ZDS)";
        request.steam_build = "1";
        request.scenery = false;
        request.signals = false;
        request.shared_library = false;
        const auto route_folder = request.routes_folder / "ZDS-Again";
        const auto made = zds::convert(request);
        check(made.ok() && !made.replaced, "made: " + made.error);
        check(fs::exists(route_folder / zds::files_list) && fs::exists(route_folder / "ZDS-Again.electrodb") && made.substations == 1 && made.ac,
              "its list of files and its electrification");
        write(route_folder / "PATHS" / "mine.pat", "the player's");
        {
            std::ofstream out(route_folder / "ZDS-Again.electrodb", std::ios::binary | std::ios::app);
            out << " ";
        }
        write(route_folder / "WORLD" / "w+000000+000000.w", "an old place's");
        {
            std::ofstream list(route_folder / zds::files_list, std::ios::binary | std::ios::app);
            list << "WORLD/w+000000+000000.w\n";
        }
        const auto edited = read(route_folder / "ZDS-Again.electrodb");
        const auto second = zds::convert(request);
        check(second.ok() && second.replaced, "made again: " + second.error);
        check(fs::exists(route_folder / "PATHS" / "mine.pat") &&
                  std::find(second.kept_files.begin(), second.kept_files.end(), "PATHS/mine.pat") != second.kept_files.end(),
              "the player's path kept");
        check(!fs::exists(route_folder / "WORLD" / "w+000000+000000.w") && second.removed_files == 1,
              "the old world file of its list removed: " + std::to_string(second.removed_files));
        check(second.own_electrification && second.substations == 0 && read(route_folder / "ZDS-Again.electrodb") == edited &&
                  fs::exists(route_folder / "ZDS-Again.electrotype"),
              "the electrification the player changed kept as it is, its pair too, none made");
        check(fs::exists(route_folder / "ZDS-Again.tdb") && fs::exists(route_folder / "ZDS-Again.trk"), "the route's own files there");
        check(!second.own_electrification_moved, "the same track database: the player's electrification still on its track");
        // A route made before the list: its world files all the converter's,
        // an electrification there the player's; its track database another
        // (laid otherwise then): told.
        fs::remove(route_folder / zds::files_list);
        write(route_folder / "WORLD" / "w+000001+000001.w", "an older place's");
        {
            std::ofstream out(route_folder / "ZDS-Again.tdb", std::ios::binary | std::ios::app);
            out << " ";
        }
        const auto third = zds::convert(request);
        check(third.ok() && !fs::exists(route_folder / "WORLD" / "w+000001+000001.w") && fs::exists(route_folder / "PATHS" / "mine.pat") &&
                  third.own_electrification,
              "without the list: an old world file removed, the player's files kept");
        check(third.own_electrification_moved, "another track database under the player's electrification: told");
        fs::remove_all(base, ec);
    }

    if (failures) {
        std::cerr << failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "zds rts route: all checks passed (" << written.sections << " sections, " << written.objects << " objects)\n";
    return 0;
}
