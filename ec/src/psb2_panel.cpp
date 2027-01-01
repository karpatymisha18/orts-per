#include <openrts/ec/psb2_panel.hpp>
#include <openrts/ec/interlocking.hpp>

#include <algorithm>
#include <string>
#include <string_view>

#include <imgui.h>

namespace openrts::ec {
namespace {

const char* turnout_name(TurnoutPosition position) {
    switch (position) {
    case TurnoutPosition::plus: return "+";
    case TurnoutPosition::minus: return "−";
    case TurnoutPosition::moving: return "переводиться";
    case TurnoutPosition::fault: return "несправність";
    case TurnoutPosition::unknown: return "немає контролю";
    }
    return "немає контролю";
}

ImU32 lamp_color(SignalAspect aspect) {
    switch (aspect) {
    case SignalAspect::red: return IM_COL32(220, 48, 42, 255);
    case SignalAspect::yellow: return IM_COL32(245, 190, 32, 255);
    case SignalAspect::green: return IM_COL32(48, 190, 82, 255);
    case SignalAspect::white: return IM_COL32(230, 232, 225, 255);
    case SignalAspect::dark:
    case SignalAspect::unknown: return IM_COL32(48, 50, 52, 255);
    }
    return IM_COL32(48, 50, 52, 255);
}

ImU32 track_color(TrackState state) {
    switch (state) {
    case TrackState::free: return IM_COL32(170, 178, 180, 255);
    case TrackState::occupied: return IM_COL32(220, 58, 48, 255);
    case TrackState::fault:
    case TrackState::unknown: return IM_COL32(105, 105, 105, 255);
    }
    return IM_COL32(105, 105, 105, 255);
}

const TurnoutView* find_turnout(const StationSnapshot& snapshot, std::string_view id) {
    const auto it = std::find_if(snapshot.turnouts.begin(), snapshot.turnouts.end(),
        [&](const auto& value) { return value.id == id; });
    return it == snapshot.turnouts.end() ? nullptr : &*it;
}

const TrackCircuitView* find_track(const StationSnapshot& snapshot, std::string_view id) {
    const auto it = std::find_if(snapshot.tracks.begin(), snapshot.tracks.end(),
        [&](const auto& value) { return value.id == id; });
    return it == snapshot.tracks.end() ? nullptr : &*it;
}

const RouteCandidate* selected_route(const PanelState& panel, const StationSnapshot& snapshot) {
    const auto it = std::find_if(snapshot.routes.begin(), snapshot.routes.end(), [&](const auto& route) {
        return route.id == panel.selected_route_id ||
            (route.start_signal == panel.start_signal && route.end_signal == panel.end_signal &&
             route.kind == panel.route_kind);
    });
    return it == snapshot.routes.end() ? nullptr : &*it;
}


void draw_lamp(const char* label, bool lit, ImU32 color) {
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(label);
    ImGui::SameLine(0.0f, 10.0f);
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float d = 13.0f;
    ImGui::InvisibleButton(label, ImVec2(d + 4.0f, d + 4.0f));
    const ImVec2 center(p.x + d * 0.5f + 2.0f, p.y + d * 0.5f + 2.0f);
    ImDrawList* draw = ImGui::GetWindowDrawList();
    draw->AddCircleFilled(center, d * 0.5f, lit ? color : IM_COL32(43, 44, 45, 255));
    draw->AddCircle(center, d * 0.5f, IM_COL32(20, 21, 22, 255), 16, 1.0f);
}

void draw_station_diagram(const StationSnapshot& snapshot, PanelState& panel) {
    const float width = std::max({520.0f, ImGui::GetContentRegionAvail().x, snapshot.diagram_width});
    const float height = std::max(190.0f, snapshot.diagram_height);
    ImGui::BeginChild("##psb2_station_diagram", ImVec2(0.0f, height), true,
                      ImGuiWindowFlags_HorizontalScrollbar);
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton("##psb2_canvas", ImVec2(width, height - 8.0f));
    ImDrawList* draw = ImGui::GetWindowDrawList();

    for (const auto& track : snapshot.tracks) {
        if (!track.draw) continue;
        const ImVec2 a(origin.x + track.x1, origin.y + track.y);
        const ImVec2 b(origin.x + track.x2, origin.y + track.y);
        if (track.geometry.empty()) {
            draw->AddLine(a, b, track_color(track.state), 3.0f);
        } else {
            for (const auto& segment : track.geometry)
                draw->AddLine(ImVec2(origin.x + segment.ax, origin.y + segment.ay),
                              ImVec2(origin.x + segment.bx, origin.y + segment.by),
                              track_color(track.state), 3.0f);
        }
        draw->AddText(ImVec2(a.x, a.y - 19.0f), IM_COL32(220, 220, 215, 255),
                      track.label.empty() ? track.id.c_str() : track.label.c_str());
        const ImVec2 lamp = track.geometry.empty()
            ? ImVec2((a.x + b.x) * 0.5f, a.y + 12.0f)
            : ImVec2(origin.x + (track.geometry.front().ax + track.geometry.front().bx) * 0.5f,
                     origin.y + (track.geometry.front().ay + track.geometry.front().by) * 0.5f + 12.0f);
        const ImU32 color = track.state == TrackState::free ? IM_COL32(235, 235, 230, 255)
            : track.state == TrackState::occupied ? IM_COL32(225, 55, 45, 255)
            : IM_COL32(48, 50, 52, 255);
        draw->AddCircleFilled(lamp, 5.5f, color);
        draw->AddCircle(lamp, 5.5f, IM_COL32(25, 25, 25, 255));
    }

    for (const auto& turnout : snapshot.turnouts) {
        const ImVec2 root(origin.x + turnout.x, origin.y + turnout.y);
        const ImVec2 stem = turnout.has_geometry
            ? ImVec2(origin.x + turnout.stem.ax, origin.y + turnout.stem.ay)
            : ImVec2(root.x - 22.0f, root.y);
        const ImVec2 plus = turnout.has_geometry
            ? ImVec2(origin.x + turnout.plus.bx, origin.y + turnout.plus.by)
            : ImVec2(root.x + 24.0f, root.y - 17.0f);
        const ImVec2 minus = turnout.has_geometry
            ? ImVec2(origin.x + turnout.minus.bx, origin.y + turnout.minus.by)
            : ImVec2(root.x + 24.0f, root.y + 17.0f);
        const ImU32 color = turnout.actual == TurnoutPosition::plus ? IM_COL32(240, 210, 70, 255)
            : turnout.actual == TurnoutPosition::minus ? IM_COL32(160, 205, 225, 255)
            : turnout.actual == TurnoutPosition::fault ? IM_COL32(220, 55, 45, 255)
            : IM_COL32(120, 125, 128, 255);
        draw->AddLine(stem, root, IM_COL32(175, 182, 184, 255), 3.0f);
        draw->AddLine(root, turnout.actual == TurnoutPosition::minus ? minus : plus, color, 3.0f);
        draw->AddText(ImVec2(root.x - 9.0f, root.y + 22.0f), IM_COL32(230, 230, 225, 255),
                      turnout.label.empty() ? turnout.id.c_str() : turnout.label.c_str());
    }

    // The signal heads are also the PSB-2 route buttons: select the start
    // and then the destination directly on the station plan.
    for (const auto& signal : snapshot.signals) {
        const ImVec2 center(origin.x + signal.x, origin.y + signal.y);
        const bool selected = signal.id == panel.start_signal || signal.id == panel.end_signal;
        if (selected) draw->AddCircle(center, 11.0f, IM_COL32(245, 194, 35, 255), 20, 2.0f);
        draw->AddCircleFilled(center, 7.0f, lamp_color(signal.aspect));
        draw->AddCircle(center, 7.0f, IM_COL32(20, 20, 20, 255));
        draw->AddText(ImVec2(center.x - 14.0f, center.y - 23.0f), IM_COL32(230, 230, 225, 255),
                      signal.label.empty() ? signal.id.c_str() : signal.label.c_str());
        if (signal.selectable_as_start || signal.selectable_as_end) {
            ImGui::SetCursorScreenPos(ImVec2(center.x - 11.0f, center.y - 11.0f));
            ImGui::PushID(signal.id.c_str());
            ImGui::InvisibleButton("##psb2_signal_button", ImVec2(22.0f, 22.0f));
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", signal.label.empty() ? signal.id.c_str() : signal.label.c_str());
            if (ImGui::IsItemClicked()) {
                if (signal.selectable_as_start && (panel.start_signal.empty() || !panel.end_signal.empty())) {
                    panel.start_signal = signal.id;
                    panel.end_signal.clear();
                } else if (signal.selectable_as_end && !panel.start_signal.empty()) {
                    panel.end_signal = signal.id;
                } else if (signal.selectable_as_start) {
                    panel.start_signal = signal.id;
                    panel.end_signal.clear();
                }
                panel.selected_route_id.clear();
            }
            ImGui::PopID();
        }
    }

    ImGui::EndChild();
    ImGui::TextDisabled("Натисніть вихідний сигнал, потім сигнал/кінець маршруту на схемі.");
}

} // namespace

void draw_psb2_panel(PanelState& panel, const StationSnapshot& snapshot, bool* open, const std::vector<std::string>* station_names, int* selected_station) {
    panel.commands.clear();
    ImGui::SetNextWindowSize(ImVec2(1120.0f, 760.0f), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin("Пульт ЕЦ · ПСБ-2", open)) {
        ImGui::End();
        return;
    }

    ImGui::Text("СТАНЦІЙНА ЕЛЕКТРИЧНА ЦЕНТРАЛІЗАЦІЯ");
    if (station_names && selected_station && !station_names->empty()) {
        *selected_station = std::clamp(*selected_station, 0, static_cast<int>(station_names->size()) - 1);
        std::vector<const char*> labels;
        labels.reserve(station_names->size());
        for (const auto& name : *station_names) labels.push_back(name.c_str());
        ImGui::SetNextItemWidth(420.0f);
        if (ImGui::Combo("Станція", selected_station, labels.data(), static_cast<int>(labels.size()))) panel = {};
    }
    ImGui::Separator();
    draw_station_diagram(snapshot, panel);
    ImGui::Separator();

    ImGui::TextUnformatted("Керування маршрутами");
    const char* kinds[] = {"ПРИЙМАННЯ", "ВІДПРАВЛЕННЯ", "МАНЕВРИ"};
    for (int i = 0; i < IM_ARRAYSIZE(kinds); ++i) {
        if (i) ImGui::SameLine(0.0f, 12.0f);
        const bool active = static_cast<int>(panel.route_kind) == i;
        if (active) ImGui::PushStyleColor(ImGuiCol_Button, IM_COL32(95, 105, 112, 255));
        if (ImGui::Button(kinds[i], ImVec2(150.0f, 30.0f))) {
            panel.route_kind = static_cast<RouteKind>(i);
            panel.selected_route_id.clear();
        }
        if (active) ImGui::PopStyleColor();
    }

    if (!snapshot.routes.empty()) {
        std::vector<const RouteCandidate*> available;
        for (const auto& candidate : snapshot.routes) {
            if (candidate.kind != panel.route_kind) continue;
            if (!panel.start_signal.empty() && candidate.start_signal != panel.start_signal) continue;
            if (!panel.end_signal.empty() && candidate.end_signal != panel.end_signal) continue;
            available.push_back(&candidate);
        }
        std::vector<const char*> labels;
        labels.reserve(available.size());
        int selected = 0;
        for (std::size_t i = 0; i < available.size(); ++i) {
            labels.push_back(available[i]->label.empty() ? available[i]->id.c_str() : available[i]->label.c_str());
            if (available[i]->id == panel.selected_route_id) selected = static_cast<int>(i);
        }
        if (available.empty()) {
            panel.selected_route_id.clear();
            ImGui::TextDisabled("Для вибраних кнопок сигналів немає маршруту цього типу.");
        } else {
            if (panel.selected_route_id.empty() || std::none_of(available.begin(), available.end(),
                [&](const auto* candidate) { return candidate->id == panel.selected_route_id; })) {
                panel.selected_route_id = available.front()->id;
                selected = 0;
            }
            if (ImGui::Combo("Варіант маршруту", &selected, labels.data(), static_cast<int>(labels.size()))) {
                const auto* candidate = available[static_cast<std::size_t>(selected)];
                panel.selected_route_id = candidate->id;
                panel.start_signal = candidate->start_signal;
                panel.end_signal = candidate->end_signal;
                panel.route_kind = candidate->kind;
            }
        }
    }

    ImGui::Text("Початок: %s", panel.start_signal.empty() ? "не вибрано" : panel.start_signal.c_str());
    ImGui::SameLine();
    ImGui::Text("Кінець: %s", panel.end_signal.empty() ? "не вибрано" : panel.end_signal.c_str());

    const RouteCandidate* route = selected_route(panel, snapshot);
    const auto evaluation = route ? evaluate_route(*route, snapshot) : RouteEvaluation{};
    const bool ready = route && evaluation.ready;
    draw_lamp("Маршрут готовий", ready, IM_COL32(245, 194, 35, 255));
    if (route && !ready && !evaluation.reasons.empty()) {
        ImGui::SameLine();
        ImGui::TextDisabled("%s", evaluation.reasons.front().c_str());
    }
    if (route && route->ab_permission != AbPermission::not_required)
        draw_lamp("Дозвіл АБ", route->ab_permission == AbPermission::permitted,
                  IM_COL32(55, 190, 90, 255));
    else
        draw_lamp("Залежність АБ", false, IM_COL32(55, 190, 90, 255));

    // Route setting is allowed once the path and its dependencies are safe.
    // The yellow "ready" repeater remains dark until the field confirms every
    // required turnout in its actual position.
    const bool request_permitted = route && snapshot.interlocking_state_known &&
        snapshot.interlocking_healthy && !snapshot.panel_fault && route->conflicts_clear &&
        route->ec_dependencies_ok && !route->locked &&
        (route->ab_permission == AbPermission::not_required || route->ab_permission == AbPermission::permitted);
    ImGui::BeginDisabled(!request_permitted);
    if (ImGui::Button("Задати маршрут"))
        panel.commands.push_back({PanelCommandKind::request_route, route ? route->id : std::string{},
                                  panel.start_signal, panel.end_signal, panel.route_kind});
    ImGui::EndDisabled();

    ImGui::SameLine();
    ImGui::BeginDisabled(!route || !route->locked);
    if (ImGui::Button("Скасувати маршрут") && route)
        panel.commands.push_back({PanelCommandKind::cancel_route, route->id});
    ImGui::EndDisabled();

    ImGui::Separator();
    ImGui::TextUnformatted("Стрілки · фактичне положення");
    for (const auto& turnout : snapshot.turnouts) {
        ImGui::PushID(turnout.id.c_str());
        ImGui::AlignTextToFramePadding();
        ImGui::Text("%s  %s", turnout.label.empty() ? turnout.id.c_str() : turnout.label.c_str(),
                    turnout_name(turnout.actual));
        ImGui::SameLine();
        const bool controllable = turnout.controllable && turnout.actual != TurnoutPosition::unknown &&
                                  turnout.actual != TurnoutPosition::moving && turnout.actual != TurnoutPosition::fault;
        ImGui::BeginDisabled(!controllable);
        if (ImGui::SmallButton("+"))
            panel.commands.push_back({PanelCommandKind::throw_turnout_plus, turnout.id});
        ImGui::SameLine();
        if (ImGui::SmallButton("−"))
            panel.commands.push_back({PanelCommandKind::throw_turnout_minus, turnout.id});
        ImGui::EndDisabled();
        ImGui::PopID();
    }

    ImGui::Separator();
    ImGui::TextUnformatted("Середні повторювачі зайнятості");
    if (route) {
        const std::size_t count = std::min<std::size_t>(2, route->occupancy_lamp_circuits.size());
        for (std::size_t i = 0; i < count; ++i) {
            const auto* track = find_track(snapshot, route->occupancy_lamp_circuits[i]);
            const bool occupied = track && track->state == TrackState::occupied;
            const bool known = track && (track->state == TrackState::free || occupied);
            const std::string label = "Колійне коло " + std::to_string(i + 1);
            draw_lamp(label.c_str(), occupied && known, IM_COL32(235, 235, 230, 255));
            if (!known) {
                ImGui::SameLine();
                ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.25f, 1.0f), "немає контролю");
            }
            if (i + 1 < count) ImGui::SameLine(0.0f, 28.0f);
        }
        if (count == 0)
            ImGui::TextDisabled("Для вибраного маршруту повторювачі не задані.");
    } else {
        ImGui::TextDisabled("Виберіть маршрут для індикації його колійних кіл.");
    }
    ImGui::Separator();
    draw_lamp("Несправність ЕЦ", snapshot.panel_fault, IM_COL32(220, 50, 45, 255));
    draw_lamp("Штучне розмикання дозволене", snapshot.artificial_release_allowed,
              IM_COL32(245, 194, 35, 255));
    ImGui::BeginDisabled(!snapshot.artificial_release_allowed || snapshot.locked_route_id.empty());
    if (ImGui::Button("Штучне розмикання"))
        panel.commands.push_back({PanelCommandKind::artificial_release, snapshot.locked_route_id});
    ImGui::EndDisabled();

    if (!snapshot.interlocking_state_known)
        ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.25f, 1.0f),
                           "Немає достовірного стану ЕЦ — маршрути заблоковані.");
    else if (!snapshot.interlocking_healthy)
        ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.25f, 1.0f),
                           "Несправність або втрата контролю — дозвіл не формується.");

    ImGui::End();
}

} // namespace openrts::ec
