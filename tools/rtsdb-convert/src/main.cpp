// openrts-rtsdb-convert: rebuild the route's SignalUnits from its TDB,
// retaining the names and settings already present in the RTSDB.
//
//   openrts-rtsdb-convert <route-folder> [--out <file>] [--dry-run]
//
// Signal names are not present in TDB/RDB. A new SignalUnit therefore has
// no guessed name; exact-position matches inherit the existing RTSDB entry.

#include <algorithm>
#include <cctype>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <openrts/formats/route_database.hpp>
#include <openrts/formats/route_world.hpp>
#include <openrts/formats/track_database.hpp>

namespace fs = std::filesystem;
using namespace openrts::formats;

namespace {

std::string read_file(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return {};
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

bool write_file(const fs::path& path, const std::string& bytes) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    return static_cast<bool>(out);
}

std::string lower(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text;
}

std::optional<fs::path> find_file(const fs::path& folder, const std::string& stem, const std::string& extension) {
    const auto preferred = folder / (stem + extension);
    std::error_code ec;
    if (fs::is_regular_file(preferred, ec)) return preferred;
    std::optional<fs::path> found;
    for (const auto& entry : fs::directory_iterator(folder, ec)) {
        if (ec || !entry.is_regular_file(ec)) continue;
        const auto name = lower(entry.path().filename().string());
        if (name.size() < extension.size() || name.substr(name.size() - extension.size()) != extension) continue;
        if (found) return std::nullopt; // ambiguous: do not guess between route files
        found = entry.path();
    }
    return found;
}

bool same_place(const RoutePosition& a, const RoutePosition& b) {
    return a.tile_x == b.tile_x && a.tile_z == b.tile_z
        && std::abs(a.x - b.x) <= 0.2
        && std::abs(a.y - b.y) <= 0.2
        && std::abs(a.z - b.z) <= 0.2;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::cerr << "usage: openrts-rtsdb-convert <route-folder> [--out <file>] [--dry-run]\n";
        return 64;
    }

    const fs::path folder = fs::u8path(argv[1]);
    fs::path output;
    bool dry_run = false;
    for (int i = 2; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--dry-run") {
            dry_run = true;
        } else if (arg == "--out" && i + 1 < argc) {
            output = fs::u8path(argv[++i]);
        } else {
            std::cerr << "unknown or incomplete argument: " << arg << '\n';
            return 64;
        }
    }

    std::error_code ec;
    if (!fs::is_directory(folder, ec)) {
        std::cerr << "not a route folder: " << folder.string() << '\n';
        return 2;
    }

    std::string route_id = folder.filename().string();
    if (const auto trk = find_file(folder, route_id, ".trk")) {
        const auto bytes = read_file(*trk);
        if (bytes.empty()) {
            std::cerr << "cannot read " << trk->string() << '\n';
            return 1;
        }
        const auto definition = parse_route_definition(bytes);
        if (!definition.ok()) {
            std::cerr << "cannot parse route definition: " << definition.error << '\n';
            return 1;
        }
        if (!definition.route_id.empty()) route_id = definition.route_id;
    }

    const auto tdb_file = find_file(folder, route_id, ".tdb");
    if (!tdb_file) {
        std::cerr << "cannot identify one .tdb for route id \"" << route_id << "\"\n";
        return 1;
    }
    const auto tdb_bytes = read_file(*tdb_file);
    if (tdb_bytes.empty()) {
        std::cerr << "cannot read " << tdb_file->string() << '\n';
        return 1;
    }
    const auto tdb = parse_track_database(tdb_bytes);
    if (!tdb.ok()) {
        std::cerr << "TDB parse failed: " << tdb.error << '\n';
        return 1;
    }

    const auto existing_file = find_file(folder, route_id, ".rtsdb");
    std::string original;
    RouteDatabase previous;
    if (existing_file) {
        original = read_file(*existing_file);
        if (original.empty()) {
            std::cerr << "cannot read " << existing_file->string() << '\n';
            return 1;
        }
        previous = parse_route_database(original);
        if (!previous.ok()) {
            std::cerr << "RTSDB parse failed: " << previous.error << '\n';
            return 1;
        }
    }

    std::vector<std::uint32_t> signal_items;
    for (std::uint32_t i = 0; i < tdb.items.size(); ++i) {
        const auto& item = tdb.items[i];
        if (item.kind == TrackItemKind::signal && item.has_position)
            signal_items.push_back(i);
    }

    // RTS associates each old SignalUnit with the first still-unassigned
    // TDB SignalItem on the same tile and within 0.2 m in x/y/z.
    std::vector<bool> item_used(signal_items.size(), false);
    std::vector<std::optional<std::size_t>> old_for_item(signal_items.size());
    std::vector<bool> old_used(previous.signal_units.size(), false);
    std::size_t matched = 0;
    for (std::size_t u = 0; u < previous.signal_units.size(); ++u) {
        for (std::size_t k = 0; k < signal_items.size(); ++k) {
            if (item_used[k]) continue;
            const auto& item = tdb.items[signal_items[k]];
            const RoutePosition position{item.tile_x, item.tile_z, item.x, item.y, item.z};
            if (!same_place(position, previous.signal_units[u].position)) continue;
            item_used[k] = true;
            old_used[u] = true;
            old_for_item[k] = u;
            ++matched;
            break;
        }
    }

    RouteDatabase rebuilt = previous;
    rebuilt.signal_units.clear();
    rebuilt.signal_units.reserve(signal_items.size() + previous.signal_units.size() - matched);
    std::size_t new_units = 0;
    for (std::size_t k = 0; k < signal_items.size(); ++k) {
        const auto& item = tdb.items[signal_items[k]];
        const RoutePosition position{item.tile_x, item.tile_z, item.x, item.y, item.z};
        if (old_for_item[k]) {
            auto unit = previous.signal_units[*old_for_item[k]];
            unit.position = position;
            rebuilt.signal_units.push_back(std::move(unit));
        } else {
            // No name/type is fabricated: TDB's TrSignalType is a signal
            // configuration type, not the dispatcher liter/name.
            rebuilt.signal_units.push_back({.position = position, .items = 1, .default_aspect = "STOP"});
            ++new_units;
        }
    }

    std::size_t retained_unmatched = 0;
    for (std::size_t u = 0; u < previous.signal_units.size(); ++u) {
        if (old_used[u]) continue;
        rebuilt.signal_units.push_back(previous.signal_units[u]);
        ++retained_unmatched;
    }

    std::string error;
    const auto bytes = write_route_database(original, rebuilt, error);
    if (!error.empty() || bytes.empty()) {
        std::cerr << "cannot write RTSDB: " << (error.empty() ? "empty output" : error) << '\n';
        return 1;
    }

    if (output.empty()) output = existing_file.value_or(folder / (route_id + ".rtsdb"));
    const auto rdb = find_file(folder, route_id, ".rdb");

    // Crossing geometry and rail/road TrItem references live in WORLD .w
    // files, not in RTSDB. Inspect them without relocating or rewriting them.
    std::size_t world_tiles = 0;
    std::size_t world_crossings = 0;
    std::size_t crossing_rail_refs = 0;
    std::size_t crossing_road_refs = 0;
    std::size_t bad_crossing_rail_refs = 0;
    std::error_code world_ec;
    for (fs::recursive_directory_iterator it(folder, world_ec), end; it != end && !world_ec; it.increment(world_ec)) {
        if (!it->is_regular_file(world_ec)) continue;
        if (lower(it->path().extension().string()) != ".w") continue;
        const auto world_bytes = read_file(it->path());
        if (world_bytes.empty()) continue;
        const auto tile = parse_world_tile(world_bytes, it->path().filename().string());
        if (!tile.ok()) {
            std::cerr << "warning: cannot parse world tile " << it->path().string()
                      << ": " << tile.error << '\n';
            continue;
        }
        ++world_tiles;
        for (const auto& object : tile.objects) {
            if (object.kind != WorldObjectKind::level_crossing) continue;
            ++world_crossings;
            crossing_rail_refs += object.rail_items.size();
            crossing_road_refs += object.road_items.size();
            for (const auto item_id : object.rail_items) {
                if (item_id >= tdb.items.size() || tdb.items[item_id].kind == TrackItemKind::empty)
                    ++bad_crossing_rail_refs;
            }
        }
    }

    // НАБ wiring is route metadata. Preserve it exactly; report incomplete
    // references instead of guessing station names, signal names or circuits.
    std::size_t incomplete_nab_detectors = 0;
    std::size_t unresolved_nab_signals = 0;
    for (const auto& direction : previous.nab_directions) {
        if (direction.first_circuit == 0xFFFFFFFFu || direction.second_circuit == 0xFFFFFFFFu ||
            direction.first_circuit >= tdb.items.size() || direction.second_circuit >= tdb.items.size())
            ++incomplete_nab_detectors;
        const auto has_signal = [&](const std::string& name) {
            return name.empty() || std::any_of(previous.signal_units.begin(), previous.signal_units.end(),
                [&](const RouteSignalUnit& unit) { return unit.name == name; });
        };
        if (!has_signal(direction.entry_signal) || !has_signal(direction.exit_signal))
            ++unresolved_nab_signals;
    }

    std::size_t tdb_crossing_items = 0;
    for (const auto& item : tdb.items)
        if (item.kind == TrackItemKind::level_crossing) ++tdb_crossing_items;

    std::cout << "route: " << route_id << '\n'
              << "TDB: " << tdb_file->string() << '\n'
              << "RDB: " << (rdb ? rdb->string() : "not found (not used for rail signal units)") << '\n'
              << "RTSDB: " << output.string() << '\n'
              << "TDB SignalItems: " << signal_items.size() << '\n'
              << "matched and retained existing names/settings: " << matched << '\n'
              << "new unnamed SignalUnits: " << new_units << '\n'
              << "unmatched old SignalUnits retained: " << retained_unmatched << '\n'
              << "RTSDB block-system records preserved: " << rebuilt.block_systems.size() << '\n'
              << "RTSDB НАБ direction records preserved: " << rebuilt.nab_directions.size() << '\n'
              << "НАБ directions with missing/out-of-range detector IDs: " << incomplete_nab_detectors << '\n'
              << "НАБ directions with unresolved signal names: " << unresolved_nab_signals << '\n'
              << "WORLD tiles inspected: " << world_tiles << '\n'
              << "WORLD LevelCr crossings: " << world_crossings << '\n'
              << "TDB LevelCrItems: " << tdb_crossing_items << '\n'
              << "crossing rail/road references: " << crossing_rail_refs << "/" << crossing_road_refs << '\n'
              << "invalid crossing rail references: " << bad_crossing_rail_refs << '\n';

    if (dry_run) {
        std::cout << "dry run: no file written\n";
        return 0;
    }
    // Preserve the existing route database before replacing it.
    // Never overwrite an existing backup: it may be the operator's original.
    if (fs::exists(output, ec)) {
        auto backup = output;
        backup += ".bak";
        if (fs::exists(backup, ec)) {
            std::cerr << "backup already exists: " << backup.string()
                      << " (move it aside before converting again)\n";
            return 1;
        }
        fs::copy_file(output, backup, fs::copy_options::none, ec);
        if (ec) {
            std::cerr << "cannot create backup " << backup.string()
                      << ": " << ec.message() << '\n';
            return 1;
        }
        std::cout << "backup: " << backup.string() << '\n';
    }
    if (!write_file(output, bytes)) {
        std::cerr << "cannot write " << output.string() << '\n';
        return 1;
    }
    std::cout << "written: " << bytes.size() << " bytes\n";
    return 0;
}
