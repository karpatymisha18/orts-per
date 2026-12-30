#include <openrts/simulation/crossings.hpp>
#include <openrts/simulation/dispatcher.hpp>
#include <openrts/simulation/signals.hpp>

#include <algorithm>
#include <cmath>
#include <unordered_set>
#include <utility>
#include <string_view>

#include <glm/geometric.hpp>
#include <glm/vec2.hpp>

#include <openrts/simulation/speed_limits.hpp>
#include <openrts/simulation/track_geometry.hpp>
#include <openrts/simulation/track_traveller.hpp>
#include <openrts/simulation/train.hpp>

namespace openrts::simulation {
namespace {

[[nodiscard]] bool is_crossing_item(const formats::TrackItem& item) {
    return item.kind == formats::TrackItemKind::level_crossing;
}

[[nodiscard]] glm::dvec2 world_xz(const TrackPoint& point) {
    return glm::dvec2{point.tile_x * tile_size + point.x, point.tile_z * tile_size + point.z};
}

[[nodiscard]] std::uint8_t crossing_approach_direction(std::string_view name) {
    while (!name.empty() && name.front() == ' ') name.remove_prefix(1);
    while (!name.empty() && name.back() == ' ') name.remove_suffix(1);
    if (name == "1" || name.starts_with("ПН") || name.starts_with("Н") || name.starts_with("З1") ||
        name.starts_with("пн") || name.starts_with("н") || name.starts_with("з1")) return 2u;
    if (name == "2" || name.starts_with("ПЧ") || name.starts_with("Ч") || name.starts_with("З2") ||
        name.starts_with("пч") || name.starts_with("ч") || name.starts_with("з2")) return 1u;
    return 0u;
}

// A normal train signal is a candidate protector when the track path ahead
// reaches a crossing before another signal. Dedicated RTS/APK barrier scripts
// remain a fallback for non-NORMAL signal types.
[[nodiscard]] bool is_dedicated_crossing_head(const SignalHead& head) {
    if (!head.script) return false;
    const auto& name = head.script->name;
    return name == "zagrad" || name.starts_with("apk_zagraditelnij");
}

[[nodiscard]] bool is_crossing_protecting_head(const SignalHead& head) {
    // Every normal train signal facing a crossing is a candidate protector;
    // the track path links it only to the next crossing before the next signal.
    return (head.type && (head.type->function == formats::SignalFunction::normal ||
                              head.type->function == formats::SignalFunction::shunting)) ||
           is_dedicated_crossing_head(head);
}

} // namespace

CrossingSystem::CrossingSystem(const TrackNetwork& network, CrossingSettings settings)
    : network_(network), settings_(settings) {
    for (std::uint32_t n = 1; n < network_.node_count(); ++n) {
        const auto* node = network_.node(n);
        if (!node) continue;
        for (const auto& item : node->items) item_place_[item.item] = Place{.node = n, .offset = item.offset};
    }
}

void CrossingSystem::add(const formats::WorldObjectPlacement& object) {
    if (!formats::is_railway_level_crossing(object)) return;
    remove(object.uid);

    Crossing crossing;
    crossing.info.uid = object.uid;
    crossing.rail_items = object.rail_items;
    crossing.road_items = object.road_items;
    crossing.tracks = (std::max)(object.crossing_tracks, 1u);
    // A crossing belongs to a station only when one of its rail items shares
    // a TDB node with a named platform. Every other crossing is a line
    // crossing and must use train approach detection, not a dispatcher route.
    for (const auto rail : crossing.rail_items) {
        const auto place = item_place_.find(rail);
        if (place == item_place_.end()) continue;
        const auto* node = network_.node(place->second.node);
        if (!node) continue;
        crossing.station_track = std::any_of(node->items.begin(), node->items.end(), [&](const auto& placed) {
            if (placed.item >= network_.database().items.size()) return false;
            const auto& item = network_.database().items[placed.item];
            return item.kind == formats::TrackItemKind::platform && !item.station.empty();
        });
        if (crossing.station_track) break;
    }
    crossing.min_distance = (std::max)(static_cast<double>(object.crossing_parameters[1]), settings_.min_approach);
    crossing.close_time = object.crossing_parameters[0];
    crossing.close_distance = object.crossing_parameters[1];
    crossing.warn_time = object.crossing_timing[0];
    crossing.gate_time = object.crossing_timing[2];
    crossing.barrier_travel_time = std::clamp(static_cast<double>(object.crossing_timing[2]), 0.5, 30.0);
    recompute(crossing);
    crossing.barrier_travel_time = (std::max)(crossing.info.barrier_time, 0.5);

    for (const auto road : crossing.road_items) by_road_item_[road] = crossing.info.uid;
    for (const auto rail : crossing.rail_items) by_rail_item_[rail].push_back(crossing.info.uid);
    crossings_.emplace(crossing.info.uid, std::move(crossing));
    rebuild_max_approach();
}

void CrossingSystem::remove(const std::uint32_t uid) {
    const auto found = crossings_.find(uid);
    if (found == crossings_.end()) return;
    restore_manual_signal_block(found->second);
    for (const auto road : found->second.road_items) {
        const auto entry = by_road_item_.find(road);
        if (entry != by_road_item_.end() && entry->second == uid) by_road_item_.erase(entry);
    }
    for (const auto rail : found->second.rail_items) {
        const auto entry = by_rail_item_.find(rail);
        if (entry == by_rail_item_.end()) continue;
        std::erase(entry->second, uid);
        if (entry->second.empty()) by_rail_item_.erase(entry);
    }
    crossings_.erase(found);
    rebuild_max_approach();
}

void CrossingSystem::clear() {
    for (auto& [_, crossing] : crossings_) restore_manual_signal_block(crossing);
    saved_panel_signal_aspects_.clear();
    if (flash_system_) {
        for (const auto object : flashing_signal_objects_) flash_system_->set_crossing_repeater_flash(object, false);
        for (const auto head : interlocked_signal_heads_) {
            const auto saved = saved_signal_overrides_.find(head);
            if (saved != saved_signal_overrides_.end() && saved->second) flash_system_->set_override(head, *saved->second);
            else flash_system_->clear_override(head);
        }
    }
    flashing_signal_objects_.clear();
    interlocked_signal_heads_.clear();
    saved_signal_overrides_.clear();
    flash_system_ = nullptr;
    crossings_.clear();
    route_reserved_crossings_.clear();
    by_road_item_.clear();
    by_rail_item_.clear();
    headings_.clear();
    max_approach_ = 0.0;
}

void CrossingSystem::set_speed_limits(const SpeedLimits* limits) {
    if (limits == limits_) return;
    limits_ = limits;
    for (auto& [_, crossing] : crossings_) recompute(crossing);
    rebuild_max_approach();
}

void CrossingSystem::set_mode(const CrossingMode mode) {
    if (mode == settings_.mode) return;
    settings_.mode = mode;
    headings_.clear();
    for (auto& [_, crossing] : crossings_) {
        crossing.held = false;
        crossing.approach_now = false;
        crossing.occupied_now = false;
        crossing.warning = 0.0;
        crossing.eta = 1.0e9;
        crossing.release = 0.0;
        crossing.info.occupied = false;
        crossing.info.warned = false;
        crossing.info.closed = false;
        crossing.info.state = CrossingState::open;
        recompute(crossing);
    }
}

void CrossingSystem::recompute(Crossing& crossing) {
    // The crossing's length over the tracks: the greatest distance between
    // its rail items. Without placed items, one track's width plus margins.
    std::vector<glm::dvec2> points;
    for (const auto rail : crossing.rail_items) {
        const auto place = item_place_.find(rail);
        if (place == item_place_.end()) continue;
        if (const auto point = network_.point(place->second.node, place->second.offset)) {
            points.push_back(world_xz(*point));
        }
    }
    double length = 0.0;
    for (std::size_t i = 0; i < points.size(); ++i) {
        for (std::size_t j = i + 1; j < points.size(); ++j) length = (std::max)(length, glm::distance(points[i], points[j]));
    }
    if (length < 1.0) length = 2.5 * static_cast<double>(crossing.tracks);
    crossing.crossing_length = length;
    crossing.info.half_width = (std::max)(5.0, length * 0.5 + 2.5);
    crossing.info.barrier_time = settings_.mode == CrossingMode::rts ? (std::max)(crossing.gate_time, 0.1)
                                                                    : std::clamp(crossing.gate_time, 7.0, 9.0);

    // The real notice time: 0.72 * length + 35 s, plus 10 s when the
    // barriers fully cover the road (45 s here), with the 40 s minimum.
    const double notice = (std::max)(settings_.min_notice, 0.72 * length + settings_.notice_base);

    // The route's limit at the crossing, in either direction; the fallback
    // where the route gives none.
    double speed = 0.0;
    if (limits_) {
        for (const auto rail : crossing.rail_items) {
            const auto place = item_place_.find(rail);
            if (place == item_place_.end()) continue;
            for (const bool forward : {true, false}) {
                speed = (std::max)(speed, static_cast<double>(limits_->limit_at(
                                              place->second.node, place->second.offset, forward, TrainCategory::other)));
            }
        }
        if (speed <= 0.0) speed = limits_->route_limit();
    }
    if (speed <= 0.0) speed = settings_.fallback_speed;
    speed = std::clamp(speed, 10.0, 80.0);

    crossing.info.approach_length =
        std::clamp((std::max)({settings_.min_approach, crossing.min_distance, speed * notice}),
                   settings_.min_approach, settings_.max_approach);
    if (!crossing.held) crossing.info.state = CrossingState::open;
}

void CrossingSystem::rebuild_max_approach() {
    max_approach_ = 0.0;
    for (const auto& [_, crossing] : crossings_) max_approach_ = (std::max)(max_approach_, crossing.info.approach_length);
}

const CrossingSystem::Heading& CrossingSystem::follow(const Train& train, const double elapsed) {
    auto& heading = headings_[train.id()];
    heading.seen = true;
    const double speed = train.cars().front().velocity;
    heading.moving = std::abs(speed) > (heading.moving ? 0.02 : 0.05);
    if (heading.direction == 0.0f) {
        // Match upstream direction acquisition: accumulate signed travel until
        // the consist has moved turn_distance metres. This filters a spawn-time
        // velocity spike or coupler recoil without losing the actual direction.
        heading.back += speed * elapsed;
        if (std::abs(heading.back) < settings_.turn_distance) return heading;
        heading.direction = heading.back > 0.0 ? 1.0f : -1.0f;
        heading.back = 0.0;
        return heading;
    }
    heading.back = (std::max)(0.0, heading.back - speed * elapsed * heading.direction);
    if (heading.back >= settings_.turn_distance) {
        heading.direction = -heading.direction;
        heading.back = 0.0;
    }
    return heading;
}

void CrossingSystem::forget_gone() {
    std::erase_if(headings_, [](auto& entry) { return !std::exchange(entry.second.seen, false); });
}

void CrossingSystem::update(std::span<const Train* const> trains, const double elapsed) {
    if (settings_.mode == CrossingMode::rts) {
        update_rts(trains, elapsed);
    } else {
        update_approach(trains, elapsed);
    }
}

void CrossingSystem::update_approach(std::span<const Train* const> trains, const double elapsed) {
    for (auto& [_, crossing] : crossings_) {
        crossing.approach_now = false;
        crossing.occupied_now = false;
        crossing.approach_even_now = false;
        crossing.approach_odd_now = false;
        crossing.info.approach_distance = -1.0;
        crossing.eta = 1.0e9;
    }
    if (max_approach_ <= 0.0) return;

    const auto mark_approach = [&](const std::uint32_t item, const double distance, const float speed,
                                    const bool traversal_forward) {
        const auto found = by_rail_item_.find(item);
        if (found == by_rail_item_.end()) return;
        for (const auto uid : found->second) {
            const auto crossing = crossings_.find(uid);
            if (crossing == crossings_.end()) continue;
            if (distance > crossing->second.info.approach_length) continue;
            crossing->second.approach_now = true;
            // Keep the two approach detector indications independent. A train
            // approaching from one side must not illuminate both sides.
            crossing->second.approach_even_now = crossing->second.approach_even_now || traversal_forward;
            crossing->second.approach_odd_now = crossing->second.approach_odd_now || !traversal_forward;
            if (crossing->second.info.approach_distance < 0.0 || distance < crossing->second.info.approach_distance)
                crossing->second.info.approach_distance = distance;
            const double eta = distance / (std::max)(std::abs(static_cast<double>(speed)), 0.1);
            crossing->second.eta = (std::min)(crossing->second.eta, eta);
        }
    };
    const auto mark_occupied = [&](const std::uint32_t item) {
        const auto found = by_rail_item_.find(item);
        if (found == by_rail_item_.end()) return;
        for (const auto uid : found->second) {
            const auto crossing = crossings_.find(uid);
            if (crossing != crossings_.end()) crossing->second.occupied_now = true;
        }
    };

    for (const auto* train : trains) {
        if (!train || !train->placed() || train->cars().empty()) continue;
        const float speed = train->cars().front().velocity; // towards the train front
        const auto front = train->front_end();
        const auto rear = train->rear_end();
        // Determine occupation from every car's actual track position, not
        // from a single consist end. A long train, a backing move, or a car
        // straddling a node boundary must still occupy the crossing.
        const auto centres = train->car_centres();
        for (std::size_t car = 0; car < centres.size() && car < train->cars().size(); ++car) {
            const auto& centre = centres[car];
            const auto* definition = train->cars()[car].definition;
            const double half_length = definition ? static_cast<double>(definition->length) * 0.5 : 10.0;
            const double extent = (std::max)(5.0, half_length + 5.0);
            for (const bool forward : {centre.forward(), !centre.forward()}) {
                const auto under = look_ahead(network_, centre.node(), centre.offset(), forward, extent, is_crossing_item);
                for (const auto& item : under.items) mark_occupied(item.item);
            }
        }

        // A train that has not moved since it appeared has no side to look
        // towards: it holds a crossing only by standing on it. Otherwise a
        // consist placed 500 m before a crossing would keep it closed for the
        // whole session, just because its front faces that way.
        // Confirm direction by travelled distance, not instantaneous speed:
        // coupler recoil at a stop must not re-trigger a crossing behind.
        const float direction = follow(*train, elapsed).direction;
        if (direction == 0.0f) continue;

        // Select the physically leading end from the confirmed direction
        // of travel. In reverse, the rear of the consist leads; using
        // Train::leading_end() alone follows the consist's facing orientation
        // and misses backing movements into a crossing.
        const auto lead = direction >= 0.0f ? front : rear;
        if (lead) {
            const bool forward = direction >= 0.0f ? lead->forward() : !lead->forward();
            const auto ahead = look_ahead(network_, lead->node(), lead->offset(), forward, max_approach_, is_crossing_item);
            for (const auto& item : ahead.items) mark_approach(item.item, item.distance, speed, forward);
        }
    }

    forget_gone();

    for (auto& [_, crossing] : crossings_) {
        const bool active = crossing.approach_now || crossing.occupied_now;
        crossing.info.occupied = crossing.occupied_now;
        if (crossing.occupied_now) crossing.info.approach_distance = 0.0;
        if (crossing.approach_even_now) crossing.sensor_even_held = true;
        if (crossing.approach_odd_now) crossing.sensor_odd_held = true;
        if (active) {
            // Entering the approach section lights the crossing at once; the
            // barriers start lowering after the warning delay. A train already
            // on the crossing, or too close to wait, closes it at once.
            crossing.held = true;
            crossing.release = 0.0;
            crossing.info.warned = true;
            if (!crossing.info.closed) {
                const bool close_now =
                    crossing.occupied_now || crossing.eta <= settings_.warning_delay + 9.0;
                if (!close_now) crossing.warning += elapsed;
                if (close_now || crossing.warning >= settings_.warning_delay) {
                    crossing.info.closed = true;
                    crossing.info.state = CrossingState::closed;
                } else {
                    crossing.info.closed = false;
                    crossing.info.state = CrossingState::warned;
                }
            } else {
                crossing.info.closed = true;
                crossing.info.state = CrossingState::closed;
            }
        } else if (crossing.held) {
            crossing.release += elapsed;
            if (crossing.release >= settings_.release_delay) {
                crossing.held = false;
                crossing.release = 0.0;
                crossing.warning = 0.0;
                crossing.info.warned = false;
                crossing.info.closed = false;
                crossing.info.state = CrossingState::open;
                crossing.sensor_even_held = false;
                crossing.sensor_odd_held = false;
            } else {
                crossing.info.warned = true;
                crossing.info.state = crossing.info.closed ? CrossingState::closed : CrossingState::warned;
            }
        } else {
            crossing.warning = 0.0;
            crossing.info.warned = false;
            crossing.info.closed = false;
            crossing.info.state = CrossingState::open;
            crossing.sensor_even_held = false;
            crossing.sensor_odd_held = false;
        }
        // Detector lamps are latched to the occupied approach block. They do
        // not follow a one-frame look-ahead hit: retain the detected direction
        // until the train has cleared the crossing and the release timer expires.
        crossing.info.approach_even = crossing.sensor_even_held;
        crossing.info.approach_odd = crossing.sensor_odd_held;
    }
}

void CrossingSystem::update_rts(std::span<const Train* const> trains, const double elapsed) {
    struct Mark {
        double time = 1.0e9;
        double distance = 1.0e9;
    };
    // RTS keeps one mark per crossing item, the nearest train's: its time and
    // distance are taken together. A map of separate minima could combine one
    // train's time with another's distance and close a crossing RTS leaves
    // open.
    std::unordered_map<std::uint64_t, Mark> marks;
    const auto mark_key = [](const std::uint32_t uid, const std::uint32_t item) {
        return (static_cast<std::uint64_t>(uid) << 32) | item;
    };
    for (auto& [_, crossing] : crossings_) {
        crossing.occupied_now = false;
        crossing.approach_even_now = false;
        crossing.approach_odd_now = false;
    }

    // The approach side comes from the protecting signal's RTSDB name, not
    // from a train number or its consist label. Match the signal head to the
    // direction in which this train is travelling over the crossing.
    const auto mark_direction = [&](const std::uint32_t item, const bool traversal_forward) {
        const auto found = by_rail_item_.find(item);
        if (found == by_rail_item_.end() || !signal_namer_ || !flash_system_) return;
        const auto& heads = flash_system_->heads();
        for (const auto uid : found->second) {
            const auto crossing = crossings_.find(uid);
            if (crossing == crossings_.end()) continue;
            if (!crossing->second.station_track) {
                // On the open line, detector direction is derived from actual
                // train travel. No signal name, station route, or dispatcher
                // authority is required.
                crossing->second.approach_even_now =
                    crossing->second.approach_even_now || traversal_forward;
                crossing->second.approach_odd_now =
                    crossing->second.approach_odd_now || !traversal_forward;
                continue;
            }
            for (const auto signal_item : crossing->second.info.protecting_signal_items) {
                const auto head = std::find_if(heads.begin(), heads.end(), [&](const SignalHead& candidate) {
                    return candidate.placed && candidate.track_item == signal_item && candidate.forward == traversal_forward;
                });
                if (head == heads.end()) continue;
                const auto direction = crossing_approach_direction(signal_namer_(signal_item));
                crossing->second.approach_even_now = crossing->second.approach_even_now || (direction & 1u) != 0;
                crossing->second.approach_odd_now = crossing->second.approach_odd_now || (direction & 2u) != 0;
            }
        }
    };

    const auto mark = [&](const std::uint32_t item, const double time, const double distance) {
        const auto found = by_rail_item_.find(item);
        if (found == by_rail_item_.end()) return;
        for (const auto uid : found->second) {
            auto [entry, inserted] = marks.try_emplace(mark_key(uid, item), Mark{time, distance});
            if (!inserted && distance < entry->second.distance) entry->second = Mark{time, distance};
        }
    };
    const auto mark_occupied = [&](const std::uint32_t item) {
        const auto found = by_rail_item_.find(item);
        if (found == by_rail_item_.end()) return;
        for (const auto uid : found->second) {
            const auto crossing = crossings_.find(uid);
            if (crossing != crossings_.end()) crossing->second.occupied_now = true;
        }
        mark(item, 0.0, -1.0); // every crossing of the item at once
    };

    for (const auto* train : trains) {
        if (!train || !train->placed() || train->cars().empty()) continue;
        const float speed = train->cars().front().velocity;
        const auto front = train->front_end();
        const auto rear = train->rear_end();
        const auto& heading = follow(*train, elapsed);
        const float way = heading.moving && speed * heading.direction > 0.0f ? heading.direction : 0.0f;
        if (way > 0.0f && front) {
            const bool traversal_forward = front->forward();
            const auto ahead = look_ahead(network_, front->node(), front->offset(), traversal_forward, max_approach_, is_crossing_item);
            for (const auto& item : ahead.items) {
                mark(item.item, item.distance / speed, item.distance);
                mark_direction(item.item, traversal_forward);
            }
        } else if (way < 0.0f && rear) {
            const bool traversal_forward = !rear->forward();
            const auto ahead = look_ahead(network_, rear->node(), rear->offset(), traversal_forward, max_approach_, is_crossing_item);
            for (const auto& item : ahead.items) {
                mark(item.item, item.distance / -speed, item.distance);
                mark_direction(item.item, traversal_forward);
            }
        }
        // Occupancy is measured at each car centre in both track directions.
        // This is independent of signal/approach marks: a train physically on
        // the crossing always demands closure, even if no protecting signal
        // was matched or the consist is backing across a node boundary.
        const auto centres = train->car_centres();
        for (std::size_t car = 0; car < centres.size() && car < train->cars().size(); ++car) {
            const auto& centre = centres[car];
            const auto* definition = train->cars()[car].definition;
            const double half_length = definition ? static_cast<double>(definition->length) * 0.5 : 10.0;
            const double extent = (std::max)(5.0, half_length + 5.0);
            for (const bool forward : {centre.forward(), !centre.forward()}) {
                const auto under = look_ahead(network_, centre.node(), centre.offset(), forward, extent, is_crossing_item);
                for (const auto& item : under.items) {
                    mark_occupied(item.item);
                    if (way != 0.0f) {
                        const bool traversal_forward = way > 0.0f && front ? front->forward() : rear ? !rear->forward() : forward;
                        mark_direction(item.item, traversal_forward);
                    }
                }
            }
        }
    }

    const double dt = (std::max)(0.0, elapsed);
    forget_gone();

    for (auto& [uid, crossing] : crossings_) {
        if (crossing.closing_flash_remaining > 0.0)
            crossing.closing_flash_remaining = (std::max)(0.0, crossing.closing_flash_remaining - dt);
        const bool was_closed = crossing.info.closed;
        bool closed = false;
        bool warned = false;
        double nearest_eta = 1.0e9;
        crossing.info.approach_distance = crossing.occupied_now ? 0.0 : -1.0;
        for (const auto rail : crossing.rail_items) {
            const auto entry = marks.find(mark_key(uid, rail));
            if (entry == marks.end()) continue;
            if (entry->second.distance >= 0.0 &&
                (crossing.info.approach_distance < 0.0 || entry->second.distance < crossing.info.approach_distance))
                crossing.info.approach_distance = entry->second.distance;
            nearest_eta = (std::min)(nearest_eta, entry->second.time);
            if (entry->second.time < crossing.close_time || entry->second.distance < crossing.close_distance) closed = true;
            if (entry->second.time < crossing.warn_time) warned = true;
        }
        // Line crossings run from physical train detection alone. They do not
        // wait for a dispatcher route or a signal-controlled station path:
        // entering the calculated approach section starts the warning, and
        // the barriers close when the train is too close to wait.
        if (!crossing.station_track) {
            const bool approach = crossing.info.approach_distance >= 0.0 &&
                                  crossing.info.approach_distance <= crossing.info.approach_length;
            crossing.info.train_approaching = approach;
            crossing.info.occupied = crossing.occupied_now;
            if (crossing.approach_even_now) crossing.sensor_even_held = true;
            if (crossing.approach_odd_now) crossing.sensor_odd_held = true;
            if (approach || crossing.occupied_now) {
                crossing.held = true;
                crossing.release = 0.0;
                crossing.info.warned = true;
                if (!crossing.info.closed) {
                    const bool close_now = crossing.occupied_now ||
                        nearest_eta <= settings_.warning_delay + 9.0;
                    if (!close_now) crossing.warning += dt;
                    if (close_now || crossing.warning >= settings_.warning_delay) {
                        crossing.info.closed = true;
                        crossing.info.state = CrossingState::closed;
                    } else {
                        crossing.info.closed = false;
                        crossing.info.state = CrossingState::warned;
                    }
                } else {
                    crossing.info.closed = true;
                    crossing.info.state = CrossingState::closed;
                }
            } else if (crossing.held) {
                crossing.release += dt;
                if (crossing.release >= settings_.release_delay) {
                    crossing.held = false;
                    crossing.release = 0.0;
                    crossing.warning = 0.0;
                    crossing.sensor_even_held = false;
                    crossing.sensor_odd_held = false;
                    crossing.info.warned = false;
                    crossing.info.closed = false;
                    crossing.info.state = CrossingState::open;
                }
            } else {
                crossing.warning = 0.0;
                crossing.sensor_even_held = false;
                crossing.sensor_odd_held = false;
                crossing.info.warned = false;
                crossing.info.closed = false;
                crossing.info.state = CrossingState::open;
            }
            crossing.info.approach_even = crossing.sensor_even_held;
            crossing.info.approach_odd = crossing.sensor_odd_held;
            continue;
        }
        crossing.info.occupied = crossing.occupied_now;
        if (crossing.approach_even_now) crossing.sensor_even_held = true;
        if (crossing.approach_odd_now) crossing.sensor_odd_held = true;
        if (!closed && !warned && !crossing.occupied_now) {
            crossing.sensor_even_held = false;
            crossing.sensor_odd_held = false;
        }
        crossing.info.approach_even = crossing.sensor_even_held;
        crossing.info.approach_odd = crossing.sensor_odd_held;
        crossing.info.closed = closed;
        if (closed && !was_closed) crossing.closing_flash_remaining = 8.0;
        // openRTS's CrossingState has no "closed without warning": every
        // closed crossing also reports warned. With the route's usual timings
        // (warning longer than the closing time) RTS has both anyway.
        crossing.info.warned = closed || warned;
        crossing.info.state = closed ? CrossingState::closed
                              : warned ? CrossingState::warned
                                       : CrossingState::open;
        crossing.held = false;
        crossing.warning = 0.0;
        crossing.release = 0.0;
    }
}

void CrossingSystem::update_panel_signal_interlocks(SignalSystem* signals) {
    if (!signals || !signals->dispatched()) return;

    std::unordered_set<std::uint32_t> desired_units;
    for (const auto& [_, crossing] : crossings_) {
        if (!crossing.info.closed) continue;
        glm::dvec2 sum{0.0, 0.0};
        std::size_t count = 0;
        for (const auto rail : crossing.rail_items) {
            const auto place = item_place_.find(rail);
            if (place == item_place_.end()) continue;
            const auto point = network_.point(place->second.node, place->second.offset);
            if (!point) continue;
            sum += world_xz(*point);
            ++count;
        }
        if (count == 0) continue;
        const auto centre = sum / static_cast<double>(count);
        for (const auto& head : signals->heads()) {
            if (!head.placed || !head.type ||
                head.type->function != formats::SignalFunction::normal) continue;
            const auto point = network_.point(head.node, head.offset);
            if (!point || glm::distance(world_xz(*point), centre) > 500.0) continue;
            const auto unit = signals->unit_of_item(head.track_item);
            if (unit && signals->unit_pinned(*unit)) desired_units.insert(*unit);
        }
    }

    for (const auto& [unit, aspect] : saved_panel_signal_aspects_) {
        if (!desired_units.contains(unit)) signals->hold_aspect(unit, aspect, true);
    }
    for (const auto unit : desired_units) {
        if (saved_panel_signal_aspects_.contains(unit)) continue;
        saved_panel_signal_aspects_.emplace(unit, signals->unit_aspect(unit));
    }
    for (const auto unit : desired_units)
        // STOP is dark on some route signal types; STOP_AND_PROCEED is the
        // red-lit restrictive indication available to those heads.
        signals->hold_aspect(unit, formats::SignalAspect::stop_and_proceed, true);

    for (auto it = saved_panel_signal_aspects_.begin(); it != saved_panel_signal_aspects_.end();) {
        if (!desired_units.contains(it->first)) it = saved_panel_signal_aspects_.erase(it);
        else ++it;
    }
}

void CrossingSystem::set_signal_namer(std::function<std::string(std::uint32_t)> namer) {
    signal_namer_ = std::move(namer);
}

void CrossingSystem::restore_manual_signal_block(Crossing& crossing) {
    if (flash_system_ && flash_system_->dispatched()) {
        for (const auto& [unit, aspect] : saved_panel_signal_aspects_)
            flash_system_->hold_aspect(unit, aspect, true);
        saved_panel_signal_aspects_.clear();

        if (crossing.manual_signal_block) {
            refresh_signal_links(flash_system_);
            std::unordered_set<std::uint32_t> units;
            for (const auto item : crossing.info.protecting_signal_items) {
                if (const auto unit = flash_system_->unit_of_item(item)) units.insert(*unit);
            }
            for (const auto unit : units) flash_system_->restore_defaults(unit);
        }
    }
    crossing.manual_signal_block = false;
    crossing.info.signal_blocked = false;
}

void CrossingSystem::refresh_signal_links(SignalSystem* signals) {
    for (auto& [_, crossing] : crossings_) crossing.info.protecting_signal_items.clear();
    if (!signals || max_approach_ <= 0.0) return;

    // A crossing is protected by the railway signals in its physical
    // neighbourhood, not only by heads that happen to face it along the same
    // vector-node path. Real stations often have parallel tracks and signals
    // on both sides of the road crossing.
    std::unordered_map<std::uint32_t, glm::dvec2> crossing_centres;
    for (const auto& [uid, crossing] : crossings_) {
        glm::dvec2 sum{0.0, 0.0};
        std::size_t count = 0;
        for (const auto rail : crossing.rail_items) {
            const auto place = item_place_.find(rail);
            if (place == item_place_.end()) continue;
            const auto point = network_.point(place->second.node, place->second.offset);
            if (!point) continue;
            sum += world_xz(*point);
            ++count;
        }
        if (count != 0) crossing_centres.emplace(uid, sum / static_cast<double>(count));
    }

    const auto add_link = [&](Crossing& crossing, const std::uint32_t signal_item) {
        auto& items = crossing.info.protecting_signal_items;
        if (std::find(items.begin(), items.end(), signal_item) == items.end())
            items.push_back(signal_item);
    };

    for (const auto& head : signals->heads()) {
        if (!head.placed || !is_crossing_protecting_head(head)) continue;

        // Keep topology-based association for exact same-track protection.
        const auto path = look_ahead(
            network_, head.node, head.offset, head.forward, max_approach_,
            [](const formats::TrackItem& item) {
                return item.kind == formats::TrackItemKind::level_crossing ||
                       item.kind == formats::TrackItemKind::signal;
            });
        for (const auto& item : path.items) {
            if (item.item == head.track_item) continue;
            if (item.item < network_.database().items.size() &&
                network_.database().items[item.item].kind == formats::TrackItemKind::signal) break;
            const auto linked = by_rail_item_.find(item.item);
            if (linked == by_rail_item_.end()) continue;
            for (const auto uid : linked->second) {
                const auto crossing = crossings_.find(uid);
                if (crossing == crossings_.end() || item.distance > crossing->second.info.approach_length) continue;
                add_link(crossing->second, head.track_item);
            }
        }

        // Add every nearby normal/dedicated railway signal, regardless of
        // facing direction or which parallel track it belongs to. The
        // crossing's calculated approach length is the spatial search radius.
        const auto signal_point = network_.point(head.node, head.offset);
        if (!signal_point) continue;
        const auto signal_xz = world_xz(*signal_point);
        for (auto& [uid, crossing] : crossings_) {
            const auto centre = crossing_centres.find(uid);
            if (centre == crossing_centres.end()) continue;
            if (glm::distance(signal_xz, centre->second) <= crossing.info.approach_length)
                add_link(crossing, head.track_item);
        }
    }

    for (auto& [_, crossing] : crossings_)
        std::sort(crossing.info.protecting_signal_items.begin(), crossing.info.protecting_signal_items.end());
}

void CrossingSystem::update_repeater_flashing(SignalSystem* signals) {
    if (!signals) {
        for (auto& [_, crossing] : crossings_) crossing.repeater_objects.clear();
        return;
    }

    // Build the repeater association from the actual signal objects linked
    // to this crossing. This also works in RTS mode, whose train-detection
    // path does not walk the openRTS approach sections.
    for (auto& [_, crossing] : crossings_) crossing.repeater_objects.clear();
    for (const auto& head : signals->heads()) {
        if (!head.placed || !head.type) continue;
        bool protects_crossing = false;
        for (const auto& [_, crossing] : crossings_) {
            if (std::find(crossing.info.protecting_signal_items.begin(),
                          crossing.info.protecting_signal_items.end(), head.track_item) !=
                crossing.info.protecting_signal_items.end()) {
                protects_crossing = true;
                break;
            }
        }
        if (!protects_crossing) continue;
        const bool object_has_repeater = std::any_of(signals->heads().begin(), signals->heads().end(),
            [&](const SignalHead& candidate) {
                return candidate.object == head.object && candidate.type &&
                       candidate.type->function == formats::SignalFunction::repeater;
            });
        if (!object_has_repeater) continue;
        for (auto& [_, crossing] : crossings_) {
            if (std::find(crossing.info.protecting_signal_items.begin(),
                          crossing.info.protecting_signal_items.end(), head.track_item) ==
                crossing.info.protecting_signal_items.end()) continue;
            auto& objects = crossing.repeater_objects;
            if (std::find(objects.begin(), objects.end(), head.object) == objects.end())
                objects.push_back(head.object);
        }
    }

    // Flash during the warning and throughout the physical gate movement
    // (both lowering and raising). Keep the repeater steady once fully down.
    std::unordered_set<std::uint32_t> desired_objects;
    for (const auto& [_, crossing] : crossings_) {
        if (!crossing.info.closing_pending && crossing.closing_flash_remaining <= 0.0) continue;
        for (const auto object : crossing.repeater_objects) desired_objects.insert(object);
    }
    for (const auto object : flashing_signal_objects_) {
        if (!desired_objects.contains(object)) signals->set_crossing_repeater_flash(object, false);
    }
    for (const auto object : desired_objects) {
        if (!flashing_signal_objects_.contains(object)) signals->set_crossing_repeater_flash(object, true);
    }
    flashing_signal_objects_ = std::move(desired_objects);

    // Repeater flashing is a render-only overlay. Do not override the
    // repeater's aspect: its RTS script remains authoritative.
}

void CrossingSystem::update_rts_zg_interlocking(SignalSystem* signals) {
    std::unordered_set<std::uint32_t> desired_interlocks;
    std::unordered_set<std::uint32_t> signal_interlocked_crossings;

    if (signals) {
        // Match the 0.71 implementation: walk forward from each protecting
        // signal, stop at the next signal, and associate only crossings in
        // that signal's controlled section and approach distance.
        for (const auto& head : signals->heads()) {
            if (!head.placed || !is_crossing_protecting_head(head)) continue;
            const auto protected_path = look_ahead(
                network_, head.node, head.offset, head.forward, max_approach_,
                [](const formats::TrackItem& item) {
                    return item.kind == formats::TrackItemKind::level_crossing ||
                           item.kind == formats::TrackItemKind::signal;
                });
            bool protects_route_crossing = false;
            std::vector<std::uint32_t> protected_crossings;
            for (const auto& item : protected_path.items) {
                if (item.item == head.track_item) continue;
                if (item.item < network_.database().items.size() &&
                    network_.database().items[item.item].kind == formats::TrackItemKind::signal) break;
                const auto linked = by_rail_item_.find(item.item);
                if (linked == by_rail_item_.end()) continue;
                for (const auto uid : linked->second) {
                    const auto crossing = crossings_.find(uid);
                    if (crossing == crossings_.end() || !crossing->second.info.zg_enabled ||
                        item.distance > crossing->second.info.approach_length) continue;
                    const auto& c = crossing->second;
                    if (c.emergency_open || c.manual_signal_block ||
                        ((c.route_reserved_now || c.signal_demand_now || c.signal_interlock_pending) &&
                         !c.info.barriers_fully_closed)) {
                        protects_route_crossing = true;
                        protected_crossings.push_back(uid);
                    }
                }
            }
            if (!protects_route_crossing) continue;
            for (const auto uid : protected_crossings) signal_interlocked_crossings.insert(uid);
            if (const auto unit = signals->unit_of_item(head.track_item)) {
                for (const auto unit_head : signals->unit_heads(*unit)) desired_interlocks.insert(unit_head);
            } else {
                const auto index = static_cast<std::uint32_t>(&head - signals->heads().data());
                desired_interlocks.insert(index);
            }
        }

        for (const auto head : interlocked_signal_heads_) {
            if (desired_interlocks.contains(head)) continue;
            const auto saved = saved_signal_overrides_.find(head);
            if (saved != saved_signal_overrides_.end() && saved->second)
                signals->set_override(head, *saved->second);
            else
                signals->clear_override(head);
            saved_signal_overrides_.erase(head);
        }
        for (const auto head : desired_interlocks) {
            if (interlocked_signal_heads_.contains(head)) continue;
            const auto* previous = signals->override_of(head);
            saved_signal_overrides_[head] = previous ? std::optional<SignalOverride>(*previous) : std::nullopt;
            SignalOverride stop;
            stop.aspect = formats::SignalAspect::stop;
            signals->set_override(head, stop);
        }
    } else {
        interlocked_signal_heads_.clear();
        saved_signal_overrides_.clear();
        for (auto& [_, crossing] : crossings_) crossing.info.signal_blocked = false;
        return;
    }

    interlocked_signal_heads_ = std::move(desired_interlocks);
    for (auto& [uid, crossing] : crossings_)
        crossing.info.signal_blocked = signal_interlocked_crossings.contains(uid);
}

void CrossingSystem::update(const std::span<const Train* const> trains, const double elapsed, SignalSystem* signals, const Dispatcher* dispatcher) {
    if (signals != flash_system_) {
        if (flash_system_) {
            if (flash_system_->dispatched()) {
                for (const auto& [unit, aspect] : saved_panel_signal_aspects_)
                    flash_system_->hold_aspect(unit, aspect, true);
            }
            saved_panel_signal_aspects_.clear();
            for (const auto object : flashing_signal_objects_) flash_system_->set_crossing_repeater_flash(object, false);
            for (const auto head : interlocked_signal_heads_) {
                const auto saved = saved_signal_overrides_.find(head);
                if (saved != saved_signal_overrides_.end() && saved->second)
                    flash_system_->set_override(head, *saved->second);
                else
                    flash_system_->clear_override(head);
            }
        }
        flashing_signal_objects_.clear();
        interlocked_signal_heads_.clear();
        saved_signal_overrides_.clear();
        flash_system_ = signals;
    }
    refresh_signal_links(signals);
    if (settings_.mode == CrossingMode::rts) {
        update_rts(trains, elapsed);
        update_rts_zg_interlocking(signals);
        update_repeater_flashing(signals);
        update_panel_signal_interlocks(signals);
        return;
    }
    for (auto& [_, crossing] : crossings_) {
        crossing.info.signal_controls_available = signals && signals->dispatched();
        if (!signals) crossing.info.signal_blocked = false;
        crossing.approach_now = false;
        crossing.moving_approach_now = false;
        crossing.approach_even_now = false;
        crossing.approach_odd_now = false;
        crossing.signal_zone_now = false;
        crossing.route_reserved_now = route_reserved_crossings_.contains(crossing.info.uid);
        crossing.occupied_now = false;
        crossing.signal_demand_now = false;
    }
    if (max_approach_ <= 0.0) return;

    const auto mark_approach = [&](const std::uint32_t item, const double distance, const bool moving,
                                   const std::uint8_t approach_direction) {
        const auto found = by_rail_item_.find(item);
        if (found == by_rail_item_.end()) return;
        for (const auto uid : found->second) {
            const auto crossing = crossings_.find(uid);
            if (crossing != crossings_.end() && distance <= crossing->second.info.approach_length) {
                crossing->second.approach_now = true;
                crossing->second.moving_approach_now = crossing->second.moving_approach_now || moving;
                crossing->second.approach_even_now = crossing->second.approach_even_now || (approach_direction & 1u) != 0;
                crossing->second.approach_odd_now = crossing->second.approach_odd_now || (approach_direction & 2u) != 0;
            }
        }
    };
    const auto mark_occupied = [&](const std::uint32_t item) {
        const auto found = by_rail_item_.find(item);
        if (found == by_rail_item_.end()) return;
        for (const auto uid : found->second) {
            const auto crossing = crossings_.find(uid);
            if (crossing != crossings_.end()) crossing->second.occupied_now = true;
        }
    };

    const auto mark_signal_zone = [&](const std::uint32_t signal_item, const bool traversal_forward) {
        if (!signals) return;
        const auto& heads = signals->heads();
        const auto head = std::find_if(heads.begin(), heads.end(), [&](const SignalHead& candidate) {
            // Looking backwards from the train: the protecting signal faces
            // toward the train, opposite to the direction we walked.
            return candidate.placed && is_crossing_protecting_head(candidate) && candidate.track_item == signal_item &&
                   candidate.forward != traversal_forward;
        });
        if (head == heads.end()) return;

        const auto protected_path = look_ahead(
            network_, head->node, head->offset, head->forward, max_approach_,
            [](const formats::TrackItem& item) {
                return item.kind == formats::TrackItemKind::level_crossing ||
                       item.kind == formats::TrackItemKind::signal;
            });
        for (const auto& item : protected_path.items) {
            if (item.item == signal_item) continue;
            if (item.item < network_.database().items.size() &&
                network_.database().items[item.item].kind == formats::TrackItemKind::signal) {
                // The next signal ends this signal's controlled section.
                break;
            }
            const auto found = by_rail_item_.find(item.item);
            if (found == by_rail_item_.end()) continue;
            for (const auto uid : found->second) {
                const auto crossing = crossings_.find(uid);
                if (crossing == crossings_.end() || item.distance > crossing->second.info.approach_length) continue;
                crossing->second.signal_zone_now = true;
                if (signal_namer_) {
                    const auto direction = crossing_approach_direction(signal_namer_(signal_item));
                    crossing->second.approach_even_now = crossing->second.approach_even_now || (direction & 1u) != 0;
                    crossing->second.approach_odd_now = crossing->second.approach_odd_now || (direction & 2u) != 0;
                }
                auto& objects = crossing->second.repeater_objects;
                if (std::find(objects.begin(), objects.end(), head->object) == objects.end())
                    objects.push_back(head->object);
            }
        }
    };

    for (const auto* train : trains) {
        if (!train || !train->placed() || train->cars().empty()) continue;

        // A crossing on the dispatcher's currently established authority is
        // protected even before the train physically enters its approach zone.
        // This covers station and shunting paths as well as main-line routes.
        if (dispatcher) {
            const auto* route = dispatcher->route(train->id());
            const auto* progress = dispatcher->progress(train->id());
            if (route && progress && progress->on_route && progress->leg < route->legs.size()) {
                const auto& leg = route->legs[progress->leg];
                const double authority = (std::min)(progress->authority,
                    progress->head + dispatcher->settings().horizon);
                // A route that has not reserved any track ahead is not a
                // crossing command. In particular, placing a train at a
                // station exit must not close a crossing at the current head.
                for (auto& [_, crossing] : crossings_) {
                    for (const auto rail : crossing.rail_items) {
                        const auto place = item_place_.find(rail);
                        if (place == item_place_.end()) continue;
                        for (const auto& span : leg.spans) {
                            if (span.node != place->second.node) continue;
                            const double offset = place->second.offset;
                            double distance = -1.0;
                            if (span.forward && offset >= span.from - 0.01 && offset <= span.to + 0.01) {
                                distance = span.start + offset - span.from;
                            } else if (!span.forward && offset <= span.from + 0.01 && offset >= span.to - 0.01) {
                                distance = span.start + span.from - offset;
                            }
                            if (distance > progress->head + 0.5 && distance <= authority + 0.5) {
                                crossing.route_reserved_now = true;
                                break;
                            }
                        }
                        if (crossing.route_reserved_now) break;
                    }
                }
            }
        }

        const float speed = train->cars().front().velocity;
        const auto front = train->front_end();
        const auto rear = train->rear_end();

        // Occupancy is a physical condition, not a movement condition. Detect
        // a stationary consist first; otherwise the direction==0 fast path
        // below would let emergency road release raise barriers under it.
        if (rear) {
            const auto under = look_ahead(
                network_, rear->node(), rear->offset(), rear->forward(), train->length(), is_crossing_item);
            for (const auto& item : under.items) mark_occupied(item.item);
        }

        const float direction = follow(*train, elapsed).direction;
        if (direction == 0.0f) continue;

        const auto lead = direction >= 0.0f ? front : rear;
        if (lead) {
            const bool forward = direction >= 0.0f ? lead->forward() : !lead->forward();
            const auto ahead = look_ahead(
                network_, lead->node(), lead->offset(), forward, max_approach_,
                [](const formats::TrackItem& item) {
                    return item.kind == formats::TrackItemKind::level_crossing ||
                           item.kind == formats::TrackItemKind::signal;
                });
            const bool moving_toward = std::abs(speed) > 0.05f && speed * direction > 0.0f;
            std::uint8_t approach_direction = 0u;
            for (const auto& item : ahead.items) {
                if (item.item < network_.database().items.size() &&
                    network_.database().items[item.item].kind == formats::TrackItemKind::signal) {
                    if (signal_namer_ && signals) {
                        const auto& heads = signals->heads();
                        const auto protecting = std::find_if(heads.begin(), heads.end(), [&](const SignalHead& head) {
                            return head.placed && head.track_item == item.item &&
                                   head.forward != item.facing_forward && is_crossing_protecting_head(head);
                        });
                        if (protecting != heads.end())
                            approach_direction = crossing_approach_direction(signal_namer_(item.item));
                    }
                    continue;
                }
                mark_approach(item.item, item.distance, moving_toward, approach_direction);
            }

            // A train is in a signal-controlled zone after passing the protecting
            // signal and before the next signal, on the currently selected route.
            const auto behind = look_ahead(
                network_, lead->node(), lead->offset(), !forward, max_approach_,
                [](const formats::TrackItem& item) { return item.kind == formats::TrackItemKind::signal; });
            for (const auto& item : behind.items) mark_signal_zone(item.item, item.facing_forward);
        }
    }

    // A dedicated RTS/APK crossing-protection head in OPEN mode requests
    // closure. An ordinary train signal is linked to the crossing for route
    // authority and STOP interlocking, but its permissive aspect alone must
    // not close an otherwise empty crossing.
    if (signals) {
        for (const auto& head : signals->heads()) {
            if (!head.placed || !is_crossing_protecting_head(head)) continue;
            const auto path = look_ahead(
                network_, head.node, head.offset, head.forward, max_approach_,
                [](const formats::TrackItem& item) {
                    return item.kind == formats::TrackItemKind::level_crossing ||
                           item.kind == formats::TrackItemKind::signal;
                });
            const auto unit = signals->unit_of_item(head.track_item);
            const bool open_mode = signals->dispatched() && unit &&
                                   signals->unit_mode(*unit) == UnitMode::open;
            const bool permissive = head.aspect() > formats::SignalAspect::stop;
            if (!open_mode && !permissive) continue;
            for (const auto& item : path.items) {
                if (item.item == head.track_item) continue;
                if (item.item < network_.database().items.size() &&
                    network_.database().items[item.item].kind == formats::TrackItemKind::signal) break;
                const auto linked = by_rail_item_.find(item.item);
                if (linked == by_rail_item_.end()) continue;
                for (const auto uid : linked->second) {
                    const auto crossing = crossings_.find(uid);
                    if (crossing == crossings_.end() ||
                        item.distance > crossing->second.info.approach_length) continue;
                    // A permissive aspect by itself is not a crossing command:
                    // signals may remain permissive while no train is approaching.
                    // Require an actual train/route demand to prevent autonomous cycling.
                    const auto& target = crossing->second;
                    const bool train_or_route_demand = target.approach_now || target.signal_zone_now ||
                                                        target.route_reserved_now || target.occupied_now;
                    const bool signal_requests_crossing = train_or_route_demand &&
                        ((is_dedicated_crossing_head(head) && open_mode) ||
                         (!is_dedicated_crossing_head(head) && permissive && target.info.zg_enabled));
                    if (!signal_requests_crossing) continue;
                    // The signal facing the train is beyond the crossing. Its
                    // permissive aspect is the command to close that crossing,
                    // even when the dispatcher did not create a route object.
                    crossing->second.signal_demand_now = true;
                    auto& repeaters = crossing->second.repeater_objects;
                    if (std::find(repeaters.begin(), repeaters.end(), head.object) == repeaters.end())
                        repeaters.push_back(head.object);
                }
            }
        }
    }

    const double dt = (std::max)(0.0, elapsed);
    for (auto& [_, crossing] : crossings_) {
        if (crossing.closing_flash_remaining > 0.0)
            crossing.closing_flash_remaining = (std::max)(0.0, crossing.closing_flash_remaining - dt);
        // Close for an established dispatcher authority, a moving train in
        // the approach section, a train in the protecting signal zone, or an
        // enabled ZG's permissive signal demand. Merely placing a stopped train,
        // preparing an unreserved route or throwing a turnout is not a demand.
        const bool approach_demand = crossing.approach_now && crossing.moving_approach_now;
        // Manual mode disables signal/approach-driven automation, but never
        // overrides a train's physical occupancy or an established route authority.
        // This also lets the operator actually switch automatic control off while
        // a train is merely approaching on an unreserved section.
        // ZG enables signal-driven closure and signal interlocking; enabling
        // ZG alone does not close an otherwise empty crossing.
        const bool close_demand = crossing.occupied_now || crossing.route_reserved_now ||
                                  crossing.signal_zone_now ||
                                  (!crossing.info.manual && (approach_demand || crossing.signal_demand_now));
        if (close_demand && !crossing.info.barriers_fully_closed)
            crossing.signal_interlock_pending = true;
        if (crossing.info.barriers_fully_closed ||
            (!close_demand && !crossing.held && !crossing.info.closing_pending && !crossing.emergency_open))
            crossing.signal_interlock_pending = false;
        const bool occupied = crossing.occupied_now;
        crossing.info.occupied = occupied;
        crossing.info.train_approaching = crossing.approach_now;
        crossing.info.approach_even = crossing.approach_even_now;
        crossing.info.approach_odd = crossing.approach_odd_now;
        crossing.info.train_in_signal_zone = crossing.signal_zone_now;
        crossing.info.route_reserved = crossing.route_reserved_now;
        crossing.info.protected_by_train = occupied || crossing.moving_approach_now ||
                                             approach_demand || crossing.signal_zone_now || crossing.route_reserved_now;

        // Emergency road release has priority over train occupancy and
        // automatic closure. Protecting train signals remain interlocked.
        if (crossing.emergency_open) {
            crossing.release = 0.0;
            crossing.info.closing_pending = false;
            crossing.info.close_remaining = 0.0;
            crossing.closing_flash_remaining = 0.0;
            if (occupied) {
                // Never release the road barriers while a train occupies the crossing.
                crossing.held = true;
                crossing.close_elapsed = settings_.close_delay;
                crossing.info.warned = true;
                crossing.info.closed = true;
                crossing.info.state = CrossingState::closed;
            } else {
                // Once the train clears the crossing, emergency mode releases the road.
                crossing.held = false;
                crossing.info.warned = false;
                crossing.info.closed = false;
                crossing.info.state = CrossingState::open;
            }
            continue;
        }

        if (occupied) {
            // A train already on the crossing normally holds it closed.
            if (!crossing.held) crossing.closing_flash_remaining = 8.0;
            crossing.held = true;
            crossing.close_elapsed = settings_.close_delay;
            crossing.release = 0.0;
            crossing.info.closing_pending = false;
            crossing.info.close_remaining = 0.0;
            crossing.info.warned = true;
            crossing.info.closed = true;
            crossing.info.state = CrossingState::closed;
            continue;
        }

        // Once the server starts the 10-second warning, latch it until the
        // warning has fully elapsed. Train/route telemetry can briefly flicker
        // while a route is being updated; cancelling here made the road lamps
        // flash for only 2-5 seconds and repeatedly restart the warning.
        // A latched warning is fail-safe: a transient loss of demand cannot
        // interrupt the close sequence.
        if (close_demand || crossing.info.closing_pending) {
            crossing.release = 0.0;
            if (!crossing.held && !crossing.info.closing_pending) {
                crossing.info.closing_pending = settings_.close_delay > 0.0;
                crossing.close_elapsed = 0.0;
                crossing.info.warned = true;
            }
            if (crossing.info.closing_pending) {
                crossing.close_elapsed += dt;
                crossing.info.close_remaining = (std::max)(0.0, settings_.close_delay - crossing.close_elapsed);
                crossing.info.warned = true;
                if (crossing.close_elapsed >= settings_.close_delay) {
                    crossing.held = true;
                    crossing.closing_flash_remaining = 8.0;
                    crossing.info.closing_pending = false;
                    crossing.info.close_remaining = 0.0;
                    crossing.info.closed = true;
                    crossing.info.state = CrossingState::closed;
                } else {
                    crossing.info.closed = false;
                    crossing.info.state = CrossingState::warned;
                }
            } else if (crossing.held) {
                crossing.info.warned = true;
                crossing.info.closed = true;
                crossing.info.state = CrossingState::closed;
            }
            continue;
        }

        // Manual mode really disables automatic road closure. The operator's
        // last explicit state is held: CLOSE follows the warning delay; OPEN
        // stays open. Physical occupancy above still has absolute priority.
        // Manual mode suppresses ordinary automatic demands, but it must
        // never cancel an active ZG closure command.
        if (crossing.info.manual && !crossing.info.zg_enabled) {
            if (crossing.manual_closed) {
                crossing.release = 0.0;
                if (crossing.info.closing_pending) {
                    crossing.close_elapsed += dt;
                    crossing.info.close_remaining = (std::max)(0.0, settings_.close_delay - crossing.close_elapsed);
                    crossing.info.warned = true;
                    crossing.info.closed = false;
                    crossing.info.state = CrossingState::warned;
                    if (crossing.close_elapsed >= settings_.close_delay) {
                        crossing.info.closing_pending = false;
                        crossing.info.close_remaining = 0.0;
                        crossing.held = true;
                        crossing.closing_flash_remaining = 8.0;
                        crossing.info.closed = true;
                        crossing.info.state = CrossingState::closed;
                    }
                } else {
                    crossing.held = true;
                    crossing.info.warned = true;
                    crossing.info.closed = true;
                    crossing.info.state = CrossingState::closed;
                }
            } else {
                crossing.info.closing_pending = false;
                crossing.info.close_remaining = 0.0;
                crossing.close_elapsed = 0.0;
                crossing.held = false;
                crossing.release = 0.0;
                crossing.info.warned = false;
                crossing.info.closed = false;
                crossing.info.state = CrossingState::open;
                crossing.closing_flash_remaining = 0.0;
                crossing.repeater_objects.clear();
            }
            continue;
        }

        // The train has left the controlled approach zone. Cancel an
        // uncompleted close command; otherwise release a held crossing after
        // the short relay delay (never a one-minute hold).
        if (crossing.info.closing_pending) {
            crossing.info.closing_pending = false;
            crossing.info.close_remaining = 0.0;
            crossing.close_elapsed = 0.0;
        }
        if (crossing.held) {
            crossing.release += dt;
            if (crossing.release >= settings_.release_delay) {
                crossing.held = false;
                crossing.release = 0.0;
                crossing.info.warned = false;
                crossing.info.closed = false;
                crossing.info.state = CrossingState::open;
                crossing.closing_flash_remaining = 0.0;
                crossing.repeater_objects.clear();
            } else {
                crossing.info.warned = true;
                crossing.info.closed = true;
                crossing.info.state = CrossingState::closed;
            }
        } else {
            crossing.info.warned = false;
            crossing.info.closed = false;
            crossing.info.state = CrossingState::open;
            crossing.closing_flash_remaining = 0.0;
            crossing.repeater_objects.clear();
        }
    }

    // The server has no renderer to report animated barrier positions.
    // Advance the authoritative barrier travel here, using the route's
    // LevelCrTiming duration; clients may still render the same transition.
    for (auto& [_, crossing] : crossings_) {
        const double target = crossing.held ? 1.0 : 0.0;
        const double step = dt / crossing.barrier_travel_time;
        if (crossing.info.barrier_position < target)
            crossing.info.barrier_position = (std::min)(target, crossing.info.barrier_position + step);
        else if (crossing.info.barrier_position > target)
            crossing.info.barrier_position = (std::max)(target, crossing.info.barrier_position - step);
        crossing.info.barriers_fully_closed = crossing.info.barrier_position >= 0.999;
    }

    if (signals) {
        std::unordered_set<std::uint32_t> signal_interlocked_crossings;
        // A route may be assembled while its protecting signal is still at
        // STOP. Keep that signal at STOP during the warning and gate movement;
        // release our temporary STOP override only after the view confirms
        // that the barriers are fully lowered. Any pre-existing dispatcher
        // override is saved and restored when this interlock is released.
        std::unordered_set<std::uint32_t> desired_interlocks;
        for (const auto& head : signals->heads()) {
            if (!head.placed || !is_crossing_protecting_head(head)) continue;
            const auto protected_path = look_ahead(
                network_, head.node, head.offset, head.forward, max_approach_,
                [](const formats::TrackItem& item) {
                    return item.kind == formats::TrackItemKind::level_crossing ||
                           item.kind == formats::TrackItemKind::signal;
                });
            bool protects_route_crossing = false;
            std::vector<std::uint32_t> protected_crossings;
            for (const auto& item : protected_path.items) {
                if (item.item == head.track_item) continue;
                if (item.item < network_.database().items.size() &&
                    network_.database().items[item.item].kind == formats::TrackItemKind::signal) break;
                const auto linked = by_rail_item_.find(item.item);
                if (linked == by_rail_item_.end()) continue;
                for (const auto uid : linked->second) {
                    const auto crossing = crossings_.find(uid);
                    if (crossing != crossings_.end() && item.distance <= crossing->second.info.approach_length &&
                        (crossing->second.emergency_open ||
                         crossing->second.manual_signal_block ||
                         ((crossing->second.route_reserved_now ||
                           crossing->second.signal_demand_now ||
                           crossing->second.signal_interlock_pending) &&
                          !crossing->second.info.barriers_fully_closed))) {
                        protects_route_crossing = true;
                        protected_crossings.push_back(uid);
                    }
                }
            }
            // Include spatially linked signals on parallel station tracks as well.
            for (const auto& [uid, crossing] : crossings_) {
                if (std::find(crossing.info.protecting_signal_items.begin(), crossing.info.protecting_signal_items.end(),
                              head.track_item) == crossing.info.protecting_signal_items.end()) continue;
                if (crossing.emergency_open || crossing.manual_signal_block ||
                    ((crossing.route_reserved_now || crossing.signal_demand_now || crossing.signal_interlock_pending) &&
                     !crossing.info.barriers_fully_closed)) {
                    protects_route_crossing = true;
                    protected_crossings.push_back(uid);
                }
            }
            if (!protects_route_crossing) continue;
            for (const auto uid : protected_crossings) signal_interlocked_crossings.insert(uid);
            if (const auto unit = signals->unit_of_item(head.track_item)) {
                for (const auto unit_head : signals->unit_heads(*unit)) desired_interlocks.insert(unit_head);
            } else {
                // In the local game there are no dispatcher units: interlock
                // the protecting head itself. In server mode the whole unit
                // is held at STOP, including its paired heads.
                const auto head_index = static_cast<std::uint32_t>(&head - signals->heads().data());
                desired_interlocks.insert(head_index);
            }
        }
        for (const auto head : interlocked_signal_heads_) {
            if (desired_interlocks.contains(head)) continue;
            const auto saved = saved_signal_overrides_.find(head);
            if (saved != saved_signal_overrides_.end() && saved->second)
                signals->set_override(head, *saved->second);
            else
                signals->clear_override(head);
            saved_signal_overrides_.erase(head);
        }
        for (const auto head : desired_interlocks) {
            if (interlocked_signal_heads_.contains(head)) continue;
            const auto* previous = signals->override_of(head);
            saved_signal_overrides_[head] = previous ? std::optional<SignalOverride>(*previous) : std::nullopt;
            SignalOverride stop;
            stop.aspect = formats::SignalAspect::stop;
            signals->set_override(head, stop);
        }
        interlocked_signal_heads_ = std::move(desired_interlocks);
        for (auto& [uid, crossing] : crossings_)
            crossing.info.signal_blocked = signal_interlocked_crossings.contains(uid);

        update_repeater_flashing(signals);
    }
    update_panel_signal_interlocks(signals);
}

void CrossingSystem::apply_server_state(const std::uint32_t uid, const std::uint8_t state, const std::uint8_t flags,
                                        const double barrier_position, const double close_remaining,
                                        const std::uint8_t approach_directions, const double approach_distance) {
    const auto found = crossings_.find(uid);
    if (found == crossings_.end() || state > 2) return;
    auto& info = found->second.info;
    info.state = static_cast<CrossingState>(state);
    info.warned = state == 1;
    info.closed = state == 2;
    info.occupied = (flags & (1u << 0)) != 0;
    info.train_approaching = (flags & (1u << 1)) != 0;
    info.approach_distance = approach_distance;
    info.approach_even = (approach_directions & 1u) != 0;
    info.approach_odd = (approach_directions & 2u) != 0;
    info.train_in_signal_zone = (flags & (1u << 2)) != 0;
    info.route_reserved = (flags & (1u << 7)) != 0;
    info.zg_enabled = (flags & (1u << 3)) != 0;
    info.signal_blocked = (flags & (1u << 4)) != 0;
    info.emergency_open = (flags & (1u << 5)) != 0;
    info.manual = (flags & (1u << 6)) != 0;
    info.barrier_position = std::clamp(barrier_position, 0.0, 1.0);
    info.barriers_fully_closed = info.barrier_position >= 0.999;
    info.close_remaining = (std::max)(0.0, close_remaining);
    info.closing_pending = info.close_remaining > 0.0;
    info.protected_by_train = info.occupied || info.train_approaching || info.train_in_signal_zone || info.route_reserved;
}

std::vector<std::uint32_t> CrossingSystem::ids() const {
    std::vector<std::uint32_t> result;
    result.reserve(crossings_.size());
    for (const auto& [uid, _] : crossings_) result.push_back(uid);
    std::sort(result.begin(), result.end());
    return result;
}

bool CrossingSystem::set_manual_mode(const std::uint32_t uid, const bool manual) {
    const auto found = crossings_.find(uid);
    if (found == crossings_.end()) return false;
    auto& crossing = found->second;
    if (manual && !crossing.info.manual)
        crossing.manual_closed = crossing.held || crossing.info.closed || crossing.info.closing_pending;
    crossing.info.manual = manual;
    if (!manual) {
        crossing.manual_closed = false;
        restore_manual_signal_block(crossing);
    }
    return true;
}

bool CrossingSystem::manual_close(const std::uint32_t uid) {
    const auto found = crossings_.find(uid);
    if (found == crossings_.end() || found->second.info.occupied || found->second.occupied_now) return false;
    found->second.info.manual = true;
    found->second.manual_closed = true;
    found->second.info.closing_pending = settings_.close_delay > 0.0;
    found->second.close_elapsed = 0.0;
    found->second.info.close_remaining = settings_.close_delay;
    found->second.info.warned = true;
    found->second.info.closed = false;
    found->second.info.state = CrossingState::warned;
    found->second.held = false;
    found->second.release = 0.0;
    return true;
}

bool CrossingSystem::manual_open(const std::uint32_t uid) {
    const auto found = crossings_.find(uid);
    if (found == crossings_.end()) return false;
    auto& crossing = found->second;
    // Never let a manual command raise barriers into a train's path or release
    // a crossing while a train has a route authority through it.
    const bool approach_without_signal = crossing.info.train_approaching || crossing.approach_now;
    if (crossing.info.occupied || crossing.occupied_now || approach_without_signal ||
        crossing.info.route_reserved || crossing.route_reserved_now ||
        crossing.info.train_in_signal_zone || crossing.signal_zone_now)
        return false;
    crossing.info.manual = true;
    crossing.manual_closed = false;
    restore_manual_signal_block(crossing);
    crossing.info.closing_pending = false;
    crossing.info.close_remaining = 0.0;
    crossing.close_elapsed = 0.0;
    crossing.held = false;
    crossing.release = 0.0;
    crossing.info.warned = false;
    crossing.info.closed = false;
    crossing.info.state = CrossingState::open;
    return true;
}

bool CrossingSystem::set_zg_enabled(const std::uint32_t uid, const bool enabled) {
    const auto found = crossings_.find(uid);
    if (found == crossings_.end()) return false;
    auto& crossing = found->second;
    if (!enabled && crossing.manual_signal_block) {
        restore_manual_signal_block(crossing);
        crossing.info.manual = false;
    }
    crossing.info.zg_enabled = enabled;
    crossing.info.signal_blocked = enabled && crossing.manual_signal_block;
    return true;
}

bool CrossingSystem::block_protecting_signals(const std::uint32_t uid) {
    return set_protecting_signal_mode(uid, UnitMode::manual);
}

bool CrossingSystem::set_protecting_signal_mode(const std::uint32_t uid, const UnitMode mode) {
    const auto found = crossings_.find(uid);
    if (found == crossings_.end() || !found->second.info.zg_enabled || !flash_system_ || !flash_system_->dispatched()) return false;
    auto& crossing = found->second;
    if (mode == UnitMode::manual && (crossing.info.occupied || crossing.occupied_now)) return false;

    refresh_signal_links(flash_system_);
    std::unordered_set<std::uint32_t> units;
    for (const auto item : crossing.info.protecting_signal_items) {
        if (const auto unit = flash_system_->unit_of_item(item)) units.insert(*unit);
    }
    if (units.empty()) return false;
    for (const auto unit : units) {
        if (mode == UnitMode::manual)
            flash_system_->hold_aspect(unit, formats::SignalAspect::stop, true);
        else
            flash_system_->set_unit_mode(unit, mode);
    }
    const bool blocked = mode == UnitMode::manual;
    crossing.manual_signal_block = blocked;
    crossing.info.signal_blocked = blocked;
    crossing.info.manual = blocked;
    return true;
}

bool CrossingSystem::emergency_open(const std::uint32_t uid) {
    const auto found = crossings_.find(uid);
    if (found == crossings_.end()) return false;
    auto& crossing = found->second;
    // Emergency mode can be requested at any time. If a train occupies
    // the crossing, update() keeps the barriers closed until it clears.
    // Detected protecting train signals remain interlocked until reset.
    crossing.emergency_open = true;
    crossing.info.emergency_open = true;
    crossing.info.manual = true;
    crossing.manual_closed = false;
    crossing.release = 0.0;
    crossing.closing_flash_remaining = 0.0;
    crossing.info.closing_pending = false;
    crossing.info.close_remaining = 0.0;
    if (crossing.occupied_now || crossing.info.occupied) {
        crossing.held = true;
        crossing.close_elapsed = settings_.close_delay;
        crossing.info.warned = true;
        crossing.info.closed = true;
        crossing.info.state = CrossingState::closed;
    } else {
        crossing.held = false;
        crossing.info.warned = false;
        crossing.info.closed = false;
        crossing.info.state = CrossingState::open;
    }
    return true;
}

bool CrossingSystem::reset_emergency_mode(const std::uint32_t uid) {
    const auto found = crossings_.find(uid);
    if (found == crossings_.end() || !found->second.emergency_open) return false;
    auto& crossing = found->second;
    crossing.emergency_open = false;
    crossing.info.emergency_open = false;
    crossing.info.manual = false;
    crossing.manual_closed = false;
    crossing.held = false;
    crossing.release = 0.0;
    return true;
}

void CrossingSystem::set_route_reserved_items(const std::span<const std::uint32_t> rail_items) {
    std::unordered_set<std::uint32_t> reserved;
    for (const auto item : rail_items) {
        const auto found = by_rail_item_.find(item);
        if (found == by_rail_item_.end()) continue;
        reserved.insert(found->second.begin(), found->second.end());
    }
    // Keep the complete server snapshot across simulation updates. The server
    // refreshes it after each step; update() must not erase it at the start of
    // the next step before the route can demand crossing closure.
    route_reserved_crossings_ = reserved;
    for (auto& [uid, crossing] : crossings_) {
        const bool held = route_reserved_crossings_.contains(uid);
        crossing.route_reserved_now = held;
        crossing.info.route_reserved = held;
        crossing.info.protected_by_train = crossing.info.occupied ||
            crossing.info.train_approaching || crossing.info.train_in_signal_zone || held;
    }
}

void CrossingSystem::set_barrier_position(const std::uint32_t uid, const double position) {
    const auto found = crossings_.find(uid);
    if (found == crossings_.end()) return;
    auto& info = found->second.info;
    info.barrier_position = std::clamp(position, 0.0, 1.0);
    info.barriers_fully_closed = info.barrier_position >= 0.999;
}

CrossingState CrossingSystem::state(const std::uint32_t road_item) const {
    const auto road = by_road_item_.find(road_item);
    if (road == by_road_item_.end()) return CrossingState::open;
    const auto crossing = crossings_.find(road->second);
    return crossing == crossings_.end() ? CrossingState::open : crossing->second.info.state;
}

bool CrossingSystem::warned(const std::uint32_t road_item) const {
    const auto road = by_road_item_.find(road_item);
    if (road == by_road_item_.end()) return false;
    const auto crossing = crossings_.find(road->second);
    return crossing != crossings_.end() && crossing->second.info.warned;
}

bool CrossingSystem::closed(const std::uint32_t road_item) const {
    const auto road = by_road_item_.find(road_item);
    if (road == by_road_item_.end()) return false;
    const auto crossing = crossings_.find(road->second);
    return crossing != crossings_.end() && crossing->second.info.closed;
}

double CrossingSystem::half_width(const std::uint32_t road_item) const {
    const auto road = by_road_item_.find(road_item);
    if (road == by_road_item_.end()) return 7.5;
    const auto crossing = crossings_.find(road->second);
    return crossing == crossings_.end() ? 7.5 : crossing->second.info.half_width;
}

const CrossingInfo* CrossingSystem::info(const std::uint32_t uid) const {
    const auto found = crossings_.find(uid);
    return found == crossings_.end() ? nullptr : &found->second.info;
}

std::size_t CrossingSystem::closed_count() const {
    return static_cast<std::size_t>(std::count_if(crossings_.begin(), crossings_.end(),
                                                  [](const auto& entry) { return entry.second.info.closed; }));
}

} // namespace openrts::simulation
