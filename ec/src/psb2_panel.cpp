#include <openrts/ec/psb2_panel.hpp>
#include <openrts/ec/interlocking.hpp>

#include <algorithm>
#include <cmath>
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

// Track rails are a neutral schematic background. Operational states are
// shown by discrete repeaters placed on the track, never by recolouring it.
ImU32 track_color(TrackState) {
    return IM_COL32(155, 160, 162, 255);
}

bool contains_id(const std::vector<std::string>& ids, std::string_view id) {
    return std::find(ids.begin(), ids.end(), id) != ids.end();
}

bool route_lamp_ready(const RouteCandidate& route, const RouteEvaluation& e) {
    // This is the field-control repeater, not the permission to issue a new
    // route request. A route's own lock must not extinguish its repeater:
    // once locked, the actual turnout/track/block controls remain decisive.
    const bool field_controls = e.interlocking_known && e.interlocking_healthy &&
        e.turnouts_correct && e.track_circuits_free &&
        e.ab_permission_ok && e.external_permission_ok;
    return field_controls && (route.locked || (e.conflicts_clear && e.ec_dependencies_ok));
}

void draw_track_lamp(ImDrawList* draw, ImVec2 center, bool lit, ImU32 color, float radius = 5.0f) {
    draw->AddCircleFilled(center, radius, lit ? color : IM_COL32(42, 44, 45, 255));
    draw->AddCircle(center, radius, IM_COL32(22, 23, 24, 255), 16, 1.0f);
}

const TurnoutView* find_turnout(const StationSnapshot& snapshot, std::string_view id) {
    const auto it = std::find_if(snapshot.turnouts.begin(), snapshot.turnouts.end(),
        [&](const auto& value) { return value.id == id; });
    return it == snapshot.turnouts.end() ? nullptr : &*it;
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

void draw_station_diagram(const StationSnapshot& snapshot, PanelState& panel,
                          const RouteCandidate* route, const RouteEvaluation& evaluation) {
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
        // Put every repeater on the longest actual rail segment. A bounding-box
        // centre can fall in empty space on a curved/branched multi-piece circuit.
        ImVec2 mid((a.x + b.x) * 0.5f, a.y);
        ImVec2 axis(1.0f, 0.0f);
        if (!track.geometry.empty()) {
            const DiagramSegment* longest = &track.geometry.front();
            float longest_sq = -1.0f;
            for (const auto& segment : track.geometry) {
                const float dx = segment.bx - segment.ax;
                const float dy = segment.by - segment.ay;
                const float length_sq = dx * dx + dy * dy;
                if (length_sq > longest_sq) {
                    longest_sq = length_sq;
                    longest = &segment;
                }
            }
            mid = ImVec2(origin.x + (longest->ax + longest->bx) * 0.5f,
                         origin.y + (longest->ay + longest->by) * 0.5f);
            const float length = std::sqrt(std::max(longest_sq, 1.0f));
            axis = ImVec2((longest->bx - longest->ax) / length,
                          (longest->by - longest->ay) / length);
        }
        // Three repeaters are centred on the same rail segment:
        // yellow (route from the left), white (occupancy), yellow (route
        // from the right). Route repeaters are derived from ALL live routes,
        // not merely the route selected in the operator's combo box.
        const bool known = track.state == TrackState::free || track.state == TrackState::occupied;
        const bool occupied = known && track.state == TrackState::occupied;
        const auto along = [&](float distance) {
            return ImVec2(mid.x + axis.x * distance, mid.y + axis.y * distance);
        };
        bool route_from_left = false;
        bool route_from_right = false;
        if (snapshot.interlocking_state_known && snapshot.interlocking_healthy && !snapshot.panel_fault) {
            for (const auto& active_route : snapshot.routes) {
                if (!active_route.locked || !contains_id(active_route.track_circuits, track.id)) continue;
                // A route repeater indicates the established route, not
                // whether its entry signal has already been cleared. Keep it
                // steady while the route is locked and every turnout is
                // physically proved in the required position.
                const auto signal = std::find_if(snapshot.signals.begin(), snapshot.signals.end(),
                    [&](const SignalView& value) { return value.id == active_route.start_signal; });
                if (signal == snapshot.signals.end()) continue;
                bool switches_correct = true;
                for (const auto& requirement : active_route.turnouts) {
                    const auto* turnout = find_turnout(snapshot, requirement.turnout_id);
                    if (!turnout || turnout->actual != requirement.required) {
                        switches_correct = false;
                        break;
                    }
                }
                if (!switches_correct) continue;
                const float projection = (signal->x - mid.x) * axis.x + (signal->y - mid.y) * axis.y;
                if (projection < -1.0f) route_from_left = true;
                else if (projection > 1.0f) route_from_right = true;
            }
        }
        constexpr float lamp_radius = 4.0f;
        draw_track_lamp(draw, along(-9.0f), route_from_left,
                        IM_COL32(247, 195, 38, 255), lamp_radius);
        draw_track_lamp(draw, along(0.0f), occupied,
                        IM_COL32(238, 239, 232, 255), lamp_radius);
        draw_track_lamp(draw, along(9.0f), route_from_right,
                        IM_COL32(247, 195, 38, 255), lamp_radius);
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


void draw_relay_half(const char* id, const char* title, bool fault,
                     bool artificial_release_allowed, bool right_side) {
    ImGui::PushID(id);
    ImGui::BeginChild(id, ImVec2(0.0f, 252.0f), true);
    ImGui::Text("%s", title);
    ImGui::Separator();

    const auto lamp = [](const char* label, bool on, ImU32 color) {
        ImGui::TextUnformatted(label);
        ImGui::SameLine();
        const ImVec2 p = ImGui::GetCursorScreenPos();
        ImGui::InvisibleButton(label, ImVec2(13.0f, 13.0f));
        const ImVec2 c(p.x + 6.5f, p.y + 6.5f);
        auto* d = ImGui::GetWindowDrawList();
        d->AddCircleFilled(c, 5.5f, on ? color : IM_COL32(40, 42, 43, 255));
        d->AddCircle(c, 5.5f, IM_COL32(18, 19, 20, 255));
    };
    const auto disabled_button = [](const char* label) {
        ImGui::BeginDisabled();
        ImGui::Button(label, ImVec2(-1.0f, 27.0f));
        ImGui::EndDisabled();
    };

    ImGui::Columns(2, nullptr, false);
    lamp("Несправність", fault, IM_COL32(220, 48, 42, 255));
    lamp("Штучне прибуття", false, IM_COL32(235, 235, 225, 255));
    ImGui::NextColumn();
    lamp("СУМО · стан не підключений", false, IM_COL32(235, 235, 225, 255));
    ImGui::Columns(1);
    ImGui::Separator();

    ImGui::TextDisabled("%s", right_side ? "Ч / парний напрямок" : "Н / непарний напрямок");
    ImGui::Columns(2, nullptr, false);
    disabled_button(right_side ? "Пригласительный Ч" : "Пригласительный Н");
    disabled_button("Дача прибытия");
    ImGui::NextColumn();
    disabled_button("Дача согласия");
    disabled_button("Отмена согласия");
    ImGui::Columns(1);
    disabled_button("Выключение изолированного участка");
    ImGui::TextDisabled("Кнопки блокування стануть активними після підключення серверної моделі РПБ/ПСРБ-2.");
    if (artificial_release_allowed)
        ImGui::TextDisabled("Штучне розмикання ЕЦ дозволене окремо; це не є штучним прибуттям РПБ.");
    ImGui::EndChild();
    ImGui::PopID();
}

void draw_relay_faceplate(const StationSnapshot& snapshot) {
    ImGui::TextUnformatted("Пульт-статив ПСРБ-2 · дві сторони");
    ImGui::Columns(2, "##psrb2_halves", true);
    draw_relay_half("##psrb2_left", "СТОРОНА А", snapshot.panel_fault,
                    snapshot.artificial_release_allowed, false);
    ImGui::NextColumn();
    draw_relay_half("##psrb2_right", "СТОРОНА Б", snapshot.panel_fault,
                    snapshot.artificial_release_allowed, true);
    ImGui::Columns(1);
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
    const RouteCandidate* diagram_route = selected_route(panel, snapshot);
    const RouteEvaluation diagram_evaluation = diagram_route
        ? evaluate_route(*diagram_route, snapshot) : RouteEvaluation{};
    draw_station_diagram(snapshot, panel, diagram_route, diagram_evaluation);
    ImGui::Separator();
    draw_relay_faceplate(snapshot);
    ImGui::Separator();
    ImGui::TextUnformatted("НАБ · керування перегоном");
    if (snapshot.nab_endpoints.empty()) {
        ImGui::TextDisabled("На цій станції немає прив'язаних перегонів НАБ.");
    } else {
        for (const auto& endpoint : snapshot.nab_endpoints) {
            ImGui::PushID(static_cast<int>(endpoint.stretch * 257u + endpoint.track * 17u + endpoint.station));
            ImGui::SeparatorText((endpoint.stretch_name + " · " + endpoint.track_name).c_str());
            draw_lamp("Згода НАБ", endpoint.consent, IM_COL32(235, 235, 225, 255));
            ImGui::SameLine();
            draw_lamp("Виклик", endpoint.call, IM_COL32(245, 194, 35, 255));
            ImGui::SameLine();
            draw_lamp("Відправлення", endpoint.departed, IM_COL32(220, 48, 42, 255));
            ImGui::SameLine();
            ImGui::TextDisabled("ВК: %u", endpoint.auxiliary_count);
            const std::string binding = std::to_string(endpoint.stretch) + ":" +
                std::to_string(endpoint.track) + ":" + std::to_string(endpoint.station);
            const auto send_nab = [&](const char* label, std::uint8_t action, bool enabled) {
                ImGui::BeginDisabled(!enabled);
                if (ImGui::SmallButton(label)) {
                    PanelCommand command;
                    command.kind = PanelCommandKind::nab_control;
                    command.object_id = binding;
                    command.nab_action = action;
                    panel.commands.push_back(std::move(command));
                }
                ImGui::EndDisabled();
            };
            send_nab("Дати згоду", 0, endpoint.controllable && !endpoint.consent);
            ImGui::SameLine();
            send_nab("Скасувати згоду", 1, endpoint.consent);
            ImGui::SameLine();
            send_nab("КВ", 2, endpoint.controllable && !endpoint.call);
            ImGui::SameLine();
            send_nab("КО", 3, endpoint.call);
            ImGui::SameLine();
            send_nab("ВК", 4, true);
            ImGui::PopID();
        }
    }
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
    const bool ready = route && route_lamp_ready(*route, evaluation);
    ImGui::TextDisabled("Жовтий повторювач готовності та білі повторювачі зайнятості розміщені безпосередньо на колійних смугах.");
    if (route && !ready && !evaluation.reasons.empty())
        ImGui::TextDisabled("%s", evaluation.reasons.front().c_str());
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
    ImGui::TextUnformatted("Стрілки · контроль і керування на панелі");
    ImGui::BeginChild("##psb2_turnout_board", ImVec2(0.0f, 190.0f), true,
                      ImGuiWindowFlags_HorizontalScrollbar);
    const float cell_width = 220.0f;
    int turnout_index = 0;
    for (const auto& turnout : snapshot.turnouts) {
        if (turnout_index && turnout_index % 3 != 0) ImGui::SameLine();
        ImGui::BeginGroup();
        ImGui::PushID(turnout.id.c_str());
        ImGui::Text("%s", turnout.label.empty() ? turnout.id.c_str() : turnout.label.c_str());
        const ImVec2 p = ImGui::GetCursorScreenPos();
        const float y = p.y + 26.0f;
        const ImVec2 root(p.x + 72.0f, y);
        const ImVec2 stem(p.x + 22.0f, y);
        const ImVec2 plus(p.x + 125.0f, y - 17.0f);
        const ImVec2 minus(p.x + 125.0f, y + 17.0f);
        auto* d = ImGui::GetWindowDrawList();
        const ImU32 rail = IM_COL32(165, 171, 173, 255);
        d->AddLine(stem, root, rail, 3.0f);
        d->AddLine(root, plus, rail, 3.0f);
        d->AddLine(root, minus, rail, 3.0f);
        draw_track_lamp(d, ImVec2(plus.x, plus.y - 7.0f),
                        turnout.actual == TurnoutPosition::plus, IM_COL32(247, 195, 38, 255), 5.0f);
        draw_track_lamp(d, ImVec2(minus.x, minus.y + 7.0f),
                        turnout.actual == TurnoutPosition::minus, IM_COL32(247, 195, 38, 255), 5.0f);
        d->AddText(ImVec2(plus.x - 3.0f, plus.y - 22.0f), IM_COL32(230, 230, 225, 255), "+");
        d->AddText(ImVec2(minus.x - 3.0f, minus.y + 11.0f), IM_COL32(230, 230, 225, 255), "−");
        if (turnout.actual == TurnoutPosition::fault || turnout.actual == TurnoutPosition::unknown ||
            turnout.actual == TurnoutPosition::moving) {
            const ImU32 status = turnout.actual == TurnoutPosition::fault
                ? IM_COL32(220, 55, 45, 255) : IM_COL32(125, 130, 132, 255);
            d->AddCircleFilled(ImVec2(root.x, root.y - 26.0f), 4.0f, status);
            d->AddCircle(ImVec2(root.x, root.y - 26.0f), 4.0f, IM_COL32(22, 23, 24, 255));
        }
        ImGui::Dummy(ImVec2(cell_width - 12.0f, 48.0f));
        const bool controllable = turnout.controllable && turnout.actual != TurnoutPosition::unknown &&
                                  turnout.actual != TurnoutPosition::moving && turnout.actual != TurnoutPosition::fault;
        ImGui::BeginDisabled(!controllable);
        if (ImGui::SmallButton("Перевести +"))
            panel.commands.push_back({PanelCommandKind::throw_turnout_plus, turnout.id});
        ImGui::SameLine();
        if (ImGui::SmallButton("Перевести −"))
            panel.commands.push_back({PanelCommandKind::throw_turnout_minus, turnout.id});
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::TextDisabled("%s", turnout_name(turnout.actual));
        ImGui::PopID();
        ImGui::EndGroup();
        ++turnout_index;
    }
    ImGui::EndChild();
    ImGui::Separator();
    ImGui::TextDisabled("Білі повторювачі на коліях показують зайнятість контрольованих секцій; жовтий — готовність вибраного маршруту.");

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
