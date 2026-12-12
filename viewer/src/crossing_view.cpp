#include "crossing_view.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <iostream>
#include <set>

#include <glm/geometric.hpp>

#include <openrts/assets/model_loader.hpp>
#include <openrts/core/virtual_path.hpp>
#include <openrts/formats/sound.hpp>
#include <openrts/simulation/dispatcher.hpp>
#include <openrts/simulation/signals.hpp>
#include <openrts/simulation/speed_limits.hpp>
#include <openrts/simulation/track_traveller.hpp>

#include "ui_text.hpp"
#include "net_session.hpp"

#ifdef OPENRTS_HAS_IMGUI
#include <imgui.h>
#endif

namespace openrts::viewer {
namespace {

[[nodiscard]] bool starts_with_ignoring_case(const std::string& name, const std::string_view prefix) {
    if (name.size() < prefix.size()) return false;
    for (std::size_t i = 0; i < prefix.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(name[i])) != prefix[i]) return false;
    }
    return true;
}

// Compute each matrix's last key frame in one pass. Crossing adjustments are
// requested every rendered frame; rescanning every animation track separately
// for every gate/light node multiplied this work by the number of animated nodes.
[[nodiscard]] std::vector<float> last_frames(const assets::Model& rig) {
    std::vector<float> result(rig.nodes.size(), 0.0f);
    if (rig.animations.empty()) return result;
    for (const auto& node : rig.animations.front().nodes) {
        if (node.matrix_index < 0 || static_cast<std::size_t>(node.matrix_index) >= result.size()) continue;
        auto& last = result[static_cast<std::size_t>(node.matrix_index)];
        for (const auto& key : node.positions) last = (std::max)(last, static_cast<float>(key.frame));
        for (const auto& key : node.rotations) last = (std::max)(last, static_cast<float>(key.frame));
    }
    return result;
}

// RTS's world file name of a tile: w-004493+014580.w.
[[nodiscard]] std::string world_file_name(const std::int32_t tile_x, const std::int32_t tile_z) {
    char name[32];
    std::snprintf(name, sizeof name, "w%+07d%+07d.w", tile_x, tile_z);
    return name;
}

[[nodiscard]] double route_x(const formats::RoutePosition& p) {
    return static_cast<double>(p.tile_x) * formats::route_tile_size + p.x;
}

[[nodiscard]] double route_z(const formats::RoutePosition& p) {
    return static_cast<double>(p.tile_z) * formats::route_tile_size + p.z;
}

[[nodiscard]] bool is_crossing_lighter(const core::VirtualPath& path) {
    return core::fold_case(path.filename()) == "r-rrcros_lighters.s";
}

} // namespace

CrossingView::CrossingView(std::shared_ptr<const core::Vfs> vfs, core::VirtualPath route, const simulation::TrackNetwork* network)
    : vfs_(std::move(vfs)), route_(std::move(route)), network_(network), bank_(vfs_) {
    if (!network_) return;
    crossings_sim_ = std::make_unique<simulation::CrossingSystem>(*network_);

    // Register every route crossing at load time, not only those currently
    // inside the camera's streamed tile radius.
    std::set<TileKey> crossing_tiles;
    const auto& database = network_->database();
    for (std::uint32_t node_index = 1; node_index < network_->node_count(); ++node_index) {
        const auto* node = network_->node(node_index);
        if (!node) continue;
        for (const auto& placed : node->items) {
            if (placed.item >= database.items.size() ||
                database.items[placed.item].kind != formats::TrackItemKind::level_crossing) continue;
            const auto point = network_->point(node_index, placed.offset);
            if (point) crossing_tiles.emplace(point->tile_x, point->tile_z);
        }
    }
    for (const auto& tile : crossing_tiles) {
        const auto file = route_.resolve(std::string_view("WORLD")).value_or(route_).resolve(world_file_name(tile.first, tile.second));
        if (!file) continue;
        loading_.emplace(tile, std::async(std::launch::async,
            [vfs = vfs_, path = *file] { return formats::load_world_tile(*vfs, path); }));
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
            loading_.emplace(tile, std::async(std::launch::async, [vfs = vfs_, path = *file] { return formats::load_world_tile(*vfs, path); }));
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
    net_ = net;
    const bool server_authoritative = net_ && net_->openrts_server();
    // Complete the background load of all world tiles containing track
    // crossing items. Their automation is independent of camera visibility.
    for (auto it = loading_.begin(); it != loading_.end();) {
        if (it->second.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
            ++it;
            continue;
        }
        const auto tile_key = it->first;
        auto tile = it->second.get();
        auto cached = tiles_.emplace(tile_key, std::move(tile)).first;
        for (const auto& object : cached->second.objects) {
            if (object.kind != formats::WorldObjectKind::level_crossing) continue;
            const Key key{tile_key.first, tile_key.second, object.uid};
            const auto [found, inserted] = crossings_.try_emplace(key, Crossing{.object = object});
            if (inserted && crossings_sim_) crossings_sim_->add(object);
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
    // A crossing out of view goes quiet, but its simulation state stays:
    // camera visibility must never release a crossing under a train.
    for (auto& [_, crossing] : crossings_) {
        if (crossing.seen) continue;
        if (crossing.sound && sink) crossing.sound->stop(*sink);
        crossing.sound.reset();
        crossing.triggers.clear();
    }

    if (crossings_sim_) {
        crossings_sim_->set_speed_limits(limits);
        crossings_sim_->refresh_signal_links(signals);
        if (server_authoritative) {
            // The server owns closure, signal interlocking and barrier position.
            // A connected client applies snapshots and never runs a second controller.
            apply_server_states(net_->crossing_states());
        } else {
            crossings_sim_->update(trains, elapsed, signals, dispatcher);
        }
    }
    for (auto& [_, crossing] : crossings_) {
        const auto& object = crossing.object;
        const auto* info = crossings_sim_ ? crossings_sim_->info(object.uid) : nullptr;
        const bool closed = info && info->closed;
        const bool warned = info && info->warned;
        const bool old_closed = crossing.closed;
        const bool old_warned = crossing.warned;
        const bool old_emergency = info && info->emergency_open;
        const float old_gates = crossing.gates;
        const bool was = old_closed || old_warned;
        const bool now = closed || warned;
        if (now && !was) crossing.triggers.push_back(3);
        if (!now && was) crossing.triggers.push_back(4);
        if (warned && !old_warned) {
            event_log_.push_back(trf("Crossing %u: warning started", object.uid));
        }
        if (info && info->emergency_open && !old_emergency) {
            event_log_.push_back(trf("Crossing %u: emergency opening", object.uid));
        } else if (info && !info->emergency_open && old_emergency) {
            event_log_.push_back(trf("Crossing %u: emergency mode reset", object.uid));
        }
        if (closed && !old_closed) {
            event_log_.push_back(trf("Crossing %u: barriers closing", object.uid));
        } else if (!closed && old_closed) {
            event_log_.push_back(trf("Crossing %u: barriers opening", object.uid));
        }
        crossing.closed = closed;
        crossing.warned = warned;
        // A real barrier takes about 7..9 s to move; the 10 s notice delay
        // before closing is handled by CrossingSystem.
        const float gate_time = std::clamp(object.crossing_timing[2], 7.0f, 9.0f);
        if (server_authoritative && info) {
            crossing.gates = static_cast<float>(std::clamp(info->barrier_position, 0.0, 1.0));
        } else {
            const float target = closed ? 1.0f : 0.0f;
            const float step = elapsed / gate_time;
            crossing.gates = crossing.gates < target ? (std::min)(target, crossing.gates + step) : (std::max)(target, crossing.gates - step);
            if (crossings_sim_) crossings_sim_->set_barrier_position(object.uid, crossing.gates);
        }
        if (closed && old_gates < 0.999f && crossing.gates >= 0.999f) {
            event_log_.push_back(trf("Crossing %u: barriers fully closed", object.uid));
        }
        if (!warned && !closed && old_gates > 0.001f && crossing.gates <= 0.001f) {
            event_log_.push_back(trf("Crossing %u: fully open", object.uid));
        }
        if (event_log_.size() > 50) event_log_.erase(event_log_.begin(), event_log_.begin() + 10);
        const float light_step = elapsed / 2.0f;
        const bool lights_active = warned || closed || crossing.gates > 0.001f;
        if (lights_active) {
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

        // Sound is spatial and only played while the crossing is streamed;
        // its simulation state and barrier animation above remain active off-screen.
        if (!crossing.seen || !sink) continue;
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
    if (!ImGui::Begin(tr("Crossing control###crossing_control"), open)) {
        ImGui::End();
        return;
    }
    if (!crossings_sim_) {
        ImGui::TextDisabled("%s", tr("Crossing system is not available"));
        ImGui::End();
        return;
    }
    ImGui::Text("%s: %zu    %s: %zu", tr("Crossings"), crossings_.size(), tr("Closed"), crossings_sim_->closed_count());
    static char crossing_search[64] = {};
    ImGui::InputText("Search by UID", crossing_search, sizeof(crossing_search));
    ImGui::Separator();
    bool any_matching_crossing = false;
    if (crossings_.empty()) {
        ImGui::TextDisabled("%s", loading_.empty() ? tr("No crossings found on this route") : tr("Loading crossings..."));
    }
    for (auto& [key, crossing] : crossings_) {
        (void)key;
        const auto uid = crossing.object.uid;
        const auto uid_text = std::to_string(uid);
        if (crossing_search[0] != '\0' &&
            uid_text.find(crossing_search) == std::string::npos)
            continue;
        const auto* info = crossings_sim_->info(uid);
        if (!info) continue;
        any_matching_crossing = true;
        ImGui::PushID(static_cast<int>(uid));
        ImGui::Text("%s #%u", tr("Crossing"), uid);
        if (info->closing_pending) {
            ImGui::TextColored(ImVec4(1.0f, 0.72f, 0.20f, 1.0f), "%s: %.0f %s",
                               tr("Warning before closing"), info->close_remaining, tr("seconds"));
        } else if (info->closed && crossing.gates < 0.999f) {
            ImGui::TextColored(ImVec4(1.0f, 0.55f, 0.20f, 1.0f), "%s", tr("Barriers lowering"));
        } else if (info->closed) {
            ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.30f, 1.0f), "%s", tr("Closed"));
        } else if (crossing.gates > 0.001f) {
            ImGui::TextColored(ImVec4(1.0f, 0.72f, 0.20f, 1.0f), "%s", tr("Barriers raising"));
        } else {
            ImGui::TextColored(ImVec4(0.35f, 0.85f, 0.45f, 1.0f), "%s", tr("Crossing open"));
        }
        ImGui::SameLine();
        ImGui::TextDisabled("(%s)", info->manual ? tr("Manual mode") : tr("Automatic mode"));
        if (info->signal_blocked) {
            ImGui::TextColored(ImVec4(1.0f, 0.20f, 0.18f, 1.0f), "%s", tr("PROTECTIVE SIGNALS: STOP - LOCKED"));
        }

        // Railway attendant's control desk lamps. Grey means that the current
        // simulator data does not expose this electrical/diagnostic input.
        const auto draw_desk_lamp = [&](const char* label, const bool white_on, const bool red_on,
                                        const char* status, const bool unavailable = false) {
            ImGui::Text("%s", tr(label));
            ImGui::SameLine(0.0f, 12.0f);
            const ImVec2 p = ImGui::GetCursorScreenPos();
            ImDrawList* lamps = ImGui::GetWindowDrawList();
            const ImU32 white = unavailable ? IM_COL32(75, 75, 75, 255) :
                (white_on ? IM_COL32(245, 245, 235, 255) : IM_COL32(65, 65, 65, 255));
            const ImU32 red = unavailable ? IM_COL32(75, 75, 75, 255) :
                (red_on ? IM_COL32(245, 35, 30, 255) : IM_COL32(65, 25, 25, 255));
            lamps->AddCircleFilled(ImVec2(p.x + 7.0f, p.y + 8.0f), 5.5f, white);
            lamps->AddCircleFilled(ImVec2(p.x + 23.0f, p.y + 8.0f), 5.5f, red);
            ImGui::Dummy(ImVec2(34.0f, 16.0f));
            ImGui::SameLine();
            ImGui::TextDisabled("%s", tr(status));
        };
        const bool approach = info->train_approaching;
        draw_desk_lamp("Approach even", !approach, approach,
                       approach ? "Train approaching; parity not identified" : "No train on approach");
        draw_desk_lamp("Approach odd", !approach, approach,
                       approach ? "Train approaching; parity not identified" : "No train on approach");
        if (approach)
            ImGui::TextDisabled("%s", tr("Even/odd approach direction is not available from the current route telemetry"));
        const bool road_warning = info->warned || info->closed || crossing.gates > 0.001f;
        draw_desk_lamp("Crossing lights", !road_warning, road_warning,
                       road_warning ? "Crossing lights active" : "Crossing lights off");
        draw_desk_lamp("Flashing", !road_warning, road_warning,
                       road_warning ? "Warning flashing" : "Normal / not flashing");
        draw_desk_lamp("Battery", false, false, "Battery telemetry unavailable", true);
        draw_desk_lamp("Signal ZG", !info->zg_enabled, info->zg_enabled,
                       info->zg_enabled ? "ZG enabled" : "ZG disabled");
        ImGui::TextDisabled("%s", tr("Lamp failure detection is not connected to simulator telemetry"));

        // Ukrainian road-crossing indication: two alternating red lamps while
        // the crossing is protected, and a white lunar lamp while it is open.
        const ImVec2 lamp = ImGui::GetCursorScreenPos();
        const bool road_red = info->warned || info->closed || crossing.gates > 0.001f;
        const bool first_red = road_red && crossing.lights >= 0.5f;
        const bool second_red = road_red && crossing.lights < 0.5f;
        ImDrawList* draw = ImGui::GetWindowDrawList();
        draw->AddCircleFilled(ImVec2(lamp.x + 8.0f, lamp.y + 8.0f), 6.0f,
                              first_red ? IM_COL32(255, 35, 35, 255) : IM_COL32(65, 20, 20, 255));
        draw->AddCircleFilled(ImVec2(lamp.x + 28.0f, lamp.y + 8.0f), 6.0f,
                              second_red ? IM_COL32(255, 35, 35, 255) : IM_COL32(65, 20, 20, 255));
        draw->AddCircleFilled(ImVec2(lamp.x + 48.0f, lamp.y + 8.0f), 6.0f,
                              road_red ? IM_COL32(45, 45, 45, 255) : IM_COL32(225, 235, 245, 255));
        ImGui::Dummy(ImVec2(60.0f, 16.0f));
        ImGui::SameLine();
        ImGui::TextDisabled("%s", tr("Road signal"));
        if (road_red) {
            ImGui::TextDisabled("%s", tr("Red lights"));
            if (crossing.sound) {
                ImGui::SameLine();
                ImGui::TextDisabled("· %s", tr("Sound warning"));
            }
        } else ImGui::TextDisabled("%s", tr("White moon light"));
        if (info->occupied) ImGui::TextDisabled("%s", tr("Train on crossing"));
        else if (info->protected_by_train) ImGui::TextDisabled("%s", tr("Train approaches"));
        const ImVec2 approach_pos = ImGui::GetCursorScreenPos();
        ImDrawList* approach_draw = ImGui::GetWindowDrawList();
        approach_draw->AddCircleFilled(ImVec2(approach_pos.x + 6.0f, approach_pos.y + 7.0f), 5.0f,
                                       info->approach_even ? IM_COL32(255, 190, 35, 255) : IM_COL32(65, 55, 35, 255));
        ImGui::Dummy(ImVec2(14.0f, 14.0f));
        ImGui::SameLine();
        ImGui::TextDisabled("%s", tr("Even approach (Ч / ПЧ / 2 / З2)"));
        ImGui::SameLine();
        const ImVec2 odd_pos = ImGui::GetCursorScreenPos();
        approach_draw->AddCircleFilled(ImVec2(odd_pos.x + 6.0f, odd_pos.y + 7.0f), 5.0f,
                                       info->approach_odd ? IM_COL32(255, 190, 35, 255) : IM_COL32(65, 55, 35, 255));
        ImGui::Dummy(ImVec2(14.0f, 14.0f));
        ImGui::SameLine();
        ImGui::TextDisabled("%s", tr("Odd approach (Н / ПН / 1 / З1)"));
        if (info->route_reserved) ImGui::TextDisabled("%s", tr("A dispatcher route is reserved through this crossing"));

        std::string linked_signals;
        for (const auto item : info->protecting_signal_items) {
            if (!linked_signals.empty()) linked_signals += ", ";
            linked_signals += "#" + std::to_string(item);
        }
        if (linked_signals.empty()) {
            ImGui::TextDisabled("%s", tr("No protecting train signals linked"));
        } else {
            ImGui::TextWrapped("%s: %s", tr("Protecting train signals"), linked_signals.c_str());
        }

        const bool server_authoritative = net_ && net_->openrts_server();
        // A dispatcher console does not send openrts_hello (that handshake is
        // only for player clients), so openrts_server() stays false there.
        // It is nevertheless an authenticated server-side control session:
        // the server accepts 0x45D9 from both console and OpenRTS players.
        const bool remote_control = net_ && (server_authoritative || net_->console());
        const bool can_control = !net_ || remote_control;
        const auto issue_command = [&](const char* action, const auto& local_action) {
            if (remote_control) {
                net_->send_crossing_command(uid, action);
                return true;
            }
            return local_action();
        };
        if (!can_control)
            ImGui::TextDisabled("%s", tr("Crossing controls require a connection to the OpenRTS server"));

        bool automatic = !info->manual;
        ImGui::BeginDisabled(!can_control || info->emergency_open);
        if (ImGui::Checkbox(tr("Automatic control"), &automatic))
            issue_command(automatic ? "auto" : "manual", [&] { return crossings_sim_->set_manual_mode(uid, !automatic); });
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::TextDisabled("%s", info->zg_enabled ? tr("ZG: ON") : tr("ZG: OFF"));
        ImGui::BeginDisabled(!can_control);
        if (ImGui::Button(tr("Enable ZG")))
            issue_command("zg-on", [&] { return crossings_sim_->set_zg_enabled(uid, true); });
        ImGui::SameLine();
        if (ImGui::Button(tr("Disable ZG")))
            issue_command("zg-off", [&] { return crossings_sim_->set_zg_enabled(uid, false); });
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::BeginDisabled(!can_control || info->closed || info->occupied || info->closing_pending);
        if (ImGui::Button(tr("Close crossing")))
            issue_command("close", [&] { return crossings_sim_->manual_close(uid); });
        ImGui::EndDisabled();
        if (info->occupied) ImGui::TextDisabled("%s", tr("Manual closing is blocked while a train is on the crossing"));
        ImGui::SameLine();
        const bool unsafe_to_open = info->protected_by_train || info->closing_pending;
        ImGui::BeginDisabled(!can_control || ((!info->closed && !info->signal_blocked) || unsafe_to_open));
        if (ImGui::Button(tr("Open crossing")))
            issue_command("open", [&] { return crossings_sim_->manual_open(uid); });
        ImGui::EndDisabled();
        if (unsafe_to_open)
            ImGui::TextDisabled("%s", tr("Opening is blocked while a train has authority, approaches, or occupies the crossing"));
        if (info->emergency_open) {
            ImGui::TextColored(ImVec4(1.0f, 0.25f, 0.20f, 1.0f), "%s", tr("Emergency mode"));
            ImGui::BeginDisabled(!can_control);
            if (ImGui::Button(tr("Reset emergency mode")))
                issue_command("reset", [&] { return crossings_sim_->reset_emergency_mode(uid); });
            ImGui::EndDisabled();
        } else {
            ImGui::BeginDisabled(!can_control);
            if (ImGui::Button(tr("АВО"))) ImGui::OpenPopup(tr("Confirm emergency opening"));
            ImGui::EndDisabled();
            if (ImGui::BeginPopupModal(tr("Confirm emergency opening"), nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
                ImGui::TextWrapped("%s", tr("Emergency opening requests road release. If a train physically occupies the crossing, the barriers stay closed until it clears. Detected protecting train signals remain at STOP until emergency mode is reset."));
                ImGui::BeginDisabled(!can_control);
                if (ImGui::Button(tr("Yes"))) {
                    issue_command("avo", [&] { return crossings_sim_->emergency_open(uid); });
                    ImGui::CloseCurrentPopup();
                }
                ImGui::EndDisabled();
                ImGui::SameLine();
                if (ImGui::Button(tr("Cancel"))) ImGui::CloseCurrentPopup();
                ImGui::EndPopup();
            }
        }
        ImGui::Separator();
        ImGui::PopID();
    }
    if (!any_matching_crossing && crossing_search[0] != '\0')
        ImGui::TextDisabled("%s", "No crossings match this UID");
    ImGui::Spacing();
    ImGui::TextUnformatted(tr("Event log"));
    ImGui::BeginChild("##crossing_event_log", ImVec2(0.0f, 130.0f), true);
    if (event_log_.empty()) {
        ImGui::TextDisabled("%s", tr("No crossing events yet"));
    } else {
        const auto first = event_log_.size() > 12 ? event_log_.size() - 12 : 0;
        for (std::size_t i = first; i < event_log_.size(); ++i)
            ImGui::TextWrapped("%s", event_log_[i].c_str());
    }
    ImGui::EndChild();
    ImGui::End();
#endif
}

void CrossingView::apply_server_states(const std::span<const net::CrossingWireState> states) {
    if (!crossings_sim_) return;
    // Keep only the simulation snapshot here. The regular visual update below
    // compares old and new states once, animates lights and records transitions.
    for (const auto& state : states)
        crossings_sim_->apply_server_state(state.uid, state.state, state.flags, state.barrier_position, state.close_remaining,
                                           state.approach_directions);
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
    const auto animation_last_frames = last_frames(*rig);
    for (std::size_t m = 0; m < rig->nodes.size(); ++m) {
        const auto& name = rig->nodes[m].name;
        // 0x420E7C: nodes named gate* are the gates, signal* the lights.
        const bool gate = starts_with_ignoring_case(name, "gate");
        const bool light = !gate && starts_with_ignoring_case(name, "signal");
        if (!gate && !light) continue;
        const float last = animation_last_frames[m];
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
            const float last = animation_last_frames[static_cast<std::size_t>(node.matrix_index)];
            nodes.push_back({.matrix = node.matrix_index, .frame = found->second.gates * last});
        }
    }
    return nodes;
}

std::optional<bool> CrossingView::crossing_lighter_active(const renderer::StreamedInstance& instance) const {
    if (instance.kind != formats::WorldObjectKind::static_object || !is_crossing_lighter(instance.source_path))
        return std::nullopt;

    // The flashing-light shape is a separate Static in MSTS world files, not
    // a child of LevelCr. Associate it spatially with the nearest crossing.
    // A 150 m limit prevents unrelated signal/lamp statics being captured.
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

    // Keep the separate R-rrcros_lighters animation alive through the complete
    // gate-opening movement; it goes dark only once both barriers are fully up.
    return nearest->warned || nearest->closed || nearest->gates > 0.001f;
}

std::uint8_t CrossingView::road_state(const std::uint32_t road_item) const {
    return crossings_sim_ ? static_cast<std::uint8_t>(crossings_sim_->state(road_item)) : 0;
}

float CrossingView::crossing_half_width(const std::uint32_t road_item) const {
    return crossings_sim_ ? static_cast<float>(crossings_sim_->half_width(road_item)) : 7.5f;
}

std::size_t CrossingView::closed() const noexcept {
    return crossings_sim_ ? crossings_sim_->closed_count() : 0;
}

std::vector<trackmap::MapMark> CrossingView::map_markers() const {
    std::vector<trackmap::MapMark> marks;
    marks.reserve(crossings_.size());
    for (const auto& [_, crossing] : crossings_) {
        const auto* info = crossings_sim_ ? crossings_sim_->info(crossing.object.uid) : nullptr;
        if (!info) continue;
        const bool fully_closed = info->barriers_fully_closed;
        const bool moving_or_warning = info->warned || info->closing_pending || info->closed ||
                                       crossing.gates > 0.001f;
        const ImU32 colour = fully_closed ? IM_COL32(220, 35, 35, 255)
                            : moving_or_warning ? IM_COL32(255, 190, 0, 255)
                                                : IM_COL32(245, 245, 245, 255);
        const ImU32 letter_colour = fully_closed ? IM_COL32(255, 255, 255, 255)
                                   : moving_or_warning ? IM_COL32(30, 30, 30, 255)
                                                       : IM_COL32(25, 25, 25, 255);
        const auto& p = crossing.object.position;
        simulation::TrackPoint at{
            .tile_x = p.tile_x, .tile_z = p.tile_z,
            .x = p.x, .y = p.y, .z = p.z
        };
        marks.push_back({.at = at, .colour = colour, .letter = "X",
                         .letter_colour = letter_colour, .radius = 8.0f, .ring = false,
                         .label = std::to_string(crossing.object.uid)});
    }
    return marks;
}

} // namespace openrts::viewer
