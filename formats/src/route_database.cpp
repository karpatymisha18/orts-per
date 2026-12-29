#include <openrts/formats/route_database.hpp>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <optional>
#include <tuple>
#include <cstdlib>

#include <openrts/formats/track_database.hpp>

#include "rts_text.hpp"

namespace openrts::formats {
namespace {

using detail::rts_find;
using detail::rts_next;
using detail::rts_token;
using detail::TextRange;

[[nodiscard]] std::vector<std::string> tokens(std::string_view text, const TextRange range) {
    std::vector<std::string> result;
    for (auto position = range.begin; position < range.end; position = rts_next(text, position, range.end)) {
        auto token = rts_token(text, position, range.end);
        if (token.empty()) break;
        result.push_back(std::move(token));
    }
    return result;
}

} // namespace

RouteDatabase parse_route_database(const std::string_view bytes) {
    RouteDatabase database;
    std::string error;
    const auto original = detail::decode_text(bytes, error);
    if (!original) return {.error = error};
    // Keywords on a lower-cased copy; names from the original at the same
    // positions (lower-casing keeps the length).
    std::string lower = *original;
    for (auto& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    const std::string_view t = lower;
    const std::string_view o = *original;
    const auto units = rts_find(t, "signalunits");
    if (!units) return database;
    auto within = *units;
    while (const auto block = rts_find(t, "signalunit", within)) {
        RouteSignalUnit unit;
        if (const auto position = rts_find(t, "position", *block)) {
            const auto v = tokens(t, *position);
            if (v.size() >= 5) {
                unit.position = {.tile_x = std::atoi(v[0].c_str()),
                                 .tile_z = std::atoi(v[1].c_str()),
                                 .x = std::atof(v[2].c_str()),
                                 .y = std::atof(v[3].c_str()),
                                 .z = std::atof(v[4].c_str())};
            }
        }
        if (const auto items = rts_find(t, "numsigitems", *block)) unit.items = static_cast<std::uint32_t>(std::atoi(rts_token(t, items->begin, items->end).c_str()));
        if (const auto name = rts_find(t, "name", *block)) unit.name = rts_token(o, name->begin, name->end);
        if (const auto flags = rts_find(t, "unitflags", *block)) unit.flags = static_cast<std::uint32_t>(std::strtoul(rts_token(t, flags->begin, flags->end).c_str(), nullptr, 16));
        if (const auto aspect = rts_find(t, "defaultaspect", *block)) unit.default_aspect = rts_token(o, aspect->begin, aspect->end);
        database.signal_units.push_back(std::move(unit));
        within.begin = block->end + 1;
        if (within.begin >= within.end) break;
    }
    // A position and the number after it: tile_x tile_z x y z value.
    const auto place = [&](const TextRange range) {
        RouteTrackPlace out;
        const auto v = tokens(t, range);
        if (v.size() >= 5) {
            out.position = {.tile_x = std::atoi(v[0].c_str()),
                            .tile_z = std::atoi(v[1].c_str()),
                            .x = std::atof(v[2].c_str()),
                            .y = std::atof(v[3].c_str()),
                            .z = std::atof(v[4].c_str())};
        }
        if (v.size() >= 6) out.value = static_cast<std::uint32_t>(std::strtoul(v[5].c_str(), nullptr, 10));
        return out;
    };
    const auto text_of = [&](const TextRange block, const std::string_view keyword) {
        const auto found = rts_find(t, keyword, block);
        return found ? rts_token(o, found->begin, found->end) : std::string();
    };
    const auto number_of = [&](const TextRange block, const std::string_view keyword, const int base, const std::uint32_t fallback = 0u) {
        const auto found = rts_find(t, keyword, block);
        return found ? static_cast<std::uint32_t>(std::strtoul(rts_token(t, found->begin, found->end).c_str(), nullptr, base)) : fallback;
    };
    const auto places_in = [&](const TextRange block, const std::string_view list) {
        std::vector<RouteTrackPlace> out;
        const auto found = rts_find(t, list, block);
        if (!found) return out;
        for (TextRange from = *found; const auto point = rts_find(t, "point", from);) {
            out.push_back(place(*point));
            from.begin = point->end + 1;
            if (from.begin >= from.end) break;
        }
        return out;
    };
    if (const auto points = rts_find(t, "routepoints")) {
        for (TextRange from = *points; const auto block = rts_find(t, "routepoint", from);) {
            RoutePoint point;
            point.name = text_of(*block, "name");
            point.type = number_of(*block, "pointtype", 10);
            point.flags = number_of(*block, "flags", 16);
            point.station = text_of(*block, "stationname");
            if (const auto p1 = rts_find(t, "point1", *block)) point.point1 = place(*p1);
            if (const auto p2 = rts_find(t, "point2", *block)) point.point2 = place(*p2);
            point.junctions = places_in(*block, "junctions");
            database.points.push_back(std::move(point));
            from.begin = block->end + 1;
            if (from.begin >= from.end) break;
        }
    }
    if (const auto routes = rts_find(t, "routetrainroutes")) {
        for (TextRange from = *routes; const auto block = rts_find(t, "trainroute", from);) {
            StationRoute route;
            route.id = number_of(*block, "id", 10);
            route.name = text_of(*block, "name");
            route.flags = number_of(*block, "flags", 16);
            route.station = text_of(*block, "stationname");
            route.start = text_of(*block, "start");
            route.end = text_of(*block, "end");
            database.routes.push_back(std::move(route));
            from.begin = block->end + 1;
            if (from.begin >= from.end) break;
        }
    }
    if (const auto paths = rts_find(t, "routetrainpaths")) {
        for (TextRange from = *paths; const auto block = rts_find(t, "trainpath", from);) {
            StationPath path;
            path.route = number_of(*block, "routeid", 10);
            path.name = text_of(*block, "name");
            path.priority = number_of(*block, "priority", 10);
            path.start = number_of(*block, "start", 16);
            path.junctions = places_in(*block, "points");
            database.paths.push_back(std::move(path));
            from.begin = block->end + 1;
            if (from.begin >= from.end) break;
        }
    }
    for (TextRange from{0, t.size()}; const auto type = rts_find(t, "signaltypeshownasnormal", from);) {
        if (auto name = rts_token(o, type->begin, type->end); !name.empty()) database.shown_as_normal.push_back(std::move(name));
        from.begin = type->end + 1;
        if (from.begin >= from.end) break;
    }
    // OpenRTS-owned metadata; unknown to the original simulator parser.
    for (TextRange from{0, t.size()}; const auto block = rts_find(t, "openrtsblocksystem", from);) {
        RouteBlockSystem setting;
        setting.station_a = text_of(*block, "stationa");
        setting.station_b = text_of(*block, "stationb");
        setting.track = text_of(*block, "track");
        setting.system = static_cast<std::uint8_t>(std::min<std::uint32_t>(1, number_of(*block, "system", 10)));
        if (!setting.station_a.empty() && !setting.station_b.empty() && !setting.track.empty())
            database.block_systems.push_back(std::move(setting));
        from.begin = block->end + 1;
        if (from.begin >= from.end) break;
    }
    // OpenRTS НАБ detector wiring: one record per direction and track.
    for (TextRange from{0, t.size()}; const auto block = rts_find(t, "openrtsnabdirection", from);) {
        RouteNabDirection direction;
        direction.station_from = text_of(*block, "stationfrom");
        direction.station_to = text_of(*block, "stationto");
        direction.track = text_of(*block, "track");
        direction.entry_signal = text_of(*block, "entrysignal");
        direction.exit_signal = text_of(*block, "exitsignal");
        // Missing detector IDs must stay unassigned. Treating an absent
        // field as item 0 silently binds the first TDB item as a circuit/pedal.
        direction.first_circuit = number_of(*block, "firstcircuit", 10, 0xFFFFFFFFu);
        direction.second_circuit = number_of(*block, "secondcircuit", 10, 0xFFFFFFFFu);
        direction.arrival_pedal = number_of(*block, "arrivalpedal", 10, 0xFFFFFFFFu);
        if (!direction.station_from.empty() && !direction.station_to.empty() && !direction.track.empty())
            database.nab_directions.push_back(std::move(direction));
        from.begin = block->end + 1;
        if (from.begin >= from.end) break;
    }
    // Crossing grouping and operational classification are OpenRTS-owned
    // metadata. A record per UID keeps merging reversible and stable.
    for (TextRange from{0, t.size()}; const auto block = rts_find(t, "openrtscrossingsetting", from);) {
        RouteCrossingSetting setting;
        setting.uid = number_of(*block, "uid", 10, 0xFFFFFFFFu);
        setting.group = text_of(*block, "group");
        setting.kind = static_cast<std::uint8_t>(std::min<std::uint32_t>(1, number_of(*block, "kind", 10)));
        if (setting.uid != 0xFFFFFFFFu) database.crossing_settings.push_back(std::move(setting));
        from.begin = block->end + 1;
        if (from.begin >= from.end) break;
    }
    return database;
}

namespace {

// The whole of the first `keyword ( ... )` from `from`: the keyword's first
// character to past its closing bracket (quotes respected).
[[nodiscard]] std::optional<TextRange> block_extent(const std::string_view t, const std::string_view keyword, const std::size_t from) {
    for (std::size_t i = from; i + keyword.size() < t.size(); ++i) {
        if (i > 0 && !detail::rts_space(t[i - 1])) continue;
        if (t.compare(i, keyword.size(), keyword) != 0) continue;
        auto j = i + keyword.size();
        while (j < t.size() && detail::rts_space(t[j])) ++j;
        if (j >= t.size() || t[j] != '(') continue;
        int depth = 0;
        bool quoted = false;
        for (++j; j < t.size(); ++j) {
            const char c = t[j];
            if (c == '"') quoted = !quoted;
            if (quoted) continue;
            if (c == '(') {
                ++depth;
            } else if (c == ')') {
                if (depth == 0) return TextRange{i, j + 1};
                --depth;
            }
        }
        return TextRange{i, t.size()};
    }
    return std::nullopt;
}

[[nodiscard]] std::string lowered(std::string text) {
    for (auto& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return text;
}

// UTF-8 to UTF-16LE with a BOM.
[[nodiscard]] std::string utf16_file(const std::string_view text) {
    std::string out("\xFF\xFE", 2);
    out.reserve(text.size() * 2 + 2);
    const auto put = [&](const std::uint32_t unit) {
        out.push_back(static_cast<char>(unit & 0xFF));
        out.push_back(static_cast<char>((unit >> 8) & 0xFF));
    };
    for (std::size_t i = 0; i < text.size();) {
        const auto c = static_cast<unsigned char>(text[i]);
        std::uint32_t code = c;
        std::size_t length = 1;
        if (c >= 0xF0) {
            code = c & 0x07u;
            length = 4;
        } else if (c >= 0xE0) {
            code = c & 0x0Fu;
            length = 3;
        } else if (c >= 0xC0) {
            code = c & 0x1Fu;
            length = 2;
        }
        if (i + length > text.size()) length = 1;
        for (std::size_t k = 1; k < length; ++k) code = (code << 6) | (static_cast<unsigned char>(text[i + k]) & 0x3Fu);
        i += length;
        if (code >= 0x10000) {
            code -= 0x10000;
            put(0xD800 + (code >> 10));
            put(0xDC00 + (code & 0x3FF));
        } else {
            put(code);
        }
    }
    return out;
}

} // namespace

std::string write_route_database(const std::string_view original, const RouteDatabase& database, std::string& error) {
    std::string text;
    if (!original.empty()) {
        auto decoded = detail::decode_text(original, error);
        if (!decoded) return {};
        text = std::move(*decoded);
    } else {
        text = "SIMISA@@@@@@@@@@JINX1R0t______\r\n\r\n";
    }
    // Replace old OpenRTS extension entries only; leave the original route data intact.
    for (;;) {
        const auto block = block_extent(lowered(text), "openrtsblocksystem", 0);
        if (!block) break;
        auto begin = block->begin;
        while (begin > 0 && (text[begin - 1] == ' ' || text[begin - 1] == '\t')) --begin;
        auto end = block->end;
        while (end < text.size() && (text[end] == ' ' || text[end] == '\t')) ++end;
        if (end < text.size() && text[end] == '\r') ++end;
        if (end < text.size() && text[end] == '\n') ++end;
        text.erase(begin, end - begin);
    }
    // Replace old НАБ wiring too; otherwise each editor save would append
    // another copy of every direction and make the active binding ambiguous.
    for (;;) {
        const auto block = block_extent(lowered(text), "openrtsnabdirection", 0);
        if (!block) break;
        auto begin = block->begin;
        while (begin > 0 && (text[begin - 1] == ' ' || text[begin - 1] == '\t')) --begin;
        auto end = block->end;
        while (end < text.size() && (text[end] == ' ' || text[end] == '\t')) ++end;
        if (end < text.size() && text[end] == '\r') ++end;
        if (end < text.size() && text[end] == '\n') ++end;
        text.erase(begin, end - begin);
    }
    // Replace crossing metadata as a set, avoiding duplicate/stale UIDs.
    for (;;) {
        const auto block = block_extent(lowered(text), "openrtscrossingsetting", 0);
        if (!block) break;
        auto begin = block->begin;
        while (begin > 0 && (text[begin - 1] == ' ' || text[begin - 1] == '\t')) --begin;
        auto end = block->end;
        while (end < text.size() && (text[end] == ' ' || text[end] == '\t')) ++end;
        if (end < text.size() && text[end] == '\r') ++end;
        if (end < text.size() && text[end] == '\n') ++end;
        text.erase(begin, end - begin);
    }
    // The old type lines out, each with its line.
    for (;;) {
        const auto block = block_extent(lowered(text), "signaltypeshownasnormal", 0);
        if (!block) break;
        auto begin = block->begin;
        while (begin > 0 && (text[begin - 1] == ' ' || text[begin - 1] == '\t')) --begin;
        auto end = block->end;
        while (end < text.size() && (text[end] == ' ' || text[end] == '\t')) ++end;
        if (end < text.size() && text[end] == '\r') ++end;
        if (end < text.size() && text[end] == '\n') ++end;
        text.erase(begin, end - begin);
    }
    // The units where the old ones were, else at the end.
    std::string units;
    char line[256];
    std::snprintf(line, sizeof line, "SignalUnits ( %zu \r\n", database.signal_units.size());
    units += line;
    for (const auto& unit : database.signal_units) {
        units += "\tSignalUnit ( \r\n";
        std::snprintf(line, sizeof line, "\t\tPosition ( %d %d %.4f %.4f %.4f )\r\n", unit.position.tile_x, unit.position.tile_z,
                      unit.position.x, unit.position.y, unit.position.z);
        units += line;
        std::snprintf(line, sizeof line, "\t\tNumSigItems ( %u )\r\n", unit.items);
        units += line;
        if (!unit.name.empty()) units += "\t\tName ( \"" + unit.name + "\")\r\n";
        std::snprintf(line, sizeof line, "\t\tUnitFlags ( %08x )\r\n", unit.flags);
        units += line;
        units += "\t\tDefaultAspect ( " + (unit.default_aspect.empty() ? std::string("STOP") : unit.default_aspect) + " )\r\n";
        units += "\t)\r\n";
    }
    units += ")";
    if (const auto old = block_extent(lowered(text), "signalunits", 0)) {
        text.replace(old->begin, old->end - old->begin, units);
    } else {
        if (!text.empty() && text.back() != '\n') text += "\r\n";
        text += units;
    }
    // Persist OpenRTS's explicit block-system choice without changing RTS SignalUnits.
    for (const auto& setting : database.block_systems) {
        text += "\r\nOpenRTSBlockSystem (\r\n";
        text += "\tStationA ( \"" + setting.station_a + "\" )\r\n";
        text += "\tStationB ( \"" + setting.station_b + "\" )\r\n";
        text += "\tTrack ( \"" + setting.track + "\" )\r\n";
        text += "\tSystem ( " + std::to_string(setting.system == 0 ? 0 : 1) + " )\r\n";
        text += ")\r\n";
    }
    // Persist the crossing's station/line class and group by WORLD UID.
    for (const auto& setting : database.crossing_settings) {
        text += "\r\nOpenRTSCrossingSetting (\r\n";
        text += "\tUID ( " + std::to_string(setting.uid) + " )\r\n";
        text += "\tGroup ( \"" + setting.group + "\" )\r\n";
        text += "\tKind ( " + std::to_string(setting.kind == 0 ? 0 : 1) + " )\r\n";
        text += ")\r\n";
    }
    // Persist explicit НАБ wiring. IDs are TrackDatabase item IDs; the
    // sentinel 0xFFFFFFFF means that a detector input has not been assigned.
    for (const auto& direction : database.nab_directions) {
        text += "\r\nOpenRTSNabDirection (\r\n";
        text += "\tStationFrom ( \"" + direction.station_from + "\" )\r\n";
        text += "\tStationTo ( \"" + direction.station_to + "\" )\r\n";
        text += "\tTrack ( \"" + direction.track + "\" )\r\n";
        text += "\tEntrySignal ( \"" + direction.entry_signal + "\" )\r\n";
        text += "\tExitSignal ( \"" + direction.exit_signal + "\" )\r\n";
        text += "\tFirstCircuit ( " + std::to_string(direction.first_circuit) + " )\r\n";
        text += "\tSecondCircuit ( " + std::to_string(direction.second_circuit) + " )\r\n";
        text += "\tArrivalPedal ( " + std::to_string(direction.arrival_pedal) + " )\r\n";
        text += ")\r\n";
    }
    // The types after the header line (and the blank lines after it).
    std::string types;
    for (const auto& name : database.shown_as_normal) types += "SignalTypeShownAsNormal ( \"" + name + "\" )\r\n";
    if (!types.empty()) {
        std::size_t at = text.find('\n');
        at = at == std::string::npos ? text.size() : at + 1;
        while (at < text.size() && (text[at] == '\r' || text[at] == '\n')) ++at;
        text.insert(at, types);
    }
    return utf16_file(text);
}

std::vector<std::int32_t> rts_signal_units(const TrackDatabase& tdb, const RouteDatabase& database) {
    std::vector<std::int32_t> units(tdb.items.size(), -1);
    for (std::size_t u = 0; u < database.signal_units.size(); ++u) {
        const auto& unit = database.signal_units[u];
        for (std::size_t k = 0; k < tdb.items.size(); ++k) {
            const auto& item = tdb.items[k];
            if (item.kind != TrackItemKind::signal || units[k] >= 0 || !item.has_position) continue;
            if (item.tile_x != unit.position.tile_x || item.tile_z != unit.position.tile_z) continue;
            if (std::abs(item.x - unit.position.x) <= 0.2 && std::abs(item.y - unit.position.y) <= 0.2
                && std::abs(item.z - unit.position.z) <= 0.2)
                units[k] = static_cast<std::int32_t>(u);
        }
    }
    return units;
}

std::map<std::uint32_t, std::size_t> match_signal_units(const TrackDatabase& tdb, const RouteDatabase& database, const double reach) {
    std::map<std::uint32_t, std::size_t> matched;
    std::vector<std::uint32_t> signals;
    for (std::uint32_t k = 0; k < tdb.items.size(); ++k) {
        if (tdb.items[k].kind == TrackItemKind::signal && tdb.items[k].has_position) signals.push_back(k);
    }
    const auto distance = [&](const TrackItem& item, const RouteSignalUnit& unit) {
        const double dx = (item.tile_x - unit.position.tile_x) * 2048.0 + item.x - unit.position.x;
        const double dz = (item.tile_z - unit.position.tile_z) * 2048.0 + item.z - unit.position.z;
        const double dy = item.y - unit.position.y;
        return std::sqrt(dx * dx + dy * dy + dz * dz);
    };
    std::vector<char> unit_done(database.signal_units.size(), 0);
    // As RTS: the same place.
    for (std::size_t u = 0; u < database.signal_units.size(); ++u) {
        const auto& unit = database.signal_units[u];
        if (unit.name.empty()) continue;
        for (const auto k : signals) {
            const auto& item = tdb.items[k];
            if (item.tile_x != unit.position.tile_x || item.tile_z != unit.position.tile_z || matched.contains(k)) continue;
            if (std::abs(item.x - unit.position.x) <= 0.2 && std::abs(item.y - unit.position.y) <= 0.2
                && std::abs(item.z - unit.position.z) <= 0.2) {
                matched[k] = u;
                unit_done[u] = 1;
                break;
            }
        }
    }
    // The rest: nearest pairs first, each item and unit once.
    std::vector<std::tuple<double, std::uint32_t, std::size_t>> candidates;
    for (std::size_t u = 0; u < database.signal_units.size(); ++u) {
        const auto& unit = database.signal_units[u];
        if (unit.name.empty() || unit_done[u]) continue;
        for (const auto k : signals) {
            if (matched.contains(k)) continue;
            const double d = distance(tdb.items[k], unit);
            if (d <= reach) candidates.emplace_back(d, k, u);
        }
    }
    std::sort(candidates.begin(), candidates.end());
    for (const auto& [d, k, u] : candidates) {
        if (unit_done[u] || matched.contains(k)) continue;
        matched[k] = u;
        unit_done[u] = 1;
    }
    return matched;
}

std::optional<core::VirtualPath> route_database_file(const core::Vfs& vfs, const core::VirtualPath& route) {
    std::optional<core::VirtualPath> file;
    const auto definition = load_route_definition(vfs, route);
    if (definition.ok() && !definition.route_id.empty()) {
        if (const auto candidate = route.resolve(definition.route_id + ".rtsdb"); candidate && vfs.exists(*candidate)) file = candidate;
    }
    if (!file) {
        for (const auto& entry : vfs.list(route)) {
            if (entry.directory) continue;
            std::string name(entry.path.filename());
            for (auto& c : name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (name.size() > 6 && name.ends_with(".rtsdb")) {
                file = entry.path;
                break;
            }
        }
    }
    return file;
}

RouteDatabase load_route_database(const core::Vfs& vfs, const core::VirtualPath& route) {
    const auto file = route_database_file(vfs, route);
    if (!file) return {};
    std::string error;
    const auto bytes = vfs.read(*file, &error);
    if (!bytes) return {.error = error};
    return parse_route_database(*bytes);
}

} // namespace openrts::formats
