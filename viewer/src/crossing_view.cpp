#include "crossing_view.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <iostream>
#include <string_view>

#ifdef OPENRTS_HAS_IMGUI
#include <imgui.h>
#include <openrts/ui/text.hpp>
#endif

#include <glm/geometric.hpp>

#include <openrts/core/load_budget.hpp>
#include <openrts/assets/route_content.hpp>
#include <openrts/assets/model_loader.hpp>
#include <openrts/formats/sound.hpp>
#include <openrts/simulation/track_traveller.hpp>
#include <openrts/diagram/draw.hpp>

#include "key_layout.hpp"

namespace openrts::viewer {
namespace {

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

[[nodiscard]] double route_x(const formats::RoutePosition& p) {
    return static_cast<double>(p.tile_x) * formats::route_tile_size + p.x;
}

[[nodiscard]] double route_z(const formats::RoutePosition& p) {
    return static_cast<double>(p.tile_z) * formats::route_tile_size + p.z;
}

[[nodiscard]] bool is_crossing_lighter(const core::VirtualPath& path) {
    return core::fold_case(path.filename()) == "r-rrcros_lighters.s";
}

// RTS's world file name of a tile: w-004493+014580.w.
[[nodiscard]] std::string world_file_name(const std::int32_t tile_x, const std::int32_t tile_z) {
    char name[32];
    std::snprintf(name, sizeof name, "w%+07d%+07d.w", tile_x, tile_z);
    return name;
}

} // namespace

CrossingView::CrossingView(std::shared_ptr<const core::Vfs> vfs, core::VirtualPath route, const simulation::TrackNetwork* network)
    : vfs_(std::move(vfs)), route_(std::move(route)), network_(network), bank_(vfs_) {
    if (network_) crossings_sim_ = std::make_unique<simulation::CrossingSystem>(*network_);

    // Register every crossing in the route at startup, not only the ones
    // whose 3D models happen to be streamed near the camera. Otherwise the
    // single-player control panel and the server state mirror omit remote
    // crossings until the player drives close to them.
    if (crossings_sim_) {
        if (const auto world = assets::RouteContent::open(*vfs_, route_)) {
            for (const auto& [_, file] : world->world_tiles()) {
                const auto tile = world->read_world_tile(file);
                if (!tile.ok()) continue;
                for (const auto& object : tile.objects) {
                    if (!formats::is_railway_level_crossing(object)) continue;
                    const Key key{object.position.tile_x, object.position.tile_z, object.uid};
                    if (crossings_.contains(key)) continue;
                    crossings_.emplace(key, Crossing{.object = object});
                    crossings_sim_->add(object);
                }
            }
        }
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
            loading_.emplace(tile, std::async(std::launch::async, [vfs = vfs_, path = *file] { const core::LoadSlot load_slot; return assets::RouteContent::world_tile_copy(*vfs, path); }));
            return nullptr;
        }
        if (job->second.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return nullptr;
        found = tiles_.emplace(tile, job->second.get()).first;
        loading_.erase(job);
    }
    for (const auto& object : found->second.objects) {
        if (formats::is_railway_level_crossing(object) && object.uid == std::get<2>(key)) return &object;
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
                          const std::span<const SceneLists::Entry> entries, const std::vector<const simulation::Train*>& trains, const glm::vec3& listener, audio::VoiceSink* sink,
                          const float gain, const simulation::SpeedLimits* limits, simulation::SignalSystem* signals,
                          const simulation::Dispatcher* dispatcher,
                          const std::map<std::uint32_t, std::string>* signal_names,
                          const std::map<std::uint32_t, net::CrossingStatePacket>* server_states) {
    for (auto& [_, crossing] : crossings_) crossing.seen = false;
    for (const auto& entry : entries) {
        if (entry.index >= visible.size()) break;
        const auto& instance = visible[entry.index];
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

    if (signal_names) signal_designations_ = *signal_names;

    if (crossings_sim_) {
        if (server_states) {
            // Link nearby signal heads for the inspector only; state decisions
            // remain exclusively on the server.
            crossings_sim_->refresh_signal_links(signals);
            for (const auto& [uid, state] : *server_states)
                crossings_sim_->apply_server_state(uid, state.state, state.flags, state.barrier_position,
                                                   state.close_remaining, state.directions, state.approach_distance);
        } else {
            crossings_sim_->set_mode(crossing_mode());
            crossings_sim_->set_speed_limits(limits);
            if (signal_names) {
                crossings_sim_->set_signal_namer([signal_names](const std::uint32_t item) {
                    const auto found = signal_names->find(item);
                    return found == signal_names->end() ? std::string{} : found->second;
                });
            }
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

        // A real barrier takes 7..9 s; the lights swing to and fro in 2 s
        // while warned (0x420E7C, PROBABLE times). RTS mode takes the
        // route's own LevelCrTiming value instead.
        if (server_states && info) {
            crossing.gates = static_cast<float>(std::clamp(info->barrier_position, 0.0, 1.0));
        } else {
            const float gate_time = info && info->barrier_time > 0.0 ? static_cast<float>(info->barrier_time) : 8.0f;
            const float target = closed ? 1.0f : 0.0f;
            const float step = elapsed / gate_time;
            crossing.gates = crossing.gates < target ? (std::min)(target, crossing.gates + step)
                                                       : (std::max)(target, crossing.gates - step);
        }
        if (crossings_sim_) crossings_sim_->set_barrier_position(object.uid, crossing.gates);
        // Match 0.71: smoothly sweep the light animation over two seconds
        // while warning, and return it to the dark frame when the crossing opens.
        const bool lights_active = warned || closed || crossing.gates > 0.001f;
        if (lights_active) {
            const float step = elapsed / 2.0f;
            crossing.lights += crossing.lights_rising ? step : -step;
            if (crossing.lights >= 1.0f) {
                crossing.lights = 1.0f;
                crossing.lights_rising = false;
            } else if (crossing.lights <= 0.0f) {
                crossing.lights = 0.0f;
                crossing.lights_rising = true;
            }
        } else {
            crossing.lights = (std::max)(0.0f, crossing.lights - elapsed / 2.0f);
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

void CrossingView::draw_panel(bool* open, std::function<bool(std::uint32_t, net::CrossingCommandKind)> send_command) {
#ifdef OPENRTS_HAS_IMGUI
    ImGui::SetNextWindowPos(ImVec2(18.0f, 58.0f), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize(ImVec2(690.0f, 650.0f), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin(ui::tr("Crossing control###crossing_control"), open)) {
        ImGui::End();
        return;
    }
    if (!crossings_sim_ || crossings_.empty()) {
        ImGui::TextDisabled("%s", ui::tr("Crossing system is not available"));
        ImGui::End();
        return;
    }

    ImGui::Text("%s: %zu    %s: %zu", ui::tr("Crossings"), crossings_sim_->size(),
                ui::tr("Closed"), crossings_sim_->closed_count());
    ImGui::SameLine();
    ImGui::TextDisabled("%s", ui::tr(send_command ? "SERVER" : "LOCAL"));
    ImGui::Separator();

    const auto make_label = [](const Crossing& crossing) {
        const auto name = crossing.object.shape_file.stem().string();
        return (name.empty() ? std::string("Переїзд") : name) + "  #" + std::to_string(crossing.object.uid);
    };
    const auto current = std::find_if(crossings_.begin(), crossings_.end(), [&](const auto& entry) {
        return entry.second.object.uid == selected_crossing_uid_;
    });
    if (current == crossings_.end()) selected_crossing_uid_ = crossings_.begin()->second.object.uid;
    const auto selected_now = std::find_if(crossings_.begin(), crossings_.end(), [&](const auto& entry) {
        return entry.second.object.uid == selected_crossing_uid_;
    });
    const std::string selected_label = selected_now == crossings_.end() ? std::string{} : make_label(selected_now->second);
    ImGui::SetNextItemWidth(-1.0f);
    if (ImGui::BeginCombo(ui::tr("Crossing###crossing_select"), selected_label.c_str())) {
        for (const auto& [key, crossing] : crossings_) {
            (void)key;
            const auto uid = crossing.object.uid;
            const auto label = make_label(crossing);
            const bool is_selected = uid == selected_crossing_uid_;
            if (ImGui::Selectable(label.c_str(), is_selected)) selected_crossing_uid_ = uid;
            if (is_selected) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }

    const auto selected = std::find_if(crossings_.begin(), crossings_.end(), [&](const auto& entry) {
        return entry.second.object.uid == selected_crossing_uid_;
    });
    if (selected == crossings_.end()) {
        ImGui::End();
        return;
    }
    const auto uid = selected->second.object.uid;
    const auto& crossing = selected->second;
    const auto& object = crossing.object;
    const auto* info = crossings_sim_->info(uid);
    if (!info) {
        ImGui::TextDisabled("%s", ui::tr("Waiting for crossing state"));
        ImGui::End();
        return;
    }

    ImGui::Text("%s", selected_label.c_str());
    const char* state = info->closed ? ui::tr("CLOSED") : info->warned ? ui::tr("WARNING") : ui::tr("OPEN");
    const ImVec4 state_colour = info->closed ? ImVec4(1.0f, 0.25f, 0.20f, 1.0f)
                                  : info->warned ? ImVec4(1.0f, 0.72f, 0.20f, 1.0f)
                                                 : ImVec4(0.35f, 0.85f, 0.45f, 1.0f);
    ImGui::SameLine();
    ImGui::TextColored(state_colour, "%s", state);
    ImGui::SameLine();
    ImGui::TextDisabled("%s", info->manual ? ui::tr("MANUAL") : ui::tr("AUTO"));

    // Industrial ЩПС-2000 style mimic panel. The left and right approach
    // detectors are independent: only the side from which the train approaches
    // is illuminated. The centre occupancy lamp is driven by the train body.
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    constexpr float width = 640.0f;
    constexpr float height = 218.0f;
    ImDrawList* draw = ImGui::GetWindowDrawList();
    const float mid_x = origin.x + width * 0.5f;
    const float track_y = origin.y + 104.0f;
    const float road_y = origin.y + 104.0f;
    const bool warning = info->warned || info->closed || crossing.gates > 0.001f;
    const ImU32 panel_bg = IM_COL32(24, 31, 36, 255);
    draw->AddRectFilled(origin, ImVec2(origin.x + width, origin.y + height), panel_bg, 5.0f);
    draw->AddRect(origin, ImVec2(origin.x + width, origin.y + height), IM_COL32(95, 112, 119, 255), 1.0f, 0, 1.0f);
    draw->AddText(ImVec2(origin.x + 14.0f, origin.y + 10.0f), IM_COL32(220, 225, 225, 255), "ЩПС-2000  /  ПЕРЕЇЗДНА СИГНАЛІЗАЦІЯ");
    diagram::draw_crossing_glyph(draw, ImVec2(origin.x + width - 34.0f, origin.y + 25.0f), 8.0f, info->closed ? 2 : info->warned ? 1 : 0, true);
    draw->AddLine(ImVec2(origin.x + 22.0f, track_y - 5.0f), ImVec2(origin.x + width - 22.0f, track_y - 5.0f),
                  IM_COL32(185, 193, 198, 255), 4.0f);
    draw->AddLine(ImVec2(origin.x + 22.0f, track_y + 5.0f), ImVec2(origin.x + width - 22.0f, track_y + 5.0f),
                  IM_COL32(185, 193, 198, 255), 4.0f);
    // Road crosses the railway at right angles.
    draw->AddLine(ImVec2(mid_x, origin.y + 48.0f), ImVec2(mid_x, origin.y + 180.0f),
                  IM_COL32(174, 145, 102, 255), 22.0f);
    draw->AddLine(ImVec2(mid_x - 8.0f, origin.y + 48.0f), ImVec2(mid_x - 8.0f, origin.y + 180.0f),
                  IM_COL32(235, 225, 205, 170), 1.0f);
    draw->AddLine(ImVec2(mid_x + 8.0f, origin.y + 48.0f), ImVec2(mid_x + 8.0f, origin.y + 180.0f),
                  IM_COL32(235, 225, 205, 170), 1.0f);
    // Approach section rails and two directional sensor lamps.
    const auto sensor = [&](float x, const char* caption, bool active, bool toward_centre) {
        const ImU32 colour = active ? IM_COL32(255, 174, 38, 255) : IM_COL32(48, 62, 69, 255);
        const float y = origin.y + 69.0f;
        draw->AddCircleFilled(ImVec2(x, y), 10.0f, colour);
        draw->AddCircle(ImVec2(x, y), 10.0f, IM_COL32(180, 190, 194, 255), 0, 1.5f);
        draw->AddText(ImVec2(x - 34.0f, y - 25.0f), IM_COL32(215, 222, 224, 255), caption);
        const float end_x = toward_centre ? mid_x - 28.0f : mid_x + 28.0f;
        draw->AddLine(ImVec2(x, track_y), ImVec2(end_x, track_y),
                      active ? IM_COL32(255, 174, 38, 255) : IM_COL32(83, 96, 102, 255), 5.0f);
    };
    sensor(origin.x + 112.0f, "ДАТЧИК А", info->approach_even, true);
    sensor(origin.x + width - 112.0f, "ДАТЧИК Б", info->approach_odd, false);
    // Train marker is only placed on the side whose detector is active; when
    // occupied, it is drawn directly over the crossing.
    const float approach_ratio = info->approach_distance >= 0.0
        ? std::clamp(static_cast<float>(info->approach_distance / (std::max)(info->approach_length, 1.0)), 0.0f, 1.0f)
        : 1.0f;
    const float train_x = info->occupied ? mid_x : info->approach_even ? mid_x - 220.0f * approach_ratio
                              : info->approach_odd ? mid_x + 220.0f * approach_ratio : -1.0f;
    if (train_x >= 0.0f) {
        const ImU32 train_colour = IM_COL32(255, 210, 72, 255);
        draw->AddRectFilled(ImVec2(train_x - 22.0f, track_y - 12.0f), ImVec2(train_x + 22.0f, track_y + 12.0f),
                            train_colour, 3.0f);
        draw->AddRect(ImVec2(train_x - 22.0f, track_y - 12.0f), ImVec2(train_x + 22.0f, track_y + 12.0f),
                      IM_COL32(35, 40, 42, 255), 0, 0, 1.5f);
        draw->AddLine(ImVec2(train_x - 12.0f, track_y - 8.0f), ImVec2(train_x - 12.0f, track_y + 8.0f),
                      IM_COL32(45, 55, 60, 255), 2.0f);
        draw->AddLine(ImVec2(train_x + 12.0f, track_y - 8.0f), ImVec2(train_x + 12.0f, track_y + 8.0f),
                      IM_COL32(45, 55, 60, 255), 2.0f);
    }
    const ImU32 red_on = warning ? IM_COL32(255, 35, 28, 255) : IM_COL32(55, 24, 24, 255);
    draw->AddCircleFilled(ImVec2(mid_x - 26.0f, origin.y + 42.0f), 7.0f,
                          warning && crossing.lights >= 0.5f ? red_on : IM_COL32(55, 24, 24, 255));
    draw->AddCircleFilled(ImVec2(mid_x + 26.0f, origin.y + 42.0f), 7.0f,
                          warning && crossing.lights < 0.5f ? red_on : IM_COL32(55, 24, 24, 255));
    const float gate_y = origin.y + 151.0f;
    const float gate_dx = 64.0f * (1.0f - crossing.gates);
    draw->AddCircleFilled(ImVec2(mid_x - 40.0f, gate_y), 5.0f, IM_COL32(225, 225, 225, 255));
    draw->AddLine(ImVec2(mid_x - 40.0f, gate_y), ImVec2(mid_x - 40.0f - gate_dx, gate_y - 18.0f * crossing.gates),
                  IM_COL32(235, 220, 185, 255), 5.0f);
    draw->AddCircleFilled(ImVec2(mid_x + 40.0f, gate_y), 5.0f, IM_COL32(225, 225, 225, 255));
    draw->AddLine(ImVec2(mid_x + 40.0f, gate_y), ImVec2(mid_x + 40.0f + gate_dx, gate_y - 18.0f * crossing.gates),
                  IM_COL32(235, 220, 185, 255), 5.0f);
    draw->AddText(ImVec2(origin.x + 18.0f, origin.y + 188.0f), IM_COL32(200, 210, 214, 255),
                  info->occupied ? "ПОЇЗД НА ПЕРЕЇЗДІ" : info->route_reserved ? "ПЕРЕЇЗД У ЗАДАНОМУ МАРШРУТІ"
                  : info->approach_even ? "ПОЇЗД: НАБЛИЖЕННЯ З БОКУ А"
                  : info->approach_odd ? "ПОЇЗД: НАБЛИЖЕННЯ З БОКУ Б" : "КОЛІЯ ВІЛЬНА");
    ImGui::Dummy(ImVec2(width, height));
    ImGui::TextDisabled("Датчик А: %s    Датчик Б: %s    Поїзд на переїзді: %s",
                        info->approach_even ? "СПРАЦЮВАВ" : "ВІЛЬНИЙ",
                        info->approach_odd ? "СПРАЦЮВАВ" : "ВІЛЬНИЙ",
                        info->occupied ? "ТАК" : "НІ");
    if (info->approach_distance >= 0.0 && !info->occupied)
        ImGui::TextDisabled("Відстань поїзда до переїзду: %.0f м", info->approach_distance);
    ImGui::TextDisabled("%s: %.0f%%    %s: %.1f s", ui::tr("Barrier position"),
                        crossing.gates * 100.0f, ui::tr("Close timer"), info->close_remaining);
    if (info->route_reserved || info->train_in_signal_zone || info->protected_by_train)
        ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.15f, 1.0f), "%s", ui::tr("OPENING INTERLOCK: train / route protection active"));
    if (info->signal_blocked)
        ImGui::TextColored(ImVec4(1.0f, 0.20f, 0.18f, 1.0f), "%s", ui::tr("PROTECTIVE SIGNALS: STOP"));
    ImGui::TextDisabled("%s: %u    %s: %zu", ui::tr("Rail items"), static_cast<unsigned>(object.rail_items.size()),
                        ui::tr("Road items"), object.road_items.size());

    bool automatic = !info->manual;
    if (ImGui::Checkbox(ui::tr("Automatic control"), &automatic)) {
        if (send_command) send_command(uid, automatic ? net::CrossingCommandKind::automatic : net::CrossingCommandKind::manual_enable);
        else crossings_sim_->set_manual_mode(uid, !automatic);
    }
    ImGui::SameLine();
    ImGui::TextDisabled("%s", info->zg_enabled ? ui::tr("ZG: ON") : ui::tr("ZG: OFF"));
    if (ImGui::Button(ui::tr("Close"))) {
        if (send_command) send_command(uid, net::CrossingCommandKind::manual_close);
        else crossings_sim_->manual_close(uid);
    }
    ImGui::SameLine();
    const bool can_open = !info->protected_by_train && !info->closing_pending;
    ImGui::BeginDisabled(!can_open);
    if (ImGui::Button(ui::tr("Open"))) {
        if (send_command) send_command(uid, net::CrossingCommandKind::manual_open);
        else crossings_sim_->manual_open(uid);
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button(ui::tr("Emergency open"))) {
        if (send_command) send_command(uid, net::CrossingCommandKind::emergency_open);
        else crossings_sim_->emergency_open(uid);
    }
    if (info->emergency_open) {
        ImGui::SameLine();
        if (ImGui::Button(ui::tr("Reset emergency"))) {
            if (send_command) send_command(uid, net::CrossingCommandKind::reset_emergency);
            else crossings_sim_->reset_emergency_mode(uid);
        }
    }
    if (ImGui::Button(ui::tr("Enable ZG"))) {
        if (send_command) send_command(uid, net::CrossingCommandKind::zg_enable);
        else crossings_sim_->set_zg_enabled(uid, true);
    }
    ImGui::SameLine();
    if (ImGui::Button(ui::tr("Disable ZG"))) {
        if (send_command) send_command(uid, net::CrossingCommandKind::zg_disable);
        else crossings_sim_->set_zg_enabled(uid, false);
    }
    ImGui::SameLine();
    if (ImGui::Button(ui::tr("Protect signals"))) {
        if (send_command) send_command(uid, net::CrossingCommandKind::protect_signals);
        else crossings_sim_->block_protecting_signals(uid);
    }

    // Close the crossing window before returning to the Viewer window.
    // Without this End(), the caller's PopTextWrapPos() operates on this
    // window's empty wrap stack and the Viewer window remains unclosed.
    ImGui::End();
#else
    (void)open;
    (void)send_command;
#endif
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
    bool has_semantic_nodes = false;
    const auto starts_with_ci = [](const std::string& value, const std::string_view prefix) {
        if (value.size() < prefix.size()) return false;
        for (std::size_t i = 0; i < prefix.size(); ++i) {
            if (std::tolower(static_cast<unsigned char>(value[i])) != prefix[i]) return false;
        }
        return true;
    };
    for (std::size_t m = 0; m < rig->nodes.size(); ++m) {
        const auto& name = rig->nodes[m].name;
        const bool gate = starts_with_ci(name, "gate");
        const bool light = !gate && starts_with_ci(name, "signal");
        if (!gate && !light) continue;
        has_semantic_nodes = true;
        const float last = last_frame(*rig, static_cast<std::int32_t>(m));
        if (last <= 0.0f) continue;
        nodes.push_back({.matrix = static_cast<std::int32_t>(m),
                         .frame = (gate ? found->second.gates : found->second.lights) * last});
    }

    // The 0.71 fallback: only when there are no gate*/signal* semantic nodes,
    // treat the animated nodes as the barrier assembly (never as warning lamps).
    if (!has_semantic_nodes && !rig->animations.empty()) {
        for (const auto& node : rig->animations.front().nodes) {
            if (node.matrix_index < 0 || (node.positions.empty() && node.rotations.empty())) continue;
            const float last = last_frame(*rig, node.matrix_index);
            if (last <= 0.0f) continue;
            nodes.push_back({.matrix = node.matrix_index, .frame = found->second.gates * last});
        }
    }
    return nodes;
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

std::uint8_t CrossingView::road_state(const std::uint32_t road_item) const {
    return crossings_sim_ ? static_cast<std::uint8_t>(crossings_sim_->state(road_item)) : 0;
}

float CrossingView::crossing_half_width(const std::uint32_t road_item) const {
    return crossings_sim_ ? static_cast<float>(crossings_sim_->half_width(road_item)) : 7.5f;
}

std::size_t CrossingView::closed() const noexcept {
    return crossings_sim_ ? crossings_sim_->closed_count() : 0;
}

} // namespace openrts::viewer
