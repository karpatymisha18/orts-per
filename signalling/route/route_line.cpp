// A real route as a line for the interlocking (include/openrts/signalling/route_line.hpp).

#include <openrts/signalling/route_line.hpp>

#include <openrts/formats/route_database.hpp>
#include <openrts/simulation/track_network.hpp>

#include <openrts/core/json5.hpp>
#include <openrts/signalling/canonical.hpp>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <map>
#include <optional>
#include <exception>
#include <string_view>
#include <thread>
#include <atomic>
#include <vector>

namespace openrts::signalling {

namespace {

double since(const std::chrono::steady_clock::time_point from) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count();
}

} // namespace

RouteNames route_names(const RouteStations& stations, const std::vector<RouteLine::Diagram>& diagrams, const std::span<const diagram::Edit> edits) {
    RouteNames names;
    for (std::size_t i = 0; i < stations.stations.size() && i < diagrams.size(); ++i) {
        const auto& d = diagrams[i];
        if (!d.made) continue;
        auto& station = names.stations[stations.stations[i].key];
        const auto& layout = d.built.layout;
        const auto& source = d.built.source;
        for (std::size_t k = 0; k < layout.switches.size() && k < source.switches.size(); ++k)
            if (source.switches[k].tdb != 0 && !layout.switches[k].number.empty()) station.switches.emplace(source.switches[k].tdb, layout.switches[k].number);
        // The author's names of the sections: every station tries them, as the diagrams do.
        constexpr std::string_view prefix = "section:";
        for (const auto& e : edits)
            if (e.kind == diagram::EditKind::label && e.object.starts_with(prefix) && !e.text.empty())
                station.sections.emplace_back(e.object.substr(prefix.size()), e.text);
    }
    return names;
}

diagram::Layout console_layout(const RouteLine& line, const std::size_t station, ConsoleFiles* counts) {
    diagram::Layout out;
    if (station >= line.diagrams.size() || station >= line.binding.stations.size() || !line.diagrams[station].made) return out;
    const auto sid = line.binding.stations[station];
    if (sid == StationId::none) return out;
    const auto& in = *line.infra;
    const auto& built = line.diagrams[station].built;
    const auto& source = built.source;
    out = built.layout;
    out.crossings.clear();
    for (const auto& [uid, node, distance] : line.level_crossings) {
        for (std::size_t k = 0; k < built.layout.tracks.size() && k < source.pieces.size(); ++k) {
            const auto& src = source.pieces[k];
            if (src.edge == diagram::no_edge || src.tdb != node || std::abs(src.to - src.from) < 1e-6) continue;
            const double t = (distance - src.from) / (src.to - src.from);
            if (t < -1e-5 || t > 1.00001) continue;
            const auto& piece = built.layout.tracks[k];
            out.crossings.push_back({uid, {piece.a.x + (piece.b.x - piece.a.x) * t,
                                           piece.a.y + (piece.b.y - piece.a.y) * t}});
            break;
        }
    }
    out.station = in.at(sid).name;
    out.routes.clear();
    const std::string prefix = in.at(sid).name + ":";
    // A section's name on this station's console; empty: not this station's.
    const auto name_of = [&](const SectionId id) -> std::string {
        const auto& s = in.at(id);
        if (s.key.starts_with(prefix)) return s.key.substr(prefix.size());
        for (const auto& other : s.also)
            if (other.starts_with(prefix)) return other.substr(prefix.size());
        return {};
    };
    // The builder's name of a section: the interlocking's names of its track, by the metres under each.
    std::map<std::string, std::map<std::string, double>> renamed;
    std::vector<diagram::TrackPiece> tracks;
    for (std::size_t k = 0; k < built.layout.tracks.size(); ++k) {
        const auto& piece = built.layout.tracks[k];
        const auto* src = k < source.pieces.size() && source.pieces[k].edge != diagram::no_edge ? &source.pieces[k] : nullptr;
        const auto spans = src ? line.binding.pieces.find(src->tdb) : line.binding.pieces.end();
        struct Part {
            double t0 = 0.0, t1 = 0.0; // along the piece, a to b
            std::string section;
        };
        std::vector<Part> parts;
        if (src && spans != line.binding.pieces.end() && std::abs(src->to - src->from) > 1e-6) {
            const double lo = std::min(src->from, src->to), hi = std::max(src->from, src->to);
            for (const auto& span : spans->second) {
                const double a = std::max(lo, span.from), b = std::min(hi, span.to);
                if (b - a < 0.5 && b - a < (hi - lo) * 0.5) continue; // a touch at a joint
                auto name = name_of(in.edges[span.edge].section);
                if (name.empty()) continue;
                double t0 = (a - src->from) / (src->to - src->from), t1 = (b - src->from) / (src->to - src->from);
                if (t0 > t1) std::swap(t0, t1);
                renamed[piece.section][name] += b - a;
                parts.push_back({t0, t1, std::move(name)});
            }
            std::sort(parts.begin(), parts.end(), [](const Part& x, const Part& y) { return x.t0 < y.t0; });
            // One section's parts in a row are one piece; the whole piece is covered.
            std::vector<Part> merged;
            for (auto& p : parts) {
                if (!merged.empty() && merged.back().section == p.section) merged.back().t1 = p.t1;
                else merged.push_back(std::move(p));
            }
            parts = std::move(merged);
            if (!parts.empty()) {
                parts.front().t0 = 0.0;
                parts.back().t1 = 1.0;
                for (std::size_t i = 0; i + 1 < parts.size(); ++i) parts[i].t1 = parts[i + 1].t0 = (parts[i].t1 + parts[i + 1].t0) * 0.5;
            }
        }
        if (parts.empty()) {
            // A stub past the border (the builder names it as the interlocking does), or a piece off the graph.
            tracks.push_back(piece);
            if (counts) {
                if (in.section(prefix + piece.section) == SectionId::none) ++counts->pieces_unbound;
                else ++counts->pieces;
            }
            continue;
        }
        if (counts) {
            counts->pieces += parts.size();
            if (parts.size() > 1) ++counts->pieces_cut;
        }
        const auto at = [&](const double t) { return diagram::Point{piece.a.x + (piece.b.x - piece.a.x) * t, piece.a.y + (piece.b.y - piece.a.y) * t}; };
        for (const auto& p : parts) tracks.push_back({p.section, at(p.t0), at(p.t1), piece.stretch_dir});
    }
    out.tracks = std::move(tracks);
    // A label names the section most of its old one became; a section's own name as its text follows it.
    const auto follow = [&](diagram::Label& label, const bool text_too) {
        const auto it = renamed.find(label.section);
        if (it == renamed.end() || it->second.empty()) return;
        const auto best = std::max_element(it->second.begin(), it->second.end(), [](const auto& x, const auto& y) { return x.second < y.second; });
        if (text_too && label.text == label.section) label.text = best->first;
        label.section = best->first;
    };
    for (auto& l : out.track_labels) follow(l, false);
    for (auto& l : out.section_labels) follow(l, true);
    // The switches by their junctions.
    std::map<std::uint32_t, SwitchId> by_junction;
    for (std::size_t i = 0; i < line.binding.switch_junction.size(); ++i) by_junction[line.binding.switch_junction[i]] = static_cast<SwitchId>(i);
    for (std::size_t k = 0; k < out.switches.size(); ++k) {
        const auto it = k < source.switches.size() ? by_junction.find(source.switches[k].tdb) : by_junction.end();
        if (it == by_junction.end() || !in.at(it->second).key.starts_with(prefix)) {
            if (counts) ++counts->switches_unbound;
            continue;
        }
        out.switches[k].number = in.at(it->second).number;
        if (counts) ++counts->switches;
    }
    // The signals by their TDB items; one the interlocking does not know is not drawn.
    std::map<std::uint32_t, SignalId> by_item;
    for (std::size_t i = 0; i < line.binding.signal_items.size(); ++i)
        if (in.signals[i].key.starts_with(prefix))
            for (const auto item : line.binding.signal_items[i]) by_item.emplace(item, static_cast<SignalId>(i));
    std::vector<diagram::SignalGlyph> signals;
    for (std::size_t k = 0; k < out.signals.size(); ++k) {
        SignalId found = SignalId::none;
        if (k < source.signals.size())
            for (const auto item : source.signals[k].items)
                if (const auto it = by_item.find(item); it != by_item.end() && found == SignalId::none) found = it->second;
        if (found == SignalId::none) {
            if (k >= source.signals.size()) {
                if (counts) ++counts->signals_dropped;
                continue;
            }
            // Repeaters are intentionally absent from the interlocking graph:
            // they do not cut a track section or count as physical AB signals.
            // Keep their source glyph on the station diagram nevertheless.
            const auto& area = line.stations.stations[station].area;
            const auto repeater = std::find_if(line.track.signals.begin(), line.track.signals.end(), [&](const RouteTrack::Signal& candidate) {
                if (!candidate.repeater || candidate.piece >= line.track.pieces.size()) return false;
                const bool belongs = std::any_of(area.begin(), area.end(), [&](const RouteTrack::Span& span) {
                    return span.piece == candidate.piece &&
                           candidate.offset >= span.from - 0.25 && candidate.offset <= span.to + 0.25;
                });
                if (!belongs) return false;
                return std::any_of(candidate.items.begin(), candidate.items.end(), [&](const std::uint32_t item) {
                    return std::find(source.signals[k].items.begin(), source.signals[k].items.end(), item) != source.signals[k].items.end();
                });
            });
            if (repeater != line.track.signals.end()) {
                auto glyph = out.signals[k];
                glyph.name = repeater->name;
                signals.push_back(std::move(glyph));
                if (counts) ++counts->signals;
                continue;
            }
            if (counts) ++counts->signals_dropped;
            continue;
        }
        auto glyph = out.signals[k];
        glyph.name = in.at(found).name;
        signals.push_back(std::move(glyph));
        if (counts) ++counts->signals;
    }
    out.signals = std::move(signals);
    out.finish();
    return out;
}

std::map<std::uint32_t, std::vector<diagram::Point>> console_shapes(const RouteLine& line, const std::size_t station) {
    std::map<std::uint32_t, std::vector<diagram::Point>> shapes;
    if (station >= line.diagrams.size() || !line.diagrams[station].made) return shapes;
    const auto& built = line.diagrams[station].built;
    const auto& source = built.source;
    // A part of an edge on one drawn piece: its ends as the edge runs (a to b), and how far along the edge's own span.
    struct Part {
        std::uint32_t tdb = 0;
        double at = 0.0;
        diagram::Point from, to;
    };
    std::map<std::uint32_t, std::vector<Part>> parts;
    for (std::size_t k = 0; k < built.layout.tracks.size() && k < source.pieces.size(); ++k) {
        const auto& piece = built.layout.tracks[k];
        const auto& src = source.pieces[k];
        if (src.edge == diagram::no_edge || std::abs(src.to - src.from) < 1e-6) continue;
        const auto spans = line.binding.pieces.find(src.tdb);
        if (spans == line.binding.pieces.end()) continue;
        const double lo = std::min(src.from, src.to), hi = std::max(src.from, src.to);
        const auto at = [&](const double offset) {
            const float t = static_cast<float>((offset - src.from) / (src.to - src.from));
            return diagram::Point{piece.a.x + (piece.b.x - piece.a.x) * t, piece.a.y + (piece.b.y - piece.a.y) * t};
        };
        for (const auto& span : spans->second) {
            const double a = std::max(lo, span.from), b = std::min(hi, span.to);
            if (b - a < 1e-3) continue;
            if (span.forward) parts[span.edge].push_back({src.tdb, a - span.from, at(a), at(b)});
            else parts[span.edge].push_back({src.tdb, span.to - b, at(b), at(a)});
        }
    }
    const auto near = [](const diagram::Point& p, const diagram::Point& q) { return std::abs(p.x - q.x) < 0.02f && std::abs(p.y - q.y) < 0.02f; };
    for (auto& [edge, list] : parts) {
        // Along each TDB node in the edge's order; an edge over several of them: the one nothing leads into first.
        std::sort(list.begin(), list.end(), [](const Part& x, const Part& y) { return x.tdb != y.tdb ? x.tdb < y.tdb : x.at < y.at; });
        std::vector<std::vector<diagram::Point>> chains;
        for (std::size_t i = 0; i < list.size(); ++i) {
            if (i == 0 || list[i].tdb != list[i - 1].tdb) chains.emplace_back();
            auto& chain = chains.back();
            if (chain.empty() || !near(chain.back(), list[i].from)) chain.push_back(list[i].from);
            if (!near(chain.back(), list[i].to)) chain.push_back(list[i].to);
        }
        std::vector<diagram::Point> points;
        std::vector<char> used(chains.size(), 0);
        for (std::size_t n = 0; n < chains.size(); ++n) {
            std::size_t next = chains.size();
            for (std::size_t c = 0; c < chains.size() && next == chains.size(); ++c) {
                if (used[c]) continue;
                if (points.empty()) {
                    bool led_into = false;
                    for (std::size_t o = 0; o < chains.size(); ++o) led_into = led_into || (o != c && near(chains[o].back(), chains[c].front()));
                    if (!led_into) next = c;
                } else if (near(points.back(), chains[c].front())) {
                    next = c;
                }
            }
            if (next == chains.size())
                for (std::size_t c = 0; c < chains.size() && next == chains.size(); ++c)
                    if (!used[c]) next = c;
            used[next] = 1;
            for (const auto& p : chains[next])
                if (points.empty() || !near(points.back(), p)) points.push_back(p);
        }
        if (points.size() >= 2) shapes[edge] = std::move(points);
    }
    return shapes;
}

ConsoleFiles console_files(const RouteLine& line, const std::string_view name, const std::string_view route, const RouteSearch& search) {
    ConsoleFiles files;
    files.main = "line.json5";
    const auto& in = *line.infra;
    // The derivation's station of each of the interlocking's.
    std::vector<std::size_t> derived(in.stations.size(), line.diagrams.size());
    for (std::size_t i = 0; i < line.binding.stations.size(); ++i)
        if (line.binding.stations[i] != StationId::none && ix(line.binding.stations[i]) < derived.size()) derived[ix(line.binding.stations[i])] = i;
    std::string main = "{ name: " + core::json5::quote(name) + ", route: " + core::json5::quote(route) + ", infrastructure: \"infrastructure.json5\",\n  stations: [\n";
    std::vector<std::pair<std::string, std::string>> layouts;
    for (std::size_t s = 0; s < in.stations.size(); ++s) {
        const auto file = std::to_string(s) + ".layout.json5";
        diagram::Layout layout;
        if (derived[s] < line.diagrams.size()) layout = console_layout(line, derived[s], &files);
        if (layout.tracks.empty()) {
            ++files.stations_without;
            layout.station = in.stations[s].name;
            layout.finish();
        }
        layouts.emplace_back(file, diagram::write_layout(layout));
        main += "    { name: " + core::json5::quote(in.stations[s].name) + ", km: " + core::json5::number(static_cast<double>(in.stations[s].at_mm) / 1e6) +
                ", layout: " + core::json5::quote(file);
        // The edges on the diagram, for the routes' bands: an edge and its points, to a hundredth of the grid.
        if (derived[s] < line.diagrams.size()) {
            main += ",\n      shapes: [";
            char number[32];
            for (const auto& [edge, points] : console_shapes(line, derived[s])) {
                main += "[" + std::to_string(edge);
                for (const auto& p : points) {
                    std::snprintf(number, sizeof number, ",%.2f,%.2f", static_cast<double>(p.x), static_cast<double>(p.y));
                    main += number;
                }
                main += "],";
            }
            main += "]";
        }
        main += " },\n";
    }
    main += "  ],\n}\n";
    files.texts.emplace_back(files.main, std::move(main));
    files.texts.emplace_back("infrastructure.json5", core::json5::write(infrastructure_value(in, search)));
    for (auto& l : layouts) files.texts.push_back(std::move(l));
    return files;
}

RouteLineResult build_route_line(const simulation::TrackNetwork& network, const formats::RouteDatabase& database,
                                 const std::span<const diagram::Edit> edits, const RouteBuildOptions& options,
                                 const formats::SignalConfig* signal_config) {
    RouteLineResult result;
    auto line = std::make_shared<RouteLine>();
    auto t0 = std::chrono::steady_clock::now();
    line->track = route_track(network, database, signal_config);
    const auto& tdb = network.database();
    for (const auto& crossing : network.level_crossings()) {
        for (const auto item_id : crossing.rail_items) {
            if (item_id >= tdb.items.size()) continue;
            for (const auto& node : tdb.nodes) {
                if (node.kind != formats::TrackNodeKind::vector) continue;
                if (std::find(node.items.begin(), node.items.end(), item_id) == node.items.end()) continue;
                line->level_crossings.emplace_back(crossing.uid, node.index, tdb.items[item_id].distance);
                break;
            }
        }
    }
    line->stations = derive_stations(line->track, network, database);
    line->derive_ms = since(t0);
    t0 = std::chrono::steady_clock::now();
    line->diagrams.resize(line->stations.stations.size());
    // The stations' diagrams are independent of one another: laid out on several threads
    // (a big route's consoles took seconds one after another).
    const auto lay_out = [&](const std::size_t i) {
        auto& d = line->diagrams[i];
        try {
            d.slice = diagram::slice(line->track, line->stations.stations[i]);
            if (d.slice.edges.empty()) return;
            // For the ДСП's console: its own spacing (the testers on the first real station:
            // the switches and the signals were pressed into one another).
            d.built = diagram::build(d.slice, edits, diagram::console_spacing);
            d.made = true;
        } catch (const std::exception&) {
            d.made = false; // the station still gets its sections and routes, numbered here
        }
    };
    {
        const std::size_t count = line->diagrams.size();
        const std::size_t workers =
            std::min<std::size_t>(count, std::max(1u, std::thread::hardware_concurrency()));
        std::atomic<std::size_t> next{0};
        const auto work = [&] {
            for (std::size_t i = next++; i < count; i = next++) lay_out(i);
        };
        std::vector<std::thread> threads;
        for (std::size_t k = 1; k < workers; ++k) threads.emplace_back(work);
        work();
        for (auto& t : threads) t.join();
    }
    line->diagrams_ms = since(t0);
    t0 = std::chrono::steady_clock::now();
    line->names = route_names(line->stations, line->diagrams, edits);
    auto build_options = options;
    for (const auto& setting : database.block_systems) {
        build_options.block_systems.push_back({
            setting.station_a,
            setting.station_b,
            setting.track,
            setting.system == 0 ? StretchBlockSystem::automatic : StretchBlockSystem::semi_automatic
        });
    }
    auto built = build_route(line->track, line->stations, line->names, build_options);
    line->build_ms = since(t0);
    line->report = std::move(built.report);
    if (!built.ok()) {
        result.error = std::move(built.error);
        return result;
    }
    line->infra = std::move(built.infra);
    line->binding = std::move(built.binding);

    // Resolve explicit .rtsdb НАБ items to the graph the World occupies.
    // Missing or misplaced item IDs are never guessed from proximity.
    const auto item_place = [&](const std::uint32_t item) -> std::optional<std::pair<std::uint32_t, double>> {
        if (item == 0xFFFFFFFFu || item >= tdb.items.size()) return std::nullopt;
        for (const auto& node : tdb.nodes)
            if (node.kind == formats::TrackNodeKind::vector &&
                std::find(node.items.begin(), node.items.end(), item) != node.items.end())
                return std::pair{node.index, static_cast<double>(tdb.items[item].distance)};
        return std::nullopt;
    };
    const auto section_of_item = [&](const std::uint32_t item) -> SectionId {
        const auto place = item_place(item);
        if (!place) return SectionId::none;
        const auto edge = line->binding.edge_at(place->first, place->second);
        if (edge == no_edge || edge >= line->infra->edges.size()) return SectionId::none;
        return line->infra->edges[edge].section;
    };
    for (const auto& config : database.nab_directions) {
        const auto first = section_of_item(config.first_circuit);
        const auto second = section_of_item(config.second_circuit);
        const auto pedal = item_place(config.arrival_pedal);
        if (first == SectionId::none || second == SectionId::none || first == second || !pedal) {
            line->report.notes.push_back("НАБ " + config.station_from + " → " + config.station_to + " (" + config.track +
                                         "): рейкові кола або педаль не прив'язані до TDB");
            continue;
        }
        SignalId entry = SignalId::none;
        for (std::size_t i = 0; i < line->infra->signals.size(); ++i) {
            const auto& signal = line->infra->signals[i];
            if (signal.kind != SignalKind::entry || signal.name != config.entry_signal || signal.station == StationId::none ||
                signal.behind == SectionId::none) continue;
            const auto& behind = line->infra->at(signal.behind);
            if (behind.stretch == StretchId::none || behind.stretch_track >= line->infra->at(behind.stretch).tracks.size()) continue;
            const auto& stretch = line->infra->at(behind.stretch);
            const auto& track = stretch.tracks[behind.stretch_track];
            if (track.name != config.track || line->infra->at(signal.station).name != config.station_to) continue;
            const auto from = signal.station == stretch.a ? stretch.b : stretch.a;
            if (from == StationId::none || line->infra->at(from).name != config.station_from) continue;
            entry = static_cast<SignalId>(i);
            break;
        }
        if (entry == SignalId::none) {
            line->report.notes.push_back("НАБ " + config.entry_signal + ": вхідний світлофор не знайдений у заданому напрямку");
            continue;
        }
        const auto& a = line->infra->at(first);
        const auto& b = line->infra->at(second);
        const auto& signal = line->infra->at(entry);
        const auto& near = line->infra->at(signal.behind);
        const auto near_edge = line->infra->out(signal.node, -signal.dir)[0];
        bool first_is_adjacent = false;
        if (near_edge != no_edge && line->infra->edges[near_edge].section == second) {
            const auto outer_node = line->infra->far_node(near_edge, -signal.dir);
            const auto* outer_edges = line->infra->out(outer_node, -signal.dir);
            for (int branch = 0; branch < 2; ++branch) {
                const auto outer_edge = outer_edges[branch];
                if (outer_edge != no_edge && line->infra->edges[outer_edge].section == first) first_is_adjacent = true;
            }
        }
        if (a.kind != SectionKind::block || b.kind != SectionKind::block ||
            a.stretch != near.stretch || b.stretch != near.stretch ||
            a.stretch_track != near.stretch_track || b.stretch_track != near.stretch_track ||
            second != signal.behind || !first_is_adjacent) {
            line->report.notes.push_back("НАБ " + config.entry_signal + ": 1ІД має бути сусідньою блок-ділянкою перед 2ІД");
            continue;
        }
        const auto pedal_edge = line->binding.edge_at(pedal->first, pedal->second);
        const auto pedal_spans = line->binding.pieces.find(pedal->first);
        if (pedal_edge == no_edge || pedal_spans == line->binding.pieces.end()) {
            line->report.notes.push_back("НАБ " + config.entry_signal + ": педаль не лежить на прив'язаній ділянці колії");
            continue;
        }
        const auto pedal_span = std::find_if(pedal_spans->second.begin(), pedal_spans->second.end(),
                                             [&](const RouteBinding::Span& span) { return span.edge == pedal_edge; });
        if (pedal_span == pedal_spans->second.end()) continue;
        line->nab_detectors.push_back({entry, first, second, pedal->first, pedal->second, pedal_span->forward});
    }
    result.line = std::move(line);
    return result;
}

} // namespace openrts::signalling
