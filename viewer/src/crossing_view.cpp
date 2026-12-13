#include "crossing_view.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <iostream>
#include <set>

#include <glm/geometric.hpp>

#ifdef OPENRTS_HAS_IMGUI
#include <imgui.h>
#include <openrts/ui/text.hpp>
#endif

#include <openrts/assets/route_content.hpp>
#include <openrts/assets/model_loader.hpp>
#include <openrts/formats/sound.hpp>
#include <openrts/formats/route_database.hpp>
#include <openrts/simulation/track_traveller.hpp>

#include "key_layout.hpp"
#include "net_session.hpp"

namespace openrts::viewer {
namespace {

[[nodiscard]] bool starts_with_ignoring_case(const std::string& name, const std::string_view prefix) {
    if (name.size() < prefix.size()) return false;
    for (std::size_t i = 0; i < prefix.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(name[i])) != prefix[i]) return false;
    }
    return true;
}

// The last key frame of matrix `m`'s tracks in the shape's first animation.
[[nodiscard]] float last_frame(const assets::Model& rig, const std::int32_t m) {
    float last = 0.0f;
    if (rig.animations.empty()) return last;
    for (const auto& node : rig.animations.front().nodes) {
        if (node.matrix_index != m) continue;
        for (const auto& key : node.positions) last = (std::max)(last, static_cast<float>(key.frame));
        for (const auto& key : node.rotations) last = (std::max)(last, static_cast<float>(key.frame));
    }
    return last;
}

// RTS's world file name of a tile: w-004493+014580.w.
[[nodiscard]] std::string world_file_name(const std::int32_t tile_x, const std::int32_t tile_z) {
    char name[32];
    std::snprintf(name, sizeof name, "w%+07d%+07d.w", tile_x, tile_z);
    return name;
}

[[nodiscard]] double route_x(const formats::RoutePosition& p) {
    return static_cast<double>(p.tile_x) * 2048.0 + p.x;
}

[[nodiscard]] double route_z(const formats::RoutePosition& p) {
    return static_cast<double>(p.tile_z) * 2048.0 + p.z;
}

[[nodiscard]] bool is_crossing_lighter(const core::VirtualPath& path) {
    std::string name(path.filename());
    std::transform(name.begin(), name.end(), name.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return name == "r-rrcros_lighters.s";
}

} // namespace

CrossingView::CrossingView(std::shared_ptr<const core::Vfs> vfs, core::VirtualPath route, const simulation::TrackNetwork* network)
    : vfs_(std::move(vfs)), route_(std::move(route)), network_(network), bank_(vfs_) {
    if (!network_) return;
    crossings_sim_ = std::make_unique<simulation::CrossingSystem>(*network_);
    const auto route_database = formats::load_route_database(*vfs_, route_);
    if (route_database.ok()) {
        std::unordered_map<std::uint32_t, bool> parities;
        for (const auto& [item, unit] : formats::match_signal_units(network_->database(), route_database)) {
            if (unit >= route_database.signal_units.size()) continue;
            const auto& name = route_database.signal_units[unit].name;
            if (name.empty()) continue;

            // Keep every route designation verbatim. The dispatcher uses
            // names beyond Ч/Н too (for example 1, 2, М1, М2, З1); do not
            // infer them from a track number or merge equal-looking heads.
            signal_designations_[item] = name;
            if (name.rfind("Ч", 0) == 0 || name.rfind("ч", 0) == 0) parities[item] = true;
            else if (name.rfind("Н", 0) == 0 || name.rfind("н", 0) == 0) parities[item] = false;
        }
        crossings_sim_->set_signal_parities(std::move(parities));
    }

    // Discover every crossing from the track database and load its world tile
    // now, not only when the camera happens to stream it.
    std::set<TileKey> crossing_tiles;
    const auto& database = network_->database();
    for (std::uint32_t node_index = 1; node_index < network_->node_count(); ++node_index) {
        const auto* node = network_->node(node_index);
        if (!node) continue;
        for (const auto& placed : node->items) {
            if (placed.item >= database.items.size() ||
                database.items[placed.item].kind != formats::TrackItemKind::level_crossing) continue;
            if (const auto point = network_->point(node_index, placed.offset))
                crossing_tiles.emplace(point->tile_x, point->tile_z);
        }
    }
    for (const auto& tile : crossing_tiles) {
        const auto file = route_.resolve(std::string_view("WORLD")).value_or(route_).resolve(world_file_name(tile.first, tile.second));
        if (!file) continue;
        loading_.emplace(tile, std::async(std::launch::async, [vfs = vfs_, path = *file] {
            return *assets::RouteContent::for_world_file(*vfs, path)->world_tile(path);
        }));
    }
}

CrossingView::~CrossingView() {
    for (auto& [_, job] : loading_) {
        if (job.valid()) job.wait();
    }
}

const formats::WorldObjectPlacement* CrossingView::world_object(const Key& key) {
    const TileKey tile{std::get<0>(key), std::get<1>(key)};
    auto found = tiles_.find(tile);
    if (found == tiles_.end()) {
        auto job = loading_.find(tile);
        if (job == loading_.end()) {
            const auto file = route_.resolve(std::string_view("WORLD")).value_or(route_).resolve(world_file_name(tile.first, tile.second));
            if (!file) return nullptr;
            loading_.emplace(tile, std::async(std::launch::async, [vfs = vfs_, path = *file] { return *assets::RouteContent::for_world_file(*vfs, path)->world_tile(path); }));
            return nullptr;
        }
        if (job->second.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return nullptr;
        found = tiles_.emplace(tile, job->second.get()).first;
        loading_.erase(job);
    }
    for (const auto& object : found->second.objects) {
        if (object.kind == formats::WorldObjectKind::level_crossing && object.uid == std::get<2>(key)) return &object;
    }
    return nullptr;
}

void CrossingView::start_sound(Crossing& crossing) {
    if (!bell_looked_up_) {
        bell_looked_up_ = true;
        // crossing.sms in the route's SOUND, else the global one.
        std::vector<core::VirtualPath> candidates;
        if (const auto folder = route_.resolve(std::string_view("SOUND"))) {
            if (auto file = folder->resolve(std::string_view("crossing.sms"))) candidates.push_back(*file);
        }
        if (const auto global = core::VirtualPath::parse("SOUND/crossing.sms")) candidates.push_back(*global);
        for (const auto& candidate : candidates) {
            if (!assets::exists(*vfs_, candidate)) continue;
            auto script = std::make_shared<formats::SoundScript>(formats::load_sound_script(*vfs_, candidate));
            if (!script->ok()) continue;
            bell_ = std::move(script);
            bell_path_ = candidate;
            break;
        }
    }
    if (!bell_ || crossing.sound) return;
    const auto* group = bell_->select_group(formats::SoundOwner::world);
    if (!group) return;
    auto lookup = [this](const std::string& name) -> std::shared_ptr<const audio::AudioClip> {
        const auto file = audio::find_sound_file(*vfs_, bell_path_, name);
        return file ? bank_.get(*file) : nullptr;
    };
    crossing.sound = std::make_unique<audio::SoundInstance>(bell_, *group, formats::SoundOwner::world, std::move(lookup),
                                                            static_cast<std::uint32_t>(crossing.object.uid * 2654435761u));
}

void CrossingView::update(const float elapsed, const std::vector<renderer::StreamedInstance>& visible,
                          const std::vector<const simulation::Train*>& trains, const glm::vec3& listener, audio::VoiceSink* sink,
                          const float gain, const simulation::SpeedLimits* limits, simulation::SignalSystem* signals,
                          const simulation::Dispatcher* dispatcher, NetSession* net) {
    // Finish the route-wide crossing scan independently of camera visibility.
    for (auto it = loading_.begin(); it != loading_.end();) {
        if (it->second.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
            ++it;
            continue;
        }
        auto tile = it->second.get();
        const auto tile_key = it->first;
        tiles_.insert_or_assign(tile_key, std::move(tile));
        const auto& loaded = tiles_.at(tile_key);
        for (const auto& object : loaded.objects) {
            if (object.kind != formats::WorldObjectKind::level_crossing) continue;
            const Key key{tile_key.first, tile_key.second, object.uid};
            const auto [entry, inserted] = crossings_.try_emplace(key, Crossing{.object = object});
            if (inserted && crossings_sim_) crossings_sim_->add(object);
            (void)entry;
        }
        it = loading_.erase(it);
    }

    for (auto& [_, crossing] : crossings_) crossing.seen = false;
    for (const auto& instance : visible) {
        if (instance.kind != formats::WorldObjectKind::level_crossing) continue;
        const Key key{instance.world_tile_x, instance.world_tile_z, instance.uid};
        auto found = crossings_.find(key);
        if (found == crossings_.end()) {
            const auto* object = world_object(key);
            if (!object) continue;
            found = crossings_.emplace(key, Crossing{.object = *object}).first;
            if (crossings_sim_) crossings_sim_->add(*object);
        }
        found->second.seen = true;
        found->second.position = glm::vec3{instance.transform[3]};
    }
    // A crossing out of view goes quiet, but its block section stays: the
    // camera looking away must not open a crossing under a train.
    for (auto& [_, crossing] : crossings_) {
        if (crossing.seen) continue;
        if (crossing.sound && sink) crossing.sound->stop(*sink);
        crossing.sound.reset();
        crossing.triggers.clear();
    }

    net_ = net;
    const bool server_authoritative = net_ && (net_->openrts_server() || net_->console());
    if (crossings_sim_) {
        crossings_sim_->set_speed_limits(limits);
        if (server_authoritative) {
            // Rebuild local signal-to-crossing links for the panel's signal
            // list and direction labels; the server remains authoritative
            // for every live occupancy and control state.
            crossings_sim_->refresh_signal_links(signals);
            apply_server_states(net_->crossing_states());
        } else {
            crossings_sim_->refresh_signal_links(signals);
            crossings_sim_->update(trains, elapsed, signals, dispatcher);
        }
    }
    for (auto& [_, crossing] : crossings_) {
        const auto& object = crossing.object;
        const auto* info = crossings_sim_ ? crossings_sim_->info(object.uid) : nullptr;
        const bool closed = info && info->closed;
        const bool warned = info && info->warned;
        const bool was = crossing.closed || crossing.warned;
        const bool now = closed || warned;
        if (now && !was) crossing.triggers.push_back(3);
        if (!now && was) crossing.triggers.push_back(4);
        crossing.closed = closed;
        crossing.warned = warned;

        // A real barrier takes 7..9 s. Report its actual position to the
        // simulation: protecting train signals must not clear before the
        // barriers have reached the fully closed position.
        const float gate_time = std::clamp(object.crossing_timing[2], 7.0f, 9.0f);
        const float target = closed ? 1.0f : 0.0f;
        if (server_authoritative && info) {
            // Use the server's physical position once to initialise a Viewer
            // joining mid-motion. Thereafter animate toward the authoritative
            // OPEN/CLOSED state at the route's real gate travel time. Chasing
            // each quantised network snapshot as a moving target made the
            // barriers stutter and lag behind the server.
            if (!crossing.gate_position_initialized) {
                crossing.gates = static_cast<float>(std::clamp(info->barrier_position, 0.0, 1.0));
                crossing.gate_position_initialized = true;
            }
            crossing.target_gates = target;
            const float step = elapsed / gate_time;
            crossing.gates = crossing.gates < target
                ? (std::min)(target, crossing.gates + step)
                : (std::max)(target, crossing.gates - step);
        } else {
            crossing.target_gates = target;
            const float step = elapsed / gate_time;
            crossing.gates = crossing.gates < target ? (std::min)(target, crossing.gates + step) : (std::max)(target, crossing.gates - step);
            if (crossings_sim_) crossings_sim_->set_barrier_position(object.uid, crossing.gates);
        }
        const float light_step = elapsed / 2.0f;
        // Keep the warning lights flashing while the gates are still
        // moving back to the fully open position. The model remains visible;
        // only its animated signal* nodes change frame.
        if (warned || crossing.gates > 0.001f) {
            if (crossing.lights_rising) {
                crossing.lights = (std::min)(1.0f, crossing.lights + light_step);
                if (crossing.lights >= 1.0f) crossing.lights_rising = false;
            } else {
                crossing.lights = (std::max)(0.0f, crossing.lights - light_step);
                if (crossing.lights <= 0.0f) crossing.lights_rising = true;
            }
        } else {
            crossing.lights = (std::max)(0.0f, crossing.lights - light_step);
            crossing.lights_rising = true;
        }

        // The bell: crossing.sms at the crossing, trigger 3 closing, 4 opening.
        if (!sink) continue;
        const float hearing = glm::distance(listener, crossing.position);
        if (hearing > 1500.0f) {
            if (crossing.sound) {
                crossing.sound->stop(*sink);
                crossing.sound.reset();
            }
            crossing.triggers.clear();
            continue;
        }
        start_sound(crossing);
        if (!crossing.sound) continue;
        audio::SoundInputs inputs{.camera = audio::SoundCamera::external, .position = crossing.position};
        inputs.gain = gain;
        inputs[formats::SoundVariable::distance] = hearing;
        // RTS gives the crossing's sound object flags 0x22 (0x4210D9): it
        // fades with distance by the Attenuation rule.
        inputs.fades_with_distance = true;
        inputs.discrete = crossing.triggers;
        crossing.sound->update(elapsed, inputs, *sink);
        crossing.triggers.clear();
    }
}

void CrossingView::draw_panel(bool* open) {
#ifdef OPENRTS_HAS_IMGUI
    if (!ImGui::Begin(ui::tr("Crossing control###crossing_control"), open)) {
        ImGui::End();
        return;
    }
    if (!crossings_sim_) {
        ImGui::TextDisabled("%s", ui::tr("Crossing system is not available"));
        ImGui::End();
        return;
    }

    ImGui::Text("%s: %zu    %s: %zu", ui::tr("Crossings"), crossings_sim_->size(),
                ui::tr("Closed"), crossings_sim_->closed_count());
    const bool server_authoritative = net_ && (net_->openrts_server() || net_->console());
    if (server_authoritative) {
        const auto received = net_->crossing_states().size();
        ImGui::TextDisabled("%s: %s (%zu)", ui::tr("Server telemetry"),
                            net_->crossing_snapshot_received() ? ui::tr("received") : ui::tr("waiting"), received);
        if (!net_->crossing_snapshot_received())
            ImGui::TextColored(ImVec4(1.0f, 0.65f, 0.2f, 1.0f), "%s", ui::tr("Waiting for crossing state from server"));
    }
    ImGui::Separator();

    for (const auto& [key, crossing] : crossings_) {
        (void)key;
        const auto uid = crossing.object.uid;
        const auto* info = crossings_sim_->info(uid);
        if (!info) continue;
        ImGui::PushID(static_cast<int>(uid));

        ImGui::Text("%s #%u", ui::tr("Crossing"), uid);
        if (info->closing_pending) {
            ImGui::TextColored(ImVec4(1.0f, 0.72f, 0.20f, 1.0f), "%s: %.1f %s",
                               ui::tr("Warning before closing"), info->close_remaining, ui::tr("seconds"));
        } else if (info->closed && crossing.gates < 0.999f) {
            ImGui::TextColored(ImVec4(1.0f, 0.55f, 0.20f, 1.0f), "%s", ui::tr("Barriers lowering"));
        } else if (info->closed) {
            ImGui::TextColored(ImVec4(1.0f, 0.25f, 0.20f, 1.0f), "%s", ui::tr("Closed"));
        } else if (crossing.gates > 0.001f) {
            ImGui::TextColored(ImVec4(1.0f, 0.72f, 0.20f, 1.0f), "%s", ui::tr("Barriers raising"));
        } else if (info->warned) {
            ImGui::TextColored(ImVec4(1.0f, 0.72f, 0.20f, 1.0f), "%s", ui::tr("Warning"));
        } else {
            ImGui::TextColored(ImVec4(0.35f, 0.85f, 0.45f, 1.0f), "%s", ui::tr("Crossing open"));
        }
        ImGui::SameLine();
        ImGui::TextDisabled("(%s)", info->manual ? ui::tr("Manual mode") : ui::tr("Automatic mode"));
        if (info->signal_blocked)
            ImGui::TextColored(ImVec4(1.0f, 0.20f, 0.18f, 1.0f), "%s", ui::tr("PROTECTIVE SIGNALS: STOP - LOCKED"));

        // Dispatcher desk lamps: grey means telemetry is not available.
        const auto draw_desk_lamp = [&](const char* label, const bool white_on, const bool red_on,
                                        const char* status, const bool unavailable = false) {
            ImGui::Text("%s", ui::tr(label));
            ImGui::SameLine(0.0f, 12.0f);
            const ImVec2 p = ImGui::GetCursorScreenPos();
            ImDrawList* lamps = ImGui::GetWindowDrawList();
            const ImU32 white = unavailable ? IM_COL32(75, 75, 75, 255)
                : (white_on ? IM_COL32(245, 245, 235, 255) : IM_COL32(65, 65, 65, 255));
            const ImU32 red = unavailable ? IM_COL32(75, 75, 75, 255)
                : (red_on ? IM_COL32(245, 35, 30, 255) : IM_COL32(65, 25, 25, 255));
            lamps->AddCircleFilled(ImVec2(p.x + 7.0f, p.y + 8.0f), 5.5f, white);
            lamps->AddCircleFilled(ImVec2(p.x + 23.0f, p.y + 8.0f), 5.5f, red);
            ImGui::Dummy(ImVec2(34.0f, 16.0f));
            ImGui::SameLine();
            ImGui::TextDisabled("%s", ui::tr(status));
        };

        draw_desk_lamp("Approach even (Ч)", info->approach_even_known && !info->approach_even_occupied,
                       info->approach_even_known && info->approach_even_occupied,
                       !info->approach_even_known ? "Parity unknown from route signal names"
                       : info->approach_even_occupied ? "Approach occupied" : "Approach free",
                       !info->approach_even_known);
        draw_desk_lamp("Approach odd (Н)", info->approach_odd_known && !info->approach_odd_occupied,
                       info->approach_odd_known && info->approach_odd_occupied,
                       !info->approach_odd_known ? "Parity unknown from route signal names"
                       : info->approach_odd_occupied ? "Approach occupied" : "Approach free",
                       !info->approach_odd_known);

        if (info->train_approaching && !info->approach_even_occupied && !info->approach_odd_occupied)
            ImGui::TextDisabled("%s", ui::tr("Train approaching; parity not identified"));

        const bool road_warning = info->warned || info->closed || crossing.gates > 0.001f;
        draw_desk_lamp("Crossing lights", !road_warning, road_warning,
                       road_warning ? "Crossing lights active" : "Crossing lights off");
        draw_desk_lamp("Flashing", !road_warning, road_warning,
                       road_warning ? "Warning flashing" : "Normal / not flashing");
        draw_desk_lamp("Battery", false, false, "Battery telemetry unavailable", true);
        draw_desk_lamp("Signal ZG", !info->zg_enabled, info->zg_enabled,
                       info->zg_enabled ? "ZG enabled" : "ZG disabled");
        ImGui::TextDisabled("%s", ui::tr("Lamp failure detection is not connected to simulator telemetry"));

        // Road signal: alternating red lamps and a white moon lamp while open.
        const ImVec2 lamp = ImGui::GetCursorScreenPos();
        const bool first_red = road_warning && crossing.lights >= 0.5f;
        const bool second_red = road_warning && crossing.lights < 0.5f;
        ImDrawList* draw = ImGui::GetWindowDrawList();
        draw->AddCircleFilled(ImVec2(lamp.x + 8.0f, lamp.y + 8.0f), 6.0f,
                              first_red ? IM_COL32(255, 35, 35, 255) : IM_COL32(65, 20, 20, 255));
        draw->AddCircleFilled(ImVec2(lamp.x + 28.0f, lamp.y + 8.0f), 6.0f,
                              second_red ? IM_COL32(255, 35, 35, 255) : IM_COL32(65, 20, 20, 255));
        draw->AddCircleFilled(ImVec2(lamp.x + 48.0f, lamp.y + 8.0f), 6.0f,
                              road_warning ? IM_COL32(45, 45, 45, 255) : IM_COL32(225, 235, 245, 255));
        ImGui::Dummy(ImVec2(60.0f, 16.0f));
        ImGui::SameLine();
        ImGui::TextDisabled("%s", ui::tr("Road signal"));
        if (road_warning) {
            ImGui::TextDisabled("%s", ui::tr("Red lights"));
            if (crossing.sound) {
                ImGui::SameLine();
                ImGui::TextDisabled("- %s", ui::tr("Sound warning"));
            }
        } else {
            ImGui::TextDisabled("%s", ui::tr("White moon light"));
        }

        ImGui::TextDisabled("%s: %s", ui::tr("Train on crossing"), info->occupied ? ui::tr("Yes") : ui::tr("No"));
        ImGui::TextDisabled("%s: %s", ui::tr("Train in signal section"), info->train_in_signal_zone ? ui::tr("Yes") : ui::tr("No"));
        ImGui::TextDisabled("%s: %s", ui::tr("Route reserved"), info->route_reserved ? ui::tr("Yes") : ui::tr("No"));
        if (info->route_reserved)
            ImGui::TextDisabled("%s", ui::tr("A dispatcher route is reserved through this crossing"));

        if (info->protecting_signal_items.empty()) {
            ImGui::TextDisabled("%s", ui::tr("No protecting train signals linked"));
        } else {
            ImGui::Text("%s (%zu):", ui::tr("Nearby protecting signals"), info->protecting_signal_items.size());
            // One row per linked TDB signal item: repeated designations are
            // intentionally retained because they may be separate heads.
            for (const auto item : info->protecting_signal_items) {
                const auto designation = signal_designations_.find(item);
                if (designation == signal_designations_.end() || designation->second.empty()) {
                    ImGui::BulletText("#%u — %s", item, ui::tr("designation unknown"));
                } else {
                    ImGui::BulletText("%s  (#%u)", designation->second.c_str(), item);
                }
            }
        }

        const auto issue_command = [&](const char* action, const auto& local_action) {
            if (server_authoritative) {
                net_->send_crossing_command(uid, action);
                return true;
            }
            return local_action();
        };
        const bool can_control = !net_ || server_authoritative;
        if (!can_control)
            ImGui::TextDisabled("%s", ui::tr("Crossing controls require the dispatcher console on the server"));

        bool automatic = !info->manual;
        ImGui::BeginDisabled(!can_control || info->emergency_open);
        if (ImGui::Checkbox(ui::tr("Automatic control"), &automatic))
            issue_command(automatic ? "auto" : "manual", [&] { return crossings_sim_->set_manual_mode(uid, !automatic); });
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::TextDisabled("%s", info->zg_enabled ? ui::tr("ZG: ON") : ui::tr("ZG: OFF"));

        ImGui::BeginDisabled(!can_control);
        if (ImGui::Button(ui::tr("Enable ZG")))
            issue_command("zg-on", [&] { return crossings_sim_->set_zg_enabled(uid, true); });
        ImGui::SameLine();
        if (ImGui::Button(ui::tr("Disable ZG")))
            issue_command("zg-off", [&] { return crossings_sim_->set_zg_enabled(uid, false); });
        ImGui::EndDisabled();

        ImGui::BeginDisabled(!can_control || info->occupied || info->closing_pending);
        if (ImGui::Button(ui::tr("Close crossing")))
            issue_command("close", [&] { return crossings_sim_->manual_close(uid); });
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::BeginDisabled(!can_control || info->protected_by_train || info->closing_pending);
        if (ImGui::Button(ui::tr("Open crossing")))
            issue_command("open", [&] { return crossings_sim_->manual_open(uid); });
        ImGui::EndDisabled();

        ImGui::BeginDisabled(!can_control);
        if (ImGui::Button(ui::tr("Emergency road release")))
            issue_command("avo", [&] { return crossings_sim_->emergency_open(uid); });
        if (info->emergency_open) {
            ImGui::SameLine();
            if (ImGui::Button(ui::tr("Reset emergency mode")))
                issue_command("reset", [&] { return crossings_sim_->reset_emergency_mode(uid); });
        }
        ImGui::EndDisabled();

        ImGui::Separator();
        ImGui::PopID();
    }
    ImGui::End();
#endif
}

void CrossingView::apply_server_states(const std::span<const net::CrossingWireState> states) {
    if (!crossings_sim_) return;
    for (const auto& state : states)
        crossings_sim_->apply_server_state(state.uid, state.state, state.flags, state.approach_flags,
                                             state.barrier_position, state.close_remaining);
}

void CrossingView::stop_sound(audio::VoiceSink& sink) {
    for (auto& [_, crossing] : crossings_) {
        if (crossing.sound) crossing.sound->stop(sink);
        crossing.sound.reset();
    }
}

std::optional<std::vector<renderer::NodeAdjustment>> CrossingView::adjustments(const renderer::StreamedInstance& instance,
                                                                                renderer::ModelLibrary& library) {
    if (instance.kind != formats::WorldObjectKind::level_crossing) return std::nullopt;
    const auto found = crossings_.find(Key{instance.world_tile_x, instance.world_tile_z, instance.uid});
    if (found == crossings_.end()) return std::nullopt;
    const auto* model = library.find(instance.source_path);
    const auto* rig = model ? model->rig() : nullptr;
    if (!rig) return std::nullopt;
    std::vector<renderer::NodeAdjustment> nodes;
    for (std::size_t m = 0; m < rig->nodes.size(); ++m) {
        const auto& name = rig->nodes[m].name;
        // 0x420E7C: nodes named gate* are the gates, signal* the lights.
        const bool gate = starts_with_ignoring_case(name, "gate");
        const bool light = !gate && starts_with_ignoring_case(name, "signal");
        if (!gate && !light) continue;
        const float last = last_frame(*rig, static_cast<std::int32_t>(m));
        nodes.push_back({.matrix = static_cast<std::int32_t>(m), .frame = (gate ? found->second.gates : found->second.lights) * last});
    }
    // openRTS, as MSTS and Open Rails: a crossing's shape with neither gate*
    // nor signal* nodes swings every animated node as its gates. Pavlovsk's
    // depot gates rm_vorota2.s (nodes Box, Box.1; frame 0 across the track,
    // frame 1 open) stood shut while trains went through them. UNKNOWN
    // whether RTS does: the "gate" it compares with is in rts1.exe
    // (0x1E13FE, UTF-16), a fallback not seen.
    if (nodes.empty() && !rig->animations.empty()) {
        for (const auto& node : rig->animations.front().nodes) {
            if (node.matrix_index < 0 || (node.positions.empty() && node.rotations.empty())) continue;
            const float last = last_frame(*rig, node.matrix_index);
            nodes.push_back({.matrix = node.matrix_index, .frame = found->second.gates * last});
        }
    }
    return nodes;
}

std::uint8_t CrossingView::road_state(const std::uint32_t road_item) const {
    return crossings_sim_ ? static_cast<std::uint8_t>(crossings_sim_->state(road_item)) : 0;
}

float CrossingView::crossing_half_width(const std::uint32_t road_item) const {
    return crossings_sim_ ? static_cast<float>(crossings_sim_->half_width(road_item)) : 7.5f;
}

std::optional<bool> CrossingView::crossing_lighter_active(const renderer::StreamedInstance& instance) const {
    if (instance.kind != formats::WorldObjectKind::static_object || !is_crossing_lighter(instance.source_path))
        return std::nullopt;
    constexpr double max_distance_squared = 150.0 * 150.0;
    const double x = route_x(instance.position);
    const double z = route_z(instance.position);
    const Crossing* nearest = nullptr;
    double nearest_distance_squared = max_distance_squared;
    for (const auto& [_, crossing] : crossings_) {
        const double dx = x - route_x(crossing.object.position);
        const double dz = z - route_z(crossing.object.position);
        const double distance_squared = dx * dx + dz * dz;
        if (distance_squared < nearest_distance_squared) {
            nearest_distance_squared = distance_squared;
            nearest = &crossing;
        }
    }
    if (!nearest) return false;
    return nearest->warned || nearest->closed || nearest->gates > 0.001f;
}

std::size_t CrossingView::closed() const noexcept {
    return crossings_sim_ ? crossings_sim_->closed_count() : 0;
}

} // namespace openrts::viewer
