#include <openrts/simulation/crossings.hpp>

#include <openrts/simulation/dispatcher.hpp>

#include <algorithm>
#include <cmath>
#include <optional>
#include <unordered_set>
#include <utility>

#include <glm/geometric.hpp>
#include <glm/vec2.hpp>

#include <openrts/simulation/speed_limits.hpp>
#include <openrts/simulation/signals.hpp>
#include <openrts/simulation/track_geometry.hpp>
#include <openrts/simulation/track_traveller.hpp>
#include <openrts/simulation/train.hpp>

namespace openrts::simulation {
namespace {

[[nodiscard]] bool is_crossing_item(const formats::TrackItem& item) {
    return item.kind == formats::TrackItemKind::level_crossing;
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
    return (head.type && head.type->function == formats::SignalFunction::normal) ||
           is_dedicated_crossing_head(head);
}

[[nodiscard]] std::optional<glm::dvec2> world_xz(const TrackPoint& point) {
    return glm::dvec2{point.tile_x * tile_size + point.x, point.tile_z * tile_size + point.z};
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
    remove(object.uid);
    Crossing crossing;
    crossing.info.uid = object.uid;
    crossing.rail_items = object.rail_items;
    crossing.road_items = object.road_items;
    for (const auto rail : crossing.rail_items) {
        const auto place = item_place_.find(rail);
        if (place == item_place_.end()) continue;
        if (const auto point = network_.point(place->second.node, place->second.offset)) {
            crossing.info.position = *point;
            break;
        }
    }
    crossing.tracks = (std::max)(object.crossing_tracks, 1u);
    crossing.barrier_travel_time = std::clamp(static_cast<double>(object.crossing_timing[2]), 0.5, 30.0);
    crossing.info.barrier_time = std::clamp(static_cast<double>(object.crossing_timing[2]), 7.0, 9.0);
    crossing.min_distance = (std::max)(static_cast<double>(object.crossing_parameters[1]), settings_.min_approach);
    recompute(crossing);
    for (const auto road : crossing.road_items) by_road_item_[road] = crossing.info.uid;
    for (const auto rail : crossing.rail_items) by_rail_item_[rail].push_back(crossing.info.uid);
    crossings_.emplace(crossing.info.uid, std::move(crossing));
    rebuild_max_approach();
}

void CrossingSystem::remove(const std::uint32_t uid) {
    const auto found = crossings_.find(uid);
    if (found == crossings_.end()) return;
    for (const auto road : found->second.road_items) {
        const auto entry = by_road_item_.find(road);
        if (entry != by_road_item_.end() && entry->second == uid) by_road_item_.erase(entry);
    }
    if (flash_system_) {
        for (const auto head : interlocked_signal_heads_) {
            const auto saved = saved_signal_overrides_.find(head);
            if (saved != saved_signal_overrides_.end() && saved->second)
                flash_system_->set_override(head, *saved->second);
            else
                flash_system_->clear_override(head);
        }
        for (const auto head : flashing_repeater_heads_) {
            const auto saved = saved_signal_overrides_.find(head);
            if (saved != saved_signal_overrides_.end() && saved->second)
                flash_system_->set_override(head, *saved->second);
            else
                flash_system_->clear_override(head);
        }
        flashing_repeater_heads_.clear();
        interlocked_signal_heads_.clear();
        saved_signal_overrides_.clear();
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
    if (flash_system_) {
        for (const auto object : flashing_signal_objects_) flash_system_->set_crossing_repeater_flash(object, false);
        for (const auto head : interlocked_signal_heads_) {
            const auto saved = saved_signal_overrides_.find(head);
            if (saved != saved_signal_overrides_.end() && saved->second)
                flash_system_->set_override(head, *saved->second);
            else
                flash_system_->clear_override(head);
        }
        for (const auto head : flashing_repeater_heads_) {
            const auto saved = saved_signal_overrides_.find(head);
            if (saved != saved_signal_overrides_.end() && saved->second)
                flash_system_->set_override(head, *saved->second);
            else
                flash_system_->clear_override(head);
        }
    }
    flashing_signal_objects_.clear();
    flashing_repeater_heads_.clear();
    interlocked_signal_heads_.clear();
    saved_signal_overrides_.clear();
    flash_system_ = nullptr;
    crossings_.clear();
    by_road_item_.clear();
    by_rail_item_.clear();
    last_direction_.clear();
    max_approach_ = 0.0;
}

void CrossingSystem::set_signal_parities(std::unordered_map<std::uint32_t, bool> parities) {
    signal_parities_ = std::move(parities);
}

void CrossingSystem::set_speed_limits(const SpeedLimits* limits) {
    if (limits == limits_) return;
    limits_ = limits;
    for (auto& [_, crossing] : crossings_) recompute(crossing);
    rebuild_max_approach();
}

void CrossingSystem::recompute(Crossing& crossing) {
    std::vector<glm::dvec2> points;
    for (const auto rail : crossing.rail_items) {
        const auto place = item_place_.find(rail);
        if (place == item_place_.end()) continue;
        if (const auto point = network_.point(place->second.node, place->second.offset)) {
            if (const auto xz = world_xz(*point)) points.push_back(*xz);
        }
    }
    double length = 0.0;
    for (std::size_t i = 0; i < points.size(); ++i) {
        for (std::size_t j = i + 1; j < points.size(); ++j)
            length = (std::max)(length, glm::distance(points[i], points[j]));
    }
    if (length < 1.0) length = 2.5 * static_cast<double>(crossing.tracks) + 5.0;
    crossing.crossing_length = length;
    crossing.info.half_width = (std::max)(5.0, length * 0.5);
    const double notice = (std::max)(settings_.min_notice, 0.72 * length + settings_.notice_base);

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
    if (!crossing.held && !crossing.info.closing_pending) crossing.info.state = CrossingState::open;
}

void CrossingSystem::rebuild_max_approach() {
    max_approach_ = 0.0;
    for (const auto& [_, crossing] : crossings_)
        max_approach_ = (std::max)(max_approach_, crossing.info.approach_length);
}

void CrossingSystem::refresh_signal_links(SignalSystem* signals) {
    for (auto& [_, crossing] : crossings_) {
        crossing.info.protecting_signal_items.clear();
        crossing.info.approach_even_known = false;
        crossing.info.approach_odd_known = false;
        crossing.approach_parity[0] = -1;
        crossing.approach_parity[1] = -1;
    }
    if (!signals || max_approach_ <= 0.0) return;

    for (const auto& head : signals->heads()) {
        if (!head.placed || !is_crossing_protecting_head(head)) continue;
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
                auto& items = crossing->second.info.protecting_signal_items;
                if (std::find(items.begin(), items.end(), head.track_item) == items.end())
                    items.push_back(head.track_item);
                if (const auto parity = signal_parities_.find(head.track_item); parity != signal_parities_.end()) {
                    crossing->second.approach_parity[head.forward ? 1 : 0] = parity->second ? 1 : 0;
                    if (parity->second) crossing->second.info.approach_even_known = true;
                    else crossing->second.info.approach_odd_known = true;
                }
            }
        }
    }
    for (auto& [_, crossing] : crossings_)
        std::sort(crossing.info.protecting_signal_items.begin(), crossing.info.protecting_signal_items.end());
}

void CrossingSystem::update(const std::span<const Train* const> trains, const double elapsed, SignalSystem* signals, const Dispatcher* dispatcher) {
    if (signals != flash_system_) {
        if (flash_system_) {
            for (const auto object : flashing_signal_objects_) flash_system_->set_crossing_repeater_flash(object, false);
            for (const auto head : interlocked_signal_heads_) {
                const auto saved = saved_signal_overrides_.find(head);
                if (saved != saved_signal_overrides_.end() && saved->second)
                    flash_system_->set_override(head, *saved->second);
                else
                    flash_system_->clear_override(head);
            }
            for (const auto head : flashing_repeater_heads_) {
                const auto saved = saved_signal_overrides_.find(head);
                if (saved != saved_signal_overrides_.end() && saved->second)
                    flash_system_->set_override(head, *saved->second);
                else
                    flash_system_->clear_override(head);
            }
        }
        flashing_repeater_heads_.clear();
        flashing_signal_objects_.clear();
        interlocked_signal_heads_.clear();
        saved_signal_overrides_.clear();
        flash_system_ = signals;
    }
    refresh_signal_links(signals);
    for (auto& [_, crossing] : crossings_) {
        crossing.info.signal_controls_available = signals && signals->dispatched();
        if (!signals) crossing.info.signal_blocked = false;
        crossing.approach_now = false;
        crossing.approach_even_now = false;
        crossing.approach_odd_now = false;
        crossing.moving_approach_now = false;
        crossing.signal_zone_now = false;
        crossing.route_reserved_now = false;
        crossing.occupied_now = false;
        crossing.signal_demand_now = false;
    }
    if (max_approach_ <= 0.0) return;

    const auto mark_approach = [&](const std::uint32_t item, const double distance, const bool moving, const bool traversal_forward) {
        const auto found = by_rail_item_.find(item);
        if (found == by_rail_item_.end()) return;
        for (const auto uid : found->second) {
            const auto crossing = crossings_.find(uid);
            if (crossing == crossings_.end() || distance > crossing->second.info.approach_length) continue;
            auto& state = crossing->second;
            state.approach_now = true;
            state.moving_approach_now = state.moving_approach_now || moving;
            const auto parity = state.approach_parity[traversal_forward ? 1 : 0];
            if (parity == 1) state.approach_even_now = true;
            else if (parity == 0) state.approach_odd_now = true;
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
                if (const auto parity = signal_parities_.find(head->track_item); parity != signal_parities_.end()) {
                    if (parity->second) crossing->second.approach_even_now = true;
                    else crossing->second.approach_odd_now = true;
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
                if (authority <= progress->head + 0.5) continue;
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
        float direction = 1.0f;
        if (speed > 0.05f) {
            direction = 1.0f;
            last_direction_[train->id()] = direction;
        } else if (speed < -0.05f) {
            direction = -1.0f;
            last_direction_[train->id()] = direction;
        } else if (const auto last = last_direction_.find(train->id()); last != last_direction_.end()) {
            direction = last->second;
        }

        const auto front = train->front_end();
        const auto rear = train->rear_end();
        const auto lead = direction >= 0.0f ? front : rear;
        if (lead) {
            const bool forward = direction >= 0.0f ? lead->forward() : !lead->forward();
            const auto ahead = look_ahead(network_, lead->node(), lead->offset(), forward, max_approach_, is_crossing_item);
            const bool moving_toward = std::abs(speed) > 0.05f;
            for (const auto& item : ahead.items) mark_approach(item.item, item.distance, moving_toward, item.facing_forward);

            // A train is in a signal-controlled zone after passing the protecting
            // signal and before the next signal, on the currently selected route.
            const auto behind = look_ahead(
                network_, lead->node(), lead->offset(), !forward, max_approach_,
                [](const formats::TrackItem& item) { return item.kind == formats::TrackItemKind::signal; });
            for (const auto& item : behind.items) mark_signal_zone(item.item, item.facing_forward);
        }
        if (rear) {
            const auto under = look_ahead(network_, rear->node(), rear->offset(), rear->forward(), train->length(), is_crossing_item);
            for (const auto& item : under.items) mark_occupied(item.item);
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
                    // A permissive signal must not close a crossing just because
                    // a train is standing somewhere in its broad approach radius
                    // (station exit / train placed for departure). For signalled
                    // approaches require actual movement, an occupied signal
                    // section, a reserved route, or the train already on rails.
                    const bool train_or_route_demand = target.moving_approach_now || target.signal_zone_now ||
                                                        target.route_reserved_now || target.occupied_now;
                    const bool signal_requests_crossing = train_or_route_demand &&
                        ((is_dedicated_crossing_head(head) && open_mode) ||
                         (!is_dedicated_crossing_head(head) && permissive));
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
        // Close for an established dispatcher authority, a train entering
        // the approach zone, a permissive protecting signal, or a train that
        // has passed its protecting signal and is inside that signal section.
        // Merely editing a route or throwing a turnout is not a demand.
        // If a protecting train signal is linked, a train merely standing
        // somewhere in the broad approach radius is not enough to close the
        // crossing. Use its actual signal section or a reserved route instead.
        // Keep approach-only protection as a fallback for unsignalled crossings.
        // On an unsignalled section, only a moving train requests closure.
        // A train merely placed/stopped in the detection radius leaves it open.
        const bool approach_without_signal = crossing.approach_now && crossing.moving_approach_now &&
                                             crossing.info.protecting_signal_items.empty();
        const bool close_demand = crossing.route_reserved_now || approach_without_signal ||
                                  crossing.signal_demand_now || crossing.signal_zone_now;
        if (close_demand && !crossing.info.barriers_fully_closed)
            crossing.signal_interlock_pending = true;
        if (crossing.info.barriers_fully_closed ||
            (!close_demand && !crossing.held && !crossing.info.closing_pending && !crossing.emergency_open))
            crossing.signal_interlock_pending = false;
        const bool occupied = crossing.occupied_now;
        crossing.info.occupied = occupied;
        crossing.info.approach_even_occupied = crossing.approach_even_now;
        crossing.info.approach_odd_occupied = crossing.approach_odd_now;
        crossing.info.train_approaching = crossing.approach_now;
        crossing.info.train_in_signal_zone = crossing.signal_zone_now;
        crossing.info.route_reserved = crossing.route_reserved_now;
        crossing.info.protected_by_train = occupied || crossing.moving_approach_now ||
                                             approach_without_signal || crossing.signal_zone_now || crossing.route_reserved_now;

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

        // Manual OPEN suppresses autonomous approach-only closure, but it must
        // never defeat a real dispatcher route/signal demand. A route therefore
        // starts the same latched 10-second warning even in manual mode.
        if (crossing.info.manual) {
            if (crossing.manual_closed || close_demand || crossing.info.closing_pending) {
                crossing.release = 0.0;
                if (!crossing.held && !crossing.info.closing_pending) {
                    crossing.info.closing_pending = settings_.close_delay > 0.0;
                    crossing.close_elapsed = 0.0;
                    crossing.info.warned = true;
                    if (!crossing.info.closing_pending) crossing.held = true;
                }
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
                    }
                } else {
                    crossing.held = true;
                    crossing.info.warned = true;
                    crossing.info.closed = true;
                    crossing.info.state = CrossingState::closed;
                }
            } else if (crossing.held) {
                // A route-triggered close in manual mode releases only after
                // the normal relay delay; an explicit manual CLOSE stays held.
                if (crossing.manual_closed) {
                    crossing.release = 0.0;
                } else {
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
                }
            } else {
                crossing.info.closing_pending = false;
                crossing.info.close_remaining = 0.0;
                crossing.close_elapsed = 0.0;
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
        if (crossing.info.barriers_fully_closed) {
            crossing.info.warned = true;
            crossing.info.closed = true;
            crossing.info.state = CrossingState::closed;
        } else if (crossing.held || crossing.info.closing_pending || crossing.info.barrier_position > 0.001) {
            // Do not report CLOSED until the barrier animation has physically
            // reached its lower stop; opening travel is transitional as well.
            crossing.info.warned = true;
            crossing.info.closed = false;
            crossing.info.state = CrossingState::warned;
        } else {
            crossing.info.warned = false;
            crossing.info.closed = false;
            crossing.info.state = CrossingState::open;
        }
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
                         // A protecting train signal must never clear while
                         // the road barriers are raised or moving. This also
                         // covers a dispatcher manually opening the crossing
                         // and a signal being set permissive in Track control.
                         !crossing->second.info.barriers_fully_closed)) {
                        protects_route_crossing = true;
                        protected_crossings.push_back(uid);
                    }
                }
            }
            if (!protects_route_crossing) continue;
            const auto unit = signals->unit_of_item(head.track_item);
            if (!unit || signals->unit_mode(*unit) == UnitMode::automatic) continue;
            for (const auto uid : protected_crossings) {
                signal_interlocked_crossings.insert(uid);
                auto crossing = crossings_.find(uid);
                if (crossing != crossings_.end() &&
                    (crossing->second.info.closing_pending ||
                     (crossing->second.held && !crossing->second.info.barriers_fully_closed))) {
                    auto& repeaters = crossing->second.repeater_objects;
                    if (std::find(repeaters.begin(), repeaters.end(), head.object) == repeaters.end())
                        repeaters.push_back(head.object);
                }
            }
            for (const auto unit_head : signals->unit_heads(*unit)) desired_interlocks.insert(unit_head);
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
            const bool already_interlocked = interlocked_signal_heads_.contains(head);
            const auto* current = signals->override_of(head);
            if (!already_interlocked) {
                saved_signal_overrides_[head] = current ? std::optional<SignalOverride>(*current) : std::nullopt;
            } else if (current && current->aspect != formats::SignalAspect::stop_and_proceed) {
                // A dispatcher may change a signal from Track control while
                // the crossing is open. Remember that request for restoration
                // after the barriers are fully lowered, but re-assert the
                // crossing's STOP_AND_PROCEED aspect immediately.
                saved_signal_overrides_[head] = *current;
            } else if (!current) {
                // "By the script" is also a valid dispatcher request. Keep it
                // as the value to restore, while retaining the temporary STOP.
                saved_signal_overrides_[head] = std::nullopt;
            }
            if (!current || current->aspect != formats::SignalAspect::stop_and_proceed) {
                SignalOverride crossing_aspect;
                crossing_aspect.aspect = formats::SignalAspect::stop_and_proceed;
                signals->set_override(head, crossing_aspect);
            }
        }
        interlocked_signal_heads_ = std::move(desired_interlocks);
        for (auto& [uid, crossing] : crossings_)
            crossing.info.signal_blocked = signal_interlocked_crossings.contains(uid);

        std::unordered_set<std::uint32_t> desired;
        for (const auto& [_, crossing] : crossings_) {
            // The repeater flashes throughout the 10-second warning and
            // barrier travel, then stops at the instant full closure is confirmed.
            if (!crossing.info.closing_pending &&
                !(crossing.held && !crossing.info.barriers_fully_closed)) continue;
            for (const auto object : crossing.repeater_objects) desired.insert(object);
        }
        for (const auto object : flashing_signal_objects_) {
            if (!desired.contains(object)) signals->set_crossing_repeater_flash(object, false);
        }
        for (const auto object : desired) {
            if (!flashing_signal_objects_.contains(object)) signals->set_crossing_repeater_flash(object, true);
        }
        flashing_signal_objects_ = std::move(desired);

        // A crossing repeater displays the permissive CLEAR_1 indication,
        // flashing, only during the warning and barrier movement. Preserve
        // its previous dispatcher/script override for restoration afterwards.
        std::unordered_set<std::uint32_t> desired_repeater_heads;
        for (const auto& head : signals->heads()) {
            if (head.type && head.type->function == formats::SignalFunction::repeater &&
                flashing_signal_objects_.contains(head.object))
                desired_repeater_heads.insert(static_cast<std::uint32_t>(&head - signals->heads().data()));
        }
        for (const auto head : flashing_repeater_heads_) {
            if (desired_repeater_heads.contains(head)) continue;
            const auto saved = saved_signal_overrides_.find(head);
            if (saved != saved_signal_overrides_.end() && saved->second)
                signals->set_override(head, *saved->second);
            else
                signals->clear_override(head);
            saved_signal_overrides_.erase(head);
        }
        for (const auto head : desired_repeater_heads) {
            const auto* current = signals->override_of(head);
            if (!flashing_repeater_heads_.contains(head)) {
                saved_signal_overrides_[head] = current ? std::optional<SignalOverride>(*current) : std::nullopt;
            } else if (current && current->aspect != formats::SignalAspect::clear_1) {
                saved_signal_overrides_[head] = *current;
            } else if (!current) {
                saved_signal_overrides_[head] = std::nullopt;
            }
            if (!current || current->aspect != formats::SignalAspect::clear_1) {
                SignalOverride permissive;
                permissive.aspect = formats::SignalAspect::clear_1;
                signals->set_override(head, permissive);
            }
        }
        flashing_repeater_heads_ = std::move(desired_repeater_heads);
    }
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

void CrossingSystem::apply_server_state(const std::uint32_t uid, const std::uint8_t state, const std::uint8_t flags,
                                        const std::uint8_t approach_flags, const double barrier_position, const double close_remaining) {
    const auto found = crossings_.find(uid);
    if (found == crossings_.end() || state > 2) return;
    auto& info = found->second.info;
    info.state = static_cast<CrossingState>(state);
    info.warned = state == 1;
    info.closed = state == 2;
    info.occupied = (flags & (1u << 0)) != 0;
    info.approach_even_occupied = (approach_flags & (1u << 0)) != 0;
    info.approach_odd_occupied = (approach_flags & (1u << 1)) != 0;
    info.approach_even_known = (approach_flags & (1u << 2)) != 0;
    info.approach_odd_known = (approach_flags & (1u << 3)) != 0;
    info.train_approaching = (flags & (1u << 1)) != 0;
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

const CrossingInfo* CrossingSystem::info(const std::uint32_t uid) const {
    const auto found = crossings_.find(uid);
    return found == crossings_.end() ? nullptr : &found->second.info;
}

bool CrossingSystem::set_manual_mode(const std::uint32_t uid, const bool manual) {
    const auto found = crossings_.find(uid);
    if (found == crossings_.end()) return false;
    auto& crossing = found->second;
    if (manual && !crossing.info.manual)
        crossing.manual_closed = crossing.held || crossing.info.closed || crossing.info.closing_pending;
    crossing.info.manual = manual;
    if (!manual) crossing.manual_closed = false;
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
    const bool approach_without_signal = (crossing.info.train_approaching || crossing.approach_now) &&
                                         crossing.info.protecting_signal_items.empty();
    if (crossing.info.occupied || crossing.occupied_now || approach_without_signal ||
        crossing.info.route_reserved || crossing.route_reserved_now ||
        crossing.info.train_in_signal_zone || crossing.signal_zone_now)
        return false;
    crossing.info.manual = true;
    crossing.manual_closed = false;
    crossing.manual_signal_block = false;
    crossing.info.signal_blocked = false;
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
    found->second.info.zg_enabled = enabled;
    found->second.info.signal_blocked = enabled && found->second.manual_signal_block;
    return true;
}

bool CrossingSystem::block_protecting_signals(const std::uint32_t uid) {
    return set_protecting_signal_mode(uid, UnitMode::manual);
}

bool CrossingSystem::set_protecting_signal_mode(const std::uint32_t uid, const UnitMode mode) {
    const auto found = crossings_.find(uid);
    if (found == crossings_.end() || !flash_system_ || !flash_system_->dispatched()) return false;
    auto& crossing = found->second;
    if (mode == UnitMode::manual && (crossing.info.occupied || crossing.occupied_now)) return false;

    std::unordered_set<std::uint32_t> units;
    for (const auto& head : flash_system_->heads()) {
        if (!head.placed) continue;
        const auto path = look_ahead(
            network_, head.node, head.offset, head.forward, max_approach_,
            [](const formats::TrackItem& item) {
                return item.kind == formats::TrackItemKind::level_crossing ||
                       item.kind == formats::TrackItemKind::signal;
            });
        bool protects = false;
        for (const auto& item : path.items) {
            if (item.item == head.track_item) continue;
            if (item.item < network_.database().items.size() &&
                network_.database().items[item.item].kind == formats::TrackItemKind::signal) break;
            if (std::find(crossing.rail_items.begin(), crossing.rail_items.end(), item.item) != crossing.rail_items.end()) {
                protects = true;
                break;
            }
        }
        if (!protects) continue;
        if (const auto unit = flash_system_->unit_of_item(head.track_item)) units.insert(*unit);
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

void CrossingSystem::set_barrier_position(const std::uint32_t uid, const double position) {
    const auto found = crossings_.find(uid);
    if (found == crossings_.end()) return;
    auto& info = found->second.info;
    info.barrier_position = std::clamp(position, 0.0, 1.0);
    info.barriers_fully_closed = info.barrier_position >= 0.999;
}

std::size_t CrossingSystem::closed_count() const {
    return static_cast<std::size_t>(std::count_if(crossings_.begin(), crossings_.end(),
        [](const auto& entry) { return entry.second.info.closed; }));
}

} // namespace openrts::simulation
