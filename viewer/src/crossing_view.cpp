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
                    if (object.kind != formats::WorldObjectKind::level_crossing) continue;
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
                                                   state.close_remaining, state.directions);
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
    ImGui::TextDisabled("%s", ui::tr(send_command ? "Server-authoritative crossing control" : "Local crossing control"));
    ImGui::Separator();

    ImGui::Text("%s", ui::tr("Select a crossing to inspect"));
    for (const auto& [key, crossing] : crossings_) {
        (void)key;
        const auto uid = crossing.object.uid;
        char label[64];
        std::snprintf(label, sizeof label, "%s #%u", ui::tr("Crossing"), uid);
        if (ImGui::Selectable(label, selected_crossing_uid_ == uid)) selected_crossing_uid_ = uid;
        if (selected_crossing_uid_ == 0) selected_crossing_uid_ = uid;
    }
    const auto selected = std::find_if(crossings_.begin(), crossings_.end(), [&](const auto& entry) {
        return entry.second.object.uid == selected_crossing_uid_;
    });
    if (selected != crossings_.end()) {
        const auto& object = selected->second.object;
        ImGui::Separator();
        ImGui::Text("%s #%u", ui::tr("Crossing scheme"), selected_crossing_uid_);
        ImGui::Text("%s: %u", ui::tr("Track count"), object.crossing_tracks);
        ImGui::Text("%s: %zu", ui::tr("Rail track items"), object.rail_items.size());
        ImGui::Text("%s: %zu", ui::tr("Road track items"), object.road_items.size());
        ImGui::Text("%s: %.1f m", ui::tr("Closing distance"), static_cast<double>(object.crossing_parameters[1]));
        ImGui::Text("%s: %.1f s", ui::tr("Closing time"), static_cast<double>(object.crossing_parameters[0]));
        ImGui::Text("%s: %.1f s", ui::tr("Warning time"), static_cast<double>(object.crossing_timing[0]));
        ImGui::Text("%s: %.1f s", ui::tr("Barrier travel time"), static_cast<double>(object.crossing_timing[2]));
        // Compact plan-view schematic: each horizontal line is a rail track;
        // the vertical line is the road crossing.
        const ImVec2 origin = ImGui::GetCursorScreenPos();
        const float width = 300.0f;
        const float height = 96.0f;
        ImDrawList* scheme = ImGui::GetWindowDrawList();
        const auto tracks = (std::max)(object.crossing_tracks, 1u);
        for (std::uint32_t i = 0; i < tracks; ++i) {
            const float y = origin.y + 18.0f + static_cast<float>(i) * 18.0f;
            scheme->AddLine(ImVec2(origin.x + 8.0f, y), ImVec2(origin.x + width - 8.0f, y),
                            IM_COL32(180, 190, 200, 255), 2.0f);
        }
        scheme->AddLine(ImVec2(origin.x + width * 0.5f, origin.y + 4.0f),
                        ImVec2(origin.x + width * 0.5f, origin.y + height - 4.0f),
                        IM_COL32(210, 170, 90, 255), 3.0f);
        scheme->AddText(ImVec2(origin.x + width * 0.5f + 7.0f, origin.y + height - 20.0f),
                        IM_COL32(220, 190, 130, 255), ui::tr("Road"));
        ImGui::Dummy(ImVec2(width, height));
        ImGui::Separator();
    }

    for (const auto& [key, crossing] : crossings_) {
        (void)key;
        const auto uid = crossing.object.uid;
        if (selected_crossing_uid_ != 0 && uid != selected_crossing_uid_) continue;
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

        const bool warning = info->warned || info->closed || crossing.gates > 0.001f;
        ImGui::Text("%s:", ui::tr("Crossing lights"));
        ImGui::SameLine();
        const ImVec2 lamp = ImGui::GetCursorScreenPos();
        ImDrawList* draw = ImGui::GetWindowDrawList();
        const bool first_red = warning && crossing.lights >= 0.5f;
        const bool second_red = warning && crossing.lights < 0.5f;
        draw->AddCircleFilled(ImVec2(lamp.x + 7.0f, lamp.y + 8.0f), 5.5f,
                              first_red ? IM_COL32(255, 35, 35, 255) : IM_COL32(65, 20, 20, 255));
        draw->AddCircleFilled(ImVec2(lamp.x + 23.0f, lamp.y + 8.0f), 5.5f,
                              second_red ? IM_COL32(255, 35, 35, 255) : IM_COL32(65, 20, 20, 255));
        ImGui::Dummy(ImVec2(34.0f, 16.0f));
        ImGui::SameLine();
        ImGui::TextDisabled("%s", warning ? ui::tr("Warning lamps active") : ui::tr("Lamps off"));

        ImGui::TextDisabled("%s: %s", ui::tr("Train on crossing"), info->occupied ? ui::tr("Yes") : ui::tr("No"));
        ImGui::TextDisabled("%s: %s", ui::tr("Train approaching"), info->train_approaching ? ui::tr("Yes") : ui::tr("No"));
        ImGui::TextDisabled("%s: %s", ui::tr("Train in signal section"), info->train_in_signal_zone ? ui::tr("Yes") : ui::tr("No"));
        ImGui::TextDisabled("%s: %s", ui::tr("Route reserved"), info->route_reserved ? ui::tr("Yes") : ui::tr("No"));
        ImGui::TextDisabled("%s: %s", ui::tr("Approach even (Ч)"), info->approach_even ? ui::tr("Active") : ui::tr("Inactive"));
        ImGui::TextDisabled("%s: %s", ui::tr("Approach odd (Н)"), info->approach_odd ? ui::tr("Active") : ui::tr("Inactive"));
        ImGui::TextDisabled("%s: %.0f%%", ui::tr("Barrier position"), crossing.gates * 100.0f);

        if (info->protecting_signal_items.empty()) {
            ImGui::TextDisabled("%s", ui::tr("No protecting train signals linked"));
        } else {
            ImGui::Text("%s (%zu):", ui::tr("Nearby protecting signals"), info->protecting_signal_items.size());
            for (const auto item : info->protecting_signal_items) {
                const auto designation = signal_designations_.find(item);
                if (designation == signal_designations_.end() || designation->second.empty())
                    ImGui::BulletText("#%u — %s", item, ui::tr("designation unknown"));
                else
                    ImGui::BulletText("%s  (#%u)", designation->second.c_str(), item);
            }
        }

        bool automatic = !info->manual;
        if (ImGui::Checkbox(ui::tr("Automatic control"), &automatic)) {
            if (send_command) send_command(uid, automatic ? net::CrossingCommandKind::automatic : net::CrossingCommandKind::manual_enable);
            else crossings_sim_->set_manual_mode(uid, !automatic);
        }
        ImGui::SameLine();
        ImGui::TextDisabled("%s", info->zg_enabled ? ui::tr("ZG: ON") : ui::tr("ZG: OFF"));
        if (ImGui::Button(ui::tr("Enable ZG"))) {
            if (send_command) send_command(uid, net::CrossingCommandKind::zg_enable);
            else crossings_sim_->set_zg_enabled(uid, true);
        }
        ImGui::SameLine();
        if (ImGui::Button(ui::tr("Disable ZG"))) {
            if (send_command) send_command(uid, net::CrossingCommandKind::zg_disable);
            else crossings_sim_->set_zg_enabled(uid, false);
        }

        const bool can_close = !info->occupied && !info->closing_pending;
        const bool can_open = !info->protected_by_train && !info->closing_pending;
        if (!can_close) ImGui::BeginDisabled();
        if (ImGui::Button(ui::tr("Close crossing"))) {
            if (send_command) send_command(uid, net::CrossingCommandKind::manual_close);
            else crossings_sim_->manual_close(uid);
        }
        if (!can_close) ImGui::EndDisabled();
        ImGui::SameLine();
        if (!can_open) ImGui::BeginDisabled();
        if (ImGui::Button(ui::tr("Open crossing"))) {
            if (send_command) send_command(uid, net::CrossingCommandKind::manual_open);
            else crossings_sim_->manual_open(uid);
        }
        if (!can_open) ImGui::EndDisabled();

        if (ImGui::Button(ui::tr("Emergency road release"))) {
            if (send_command) send_command(uid, net::CrossingCommandKind::emergency_open);
            else crossings_sim_->emergency_open(uid);
        }
        if (info->emergency_open) {
            ImGui::SameLine();
            if (ImGui::Button(ui::tr("Reset emergency mode"))) {
                if (send_command) send_command(uid, net::CrossingCommandKind::reset_emergency);
                else crossings_sim_->reset_emergency_mode(uid);
            }
        }
        if (ImGui::Button(ui::tr("Protect train signals"))) {
            if (send_command) send_command(uid, net::CrossingCommandKind::protect_signals);
            else crossings_sim_->block_protecting_signals(uid);
        }
        ImGui::Separator();
        ImGui::PopID();
    }
    ImGui::End();
#else
    (void)open;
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
