#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define GLFW_INCLUDE_NONE
#include <windows.h>
#include <GL/gl.h>
#include <GLFW/glfw3.h>
#include <imgui.h>
#include <imgui_impl_glfw.h>
#include <imgui_impl_opengl3.h>

#include <openrts/ec/psb2_panel.hpp>
#include <openrts/net/connection.hpp>
#include <openrts/net/packages.hpp>
#include <openrts/net/wire.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace {

struct StationPointView {
    std::string name;
    std::uint32_t type{}, flags{}, node1{}, node2{};
    float offset1{}, offset2{};
    bool has1{}, has2{};
};
struct StationRouteView {
    std::uint32_t id{}, flags{};
    std::string name, start, end;
    bool laid_start{}, laid_end{};
};
struct StationTrackSample {
    float offset{}, x{}, y{}, z{};
    std::int32_t tile_x{}, tile_z{};
};
struct StationTrackItem {
    std::uint32_t id{}, signal_flags{};
    std::uint8_t kind{};
    std::string keyword, name, station;
    float offset{};
};
struct StationTrackNode {
    std::uint32_t id{}, selected{}, main_route{};
    std::uint8_t kind{};
    float length{};
    bool occupied{}, has_junction_state{};
    std::vector<std::pair<std::uint32_t, std::uint32_t>> pins;
    std::vector<StationTrackSample> samples;
    std::vector<StationTrackItem> items;
};

struct Psb2Client {
    openrts::net::RtsConnection connection;
    std::array<char, 128> address{};
    std::array<char, 64> nick{};
    std::array<char, 128> password{};
    std::array<char, 1024> command{};
    std::string status{"Не підключено"};
    std::string server_description;
    std::string last_reply;
    std::vector<std::string> log;
    std::vector<std::string> stations;
    std::vector<std::uint32_t> station_route_counts;
    int selected_station = -1;
    std::string detail_station;
    std::vector<StationPointView> station_points;
    std::vector<StationRouteView> station_routes;
    std::vector<StationTrackNode> station_track_nodes;
    std::string station_error;
    std::string requested_station;
    bool station_request_pending = false;
    bool connected = false;

    void select_station() {
        if (!connected || selected_station < 0 || selected_station >= static_cast<int>(stations.size())) return;
        const auto& name = stations[static_cast<std::size_t>(selected_station)];
        openrts::net::WireWriter writer;
        writer.text_u32(openrts::net::from_utf8(name));
        if (!connection.send(static_cast<std::uint16_t>(openrts::net::Package::ec_station_select), writer.data())) {
            station_error = "Не вдалося надіслати запит станції.";
            station_request_pending = false;
            return;
        }
        requested_station = name;
        station_request_pending = true;
        detail_station.clear();
        station_points.clear();
        station_routes.clear();
        station_track_nodes.clear();
        station_error = "Завантаження інфраструктури станції…";
        append("Запит інфраструктури станції: " + name);
    }

    Psb2Client() {
        std::snprintf(address.data(), address.size(), "%s", "127.0.0.1:800");
        std::snprintf(nick.data(), nick.size(), "%s", "ДСП");
    }

    void append(std::string text) {
        if (text.empty()) return;
        log.push_back(std::move(text));
        if (log.size() > 80) log.erase(log.begin(), log.begin() + 20);
    }

    void connect() {
        connection.close();
        connected = false;
        last_reply.clear();
        const auto result = connection.connect(address.data(), openrts::net::from_utf8(nick.data()),
                                                10000, true, openrts::net::from_utf8(password.data()));
        if (!result.ok()) {
            status = "Помилка підключення: " + result.error;
            append(status);
            return;
        }
        connected = true;
        detail_station.clear();
        station_points.clear();
        station_routes.clear();
        station_track_nodes.clear();
        station_request_pending = false;
        requested_station.clear();
        station_error.clear();
        status = "Підключено до " + std::string(address.data()) +
                 " · протокол " + std::to_string(result.protocol);
        server_description = openrts::net::to_utf8(result.reply->description);
        append(status);
        append("Сервер: " + server_description);
    }

    void disconnect() {
        connection.close();
        connected = false;
        status = "Відключено";
        append(status);
    }

    void send_command() {
        if (!connected || command[0] == '\0') return;
        openrts::net::WireWriter writer;
        writer.text_u32(openrts::net::from_utf8(command.data()));
        if (!connection.send(static_cast<std::uint16_t>(openrts::net::Package::console_command),
                             writer.data())) {
            status = "Зв'язок втрачено: команда не надіслана";
            connected = false;
            append(status);
            return;
        }
        append(std::string("> ") + command.data());
        command[0] = '\0';
    }

    void poll() {
        if (!connected) return;
        if (!connection.connected()) {
            connected = false;
            status = "Зв'язок із сервером втрачено";
            append(status);
            return;
        }
        for (const auto& packet : connection.receive()) {
            if (packet.id == static_cast<std::uint16_t>(openrts::net::Package::console_reply)) {
                openrts::net::WireReader reader(packet.body);
                const auto answer = openrts::net::to_utf8(reader.text_u32());
                if (reader.ok()) {
                    last_reply = answer;
                    append(answer);
                }
            } else if (packet.id == static_cast<std::uint16_t>(openrts::net::Package::ec_station_list)) {
                openrts::net::WireReader reader(packet.body);
                const auto count = reader.u32();
                if (count > 10000) continue;
                std::vector<std::string> names;
                std::vector<std::uint32_t> route_counts;
                for (std::uint32_t i = 0; i < count && reader.ok(); ++i) {
                    names.push_back(openrts::net::to_utf8(reader.text_u32()));
                    route_counts.push_back(reader.u32());
                }
                if (reader.ok() && reader.at_end()) {
                    stations = std::move(names);
                    station_route_counts = std::move(route_counts);
                    if (selected_station >= static_cast<int>(stations.size())) selected_station = -1;
                    if (selected_station < 0 && !stations.empty()) selected_station = 0;
                    // Re-request after reconnects and station-list refreshes,
                    // but never flood the server while one request is pending.
                    if (selected_station >= 0 && !stations.empty()) {
                        const auto& selected = stations[static_cast<std::size_t>(selected_station)];
                        if (!station_request_pending && detail_station != selected) select_station();
                    }
                }
            } else if (packet.id == static_cast<std::uint16_t>(openrts::net::Package::ec_station_detail)) {
                openrts::net::WireReader reader(packet.body);
                const auto ok = reader.u8();
                const auto name = openrts::net::to_utf8(reader.text_u32());
                const auto point_count = reader.u32();
                if (!reader.ok() || point_count > 100000) {
                    station_error = "Некоректна відповідь сервера: кількість маршрутних точок.";
                    append(station_error);
                    continue;
                }
                std::vector<StationPointView> points;
                for (std::uint32_t i = 0; i < point_count && reader.ok(); ++i) {
                    StationPointView point;
                    point.name = openrts::net::to_utf8(reader.text_u32());
                    point.type = reader.u32();
                    point.flags = reader.u32();
                    point.has1 = reader.u8() != 0;
                    if (point.has1) { point.node1 = reader.u32(); point.offset1 = reader.f32(); }
                    point.has2 = reader.u8() != 0;
                    if (point.has2) { point.node2 = reader.u32(); point.offset2 = reader.f32(); }
                    points.push_back(std::move(point));
                }
                const auto route_count = reader.u32();
                if (!reader.ok() || route_count > 100000) {
                    station_error = "Некоректна відповідь сервера: кількість маршрутів.";
                    append(station_error);
                    continue;
                }
                std::vector<StationRouteView> routes;
                for (std::uint32_t i = 0; i < route_count && reader.ok(); ++i) {
                    StationRouteView route;
                    route.id = reader.u32();
                    route.name = openrts::net::to_utf8(reader.text_u32());
                    route.start = openrts::net::to_utf8(reader.text_u32());
                    route.end = openrts::net::to_utf8(reader.text_u32());
                    route.flags = reader.u32();
                    route.laid_start = reader.u8() != 0;
                    route.laid_end = reader.u8() != 0;
                    routes.push_back(std::move(route));
                }
                const auto node_count = reader.u32();
                if (!reader.ok() || node_count > 200000) {
                    station_error = "Некоректна відповідь сервера: кількість колійних вузлів.";
                    append(station_error);
                    continue;
                }
                std::vector<StationTrackNode> track_nodes;
                track_nodes.reserve(node_count);
                for (std::uint32_t i = 0; i < node_count && reader.ok(); ++i) {
                    StationTrackNode node;
                    node.id = reader.u32();
                    node.kind = reader.u8();
                    node.length = reader.f32();
                    const auto pin_count = reader.u32();
                    if (pin_count > 64) { reader.fail(); break; }
                    for (std::uint32_t p = 0; p < pin_count && reader.ok(); ++p)
                        node.pins.emplace_back(reader.u32(), reader.u32());
                    node.has_junction_state = reader.u8() != 0;
                    if (node.has_junction_state) {
                        node.selected = reader.u32();
                        node.main_route = reader.u32();
                        node.occupied = reader.u8() != 0;
                    }
                    const auto sample_count = reader.u32();
                    if (sample_count > 10000) { reader.fail(); break; }
                    for (std::uint32_t p = 0; p < sample_count && reader.ok(); ++p) {
                        StationTrackSample sample;
                        sample.offset = reader.f32();
                        sample.tile_x = reader.i32();
                        sample.tile_z = reader.i32();
                        sample.x = reader.f32();
                        sample.y = reader.f32();
                        sample.z = reader.f32();
                        node.samples.push_back(sample);
                    }
                    const auto item_count = reader.u32();
                    if (item_count > 100000) { reader.fail(); break; }
                    for (std::uint32_t p = 0; p < item_count && reader.ok(); ++p) {
                        StationTrackItem item;
                        item.id = reader.u32();
                        item.kind = reader.u8();
                        item.keyword = openrts::net::to_utf8(reader.text_u32());
                        item.name = openrts::net::to_utf8(reader.text_u32());
                        item.station = openrts::net::to_utf8(reader.text_u32());
                        item.offset = reader.f32();
                        item.signal_flags = reader.u32();
                        node.items.push_back(std::move(item));
                    }
                    track_nodes.push_back(std::move(node));
                }
                if (reader.ok() && reader.at_end()) {
                    detail_station = name;
                    station_request_pending = false;
                    requested_station.clear();
                    station_points = std::move(points);
                    station_routes = std::move(routes);
                    station_track_nodes = std::move(track_nodes);
                    station_error = ok ? "" : "Сервер не знайшов станцію.";
                    append("Отримано інфраструктуру " + name + ": " + std::to_string(station_points.size()) +
                           " маршрутних точок, " + std::to_string(station_routes.size()) + " маршрутів, " +
                           std::to_string(station_track_nodes.size()) + " вузлів колійної мережі.");
                } else {
                    station_request_pending = false;
                    requested_station.clear();
                    station_error = "Помилка формату відповіді сервера (пакет інфраструктури обрізаний або має іншу структуру).";
                    append(station_error);
                }
            } else if (packet.id == static_cast<std::uint16_t>(openrts::net::Package::server_down)) {
                connected = false;
                status = "Сервер завершив з'єднання";
                append(status);
            }
        }
    }
};

void draw_connection(Psb2Client& client) {
    ImGui::SetNextWindowSize(ImVec2(650.0f, 330.0f), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin("Підключення до сервера ЕЦ")) {
        ImGui::End();
        return;
    }
    ImGui::TextUnformatted("ОКРЕМИЙ ПУЛЬТ ЕЦ · ПСБ-2");
    ImGui::Separator();
    ImGui::InputText("Адреса сервера", client.address.data(), client.address.size());
    ImGui::InputText("Позивний ДСП", client.nick.data(), client.nick.size());
    ImGui::InputText("Пароль диспетчера", client.password.data(), client.password.size(), ImGuiInputTextFlags_Password);
    if (!client.connected) {
        if (ImGui::Button("Підключитися", ImVec2(180.0f, 34.0f))) client.connect();
    } else {
        if (ImGui::Button("Відключитися", ImVec2(180.0f, 34.0f))) client.disconnect();
    }
    ImGui::SameLine();
    ImGui::TextWrapped("%s", client.status.c_str());
    if (!client.server_description.empty()) {
        ImGui::TextWrapped("Сценарій: %s", client.server_description.c_str());
    }
    ImGui::Separator();
    if (client.connected) {
        if (client.stations.empty()) ImGui::TextDisabled("Сервер ще не передав перелік станцій.");
        else {
            std::vector<const char*> labels;
            labels.reserve(client.stations.size());
            for (const auto& name : client.stations) labels.push_back(name.c_str());
            if (client.selected_station < 0) client.selected_station = 0;
            if (ImGui::Combo("Станція", &client.selected_station, labels.data(), static_cast<int>(labels.size())))
                client.select_station();
            ImGui::SameLine();
            if (ImGui::Button("Відкрити станцію")) client.select_station();
            if (!client.station_error.empty()) ImGui::TextWrapped("%s", client.station_error.c_str());
            if (client.station_request_pending) ImGui::TextDisabled("Очікування відповіді сервера для станції: %s", client.requested_station.c_str());
            if (!client.detail_station.empty()) {
                ImGui::Separator();
                ImGui::Text("Інфраструктура станції: %s", client.detail_station.c_str());
                ImGui::Text("Маршрутних точок: %zu · маршрутів: %zu", client.station_points.size(), client.station_routes.size());
                if (ImGui::BeginTable("##ec_station_points", 4, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY,
                                      ImVec2(0.0f, 190.0f))) {
                    ImGui::TableSetupColumn("Точка");
                    ImGui::TableSetupColumn("Тип / прапорці");
                    ImGui::TableSetupColumn("Позиція 1");
                    ImGui::TableSetupColumn("Позиція 2");
                    ImGui::TableHeadersRow();
                    for (const auto& point : client.station_points) {
                        ImGui::TableNextRow();
                        ImGui::TableNextColumn(); ImGui::TextUnformatted(point.name.c_str());
                        ImGui::TableNextColumn(); ImGui::Text("%u / %u", point.type, point.flags);
                        ImGui::TableNextColumn(); if (point.has1) ImGui::Text("вузол %u · %.1f м", point.node1, point.offset1); else ImGui::TextDisabled("—");
                        ImGui::TableNextColumn(); if (point.has2) ImGui::Text("вузол %u · %.1f м", point.node2, point.offset2); else ImGui::TextDisabled("—");
                    }
                    ImGui::EndTable();
                }
                if (ImGui::BeginTable("##ec_station_routes", 4, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY,
                                      ImVec2(0.0f, 190.0f))) {
                    ImGui::TableSetupColumn("№");
                    ImGui::TableSetupColumn("Маршрут");
                    ImGui::TableSetupColumn("Початок → кінець");
                    ImGui::TableSetupColumn("Прокладення");
                    ImGui::TableHeadersRow();
                    for (const auto& route : client.station_routes) {
                        ImGui::TableNextRow();
                        ImGui::TableNextColumn(); ImGui::Text("%u", route.id);
                        ImGui::TableNextColumn(); ImGui::TextUnformatted(route.name.c_str());
                        ImGui::TableNextColumn(); ImGui::Text("%s → %s", route.start.c_str(), route.end.c_str());
                        ImGui::TableNextColumn(); ImGui::Text("%s / %s", route.laid_start ? "прямий" : "немає прямого",
                                                               route.laid_end ? "зворотний" : "немає зворотного");
                    }
                    ImGui::EndTable();
                }
                ImGui::Separator();
                ImGui::TextUnformatted("Графічна схема колійної інфраструктури");
                ImGui::BeginChild("##ec_station_scheme", ImVec2(0.0f, 380.0f), true);
                const ImVec2 canvas = ImGui::GetCursorScreenPos();
                const ImVec2 extent = ImGui::GetContentRegionAvail();
                ImDrawList* draw = ImGui::GetWindowDrawList();
                draw->AddRectFilled(canvas, ImVec2(canvas.x + extent.x, canvas.y + extent.y), IM_COL32(18, 22, 27, 255));
                struct WorldSample { double x{}, z{}; };
                const auto world_sample = [](const StationTrackSample& p) {
                    return WorldSample{static_cast<double>(p.tile_x) * 2048.0 + p.x,
                                       static_cast<double>(p.tile_z) * 2048.0 + p.z};
                };
                double min_x = 1e30, min_z = 1e30, max_x = -1e30, max_z = -1e30;
                for (const auto& node : client.station_track_nodes)
                    for (const auto& sample : node.samples) {
                        const auto p = world_sample(sample);
                        min_x = std::min(min_x, p.x); max_x = std::max(max_x, p.x);
                        min_z = std::min(min_z, p.z); max_z = std::max(max_z, p.z);
                    }
                if (min_x > max_x || min_z > max_z) {
                    ImGui::TextDisabled("Сервер не передав координати колійної геометрії для цієї станції.");
                } else {
                    const double range_x = std::max(1.0, max_x - min_x);
                    const double range_z = std::max(1.0, max_z - min_z);
                    const double scale = std::max(0.001, std::min((extent.x - 48.0) / range_x, (extent.y - 48.0) / range_z));
                    const double center_x = (min_x + max_x) * 0.5;
                    const double center_z = (min_z + max_z) * 0.5;
                    const auto screen = [&](const WorldSample& p) {
                        return ImVec2(static_cast<float>(canvas.x + extent.x * 0.5 + (p.x - center_x) * scale),
                                      static_cast<float>(canvas.y + extent.y * 0.5 - (p.z - center_z) * scale));
                    };
                    const auto locate = [&](const StationTrackNode& node, float offset) -> std::optional<ImVec2> {
                        if (node.samples.empty()) return std::nullopt;
                        const auto it = std::min_element(node.samples.begin(), node.samples.end(),
                            [&](const auto& a, const auto& b) { return std::abs(a.offset - offset) < std::abs(b.offset - offset); });
                        return screen(world_sample(*it));
                    };
                    for (const auto& node : client.station_track_nodes) {
                        if (node.samples.size() >= 2) {
                            for (std::size_t n = 1; n < node.samples.size(); ++n)
                                draw->AddLine(screen(world_sample(node.samples[n - 1])), screen(world_sample(node.samples[n])),
                                              IM_COL32(180, 190, 198, 255), 2.0f);
                        } else if (!node.samples.empty()) {
                            const auto p = screen(world_sample(node.samples.front()));
                            draw->AddCircle(p, node.has_junction_state ? 5.0f : 3.0f,
                                            node.occupied ? IM_COL32(240, 70, 65, 255) : IM_COL32(225, 185, 80, 255), 0, 2.0f);
                        }
                        for (const auto& item : node.items) {
                            const auto p = locate(node, item.offset);
                            if (!p) continue;
                            const ImU32 color = item.kind == 1 ? IM_COL32(235, 75, 70, 255) :
                                                item.kind == 3 || item.kind == 4 ? IM_COL32(100, 180, 230, 255) :
                                                item.kind == 5 ? IM_COL32(235, 190, 70, 255) : IM_COL32(190, 190, 190, 255);
                            draw->AddCircleFilled(*p, 4.0f, color);
                            if (!item.name.empty()) draw->AddText(ImGui::GetFont(), ImGui::GetFontSize(),
                                          ImVec2(p->x + 5.0f, p->y - 12.0f), color, item.name.c_str());
                        }
                    }
                    for (const auto& point : client.station_points) {
                        const auto draw_point = [&](std::uint32_t node_id, float offset) {
                            const auto node = std::find_if(client.station_track_nodes.begin(), client.station_track_nodes.end(),
                                [&](const auto& n) { return n.id == node_id; });
                            if (node == client.station_track_nodes.end()) return;
                            const auto p = locate(*node, offset);
                            if (!p) return;
                            draw->AddCircle(*p, 6.0f, IM_COL32(90, 220, 140, 255), 0, 2.0f);
                            draw->AddText(ImGui::GetFont(), ImGui::GetFontSize(),
                                          ImVec2(p->x + 7.0f, p->y + 4.0f),
                                          IM_COL32(140, 235, 175, 255), point.name.c_str());
                        };
                        if (point.has1) draw_point(point.node1, point.offset1);
                        if (point.has2) draw_point(point.node2, point.offset2);
                    }
                    ImGui::Dummy(extent);
                }
                ImGui::EndChild();
                ImGui::Text("Колійні вузли: %zu · маршрутні точки: %zu · маршрути: %zu",
                            client.station_track_nodes.size(), client.station_points.size(), client.station_routes.size());
            }
        }
    }
    ImGui::Separator();
    ImGui::TextWrapped("Використовується штатне TCP-підключення OpenRTS як диспетчерська консоль. Для підключення з іншого комп'ютера сервер має бути налаштований із паролем диспетчера.");
    ImGui::End();
}

void draw_console(Psb2Client& client) {
    ImGui::SetNextWindowSize(ImVec2(760.0f, 420.0f), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin("Команди сервера · діагностика", nullptr)) {
        ImGui::End();
        return;
    }
    ImGui::BeginDisabled(!client.connected);
    const bool submitted = ImGui::InputText("Команда сервера", client.command.data(), client.command.size(),
                                             ImGuiInputTextFlags_EnterReturnsTrue);
    ImGui::SameLine();
    if (ImGui::Button("Надіслати") || submitted) client.send_command();
    ImGui::EndDisabled();
    ImGui::Separator();
    ImGui::BeginChild("##console_log", ImVec2(0.0f, 0.0f), true);
    for (const auto& line : client.log) ImGui::TextWrapped("%s", line.c_str());
    if (ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 8.0f) ImGui::SetScrollHereY(1.0f);
    ImGui::EndChild();
    ImGui::End();
}

} // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    if (!glfwInit()) {
        MessageBoxW(nullptr, L"Не вдалося ініціалізувати GLFW.", L"Пульт ЕЦ ПСБ-2", MB_ICONERROR);
        return 3;
    }
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 0);
    glfwWindowHint(GLFW_MAXIMIZED, GLFW_TRUE);
    GLFWwindow* window = glfwCreateWindow(1280, 850, "openRTS · Пульт ЕЦ ПСБ-2", nullptr, nullptr);
    if (!window) {
        glfwTerminate();
        MessageBoxW(nullptr, L"Не вдалося створити вікно пульта.", L"Пульт ЕЦ ПСБ-2", MB_ICONERROR);
        return 3;
    }

    glfwMakeContextCurrent(window);
    glfwSwapInterval(1);
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    ImFontConfig font_config{};
    font_config.OversampleH = 2;
    io.Fonts->AddFontFromFileTTF("C:/Windows/Fonts/segoeui.ttf", 18.0f,
                                 &font_config, io.Fonts->GetGlyphRangesCyrillic());
    ImGui::StyleColorsDark();
    ImGui::GetStyle().ScaleAllSizes(1.15f);
    ImGui_ImplGlfw_InitForOpenGL(window, true);
    ImGui_ImplOpenGL3_Init("#version 130");

    Psb2Client client;
    openrts::ec::PanelState panel_state;
    openrts::ec::StationSnapshot unknown_snapshot; // No server-side EC snapshot yet: fail closed.
    while (!glfwWindowShouldClose(window)) {
        glfwPollEvents();
        client.poll();
        ImGui_ImplOpenGL3_NewFrame();
        ImGui_ImplGlfw_NewFrame();
        ImGui::NewFrame();

        draw_connection(client);
        draw_console(client);
        openrts::ec::draw_psb2_panel(panel_state, unknown_snapshot);

        ImGui::Render();
        int width = 0, height = 0;
        glfwGetFramebufferSize(window, &width, &height);
        glViewport(0, 0, width, height);
        glClearColor(0.055f, 0.065f, 0.08f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
        glfwSwapBuffers(window);
    }

    client.disconnect();
    ImGui_ImplOpenGL3_Shutdown();
    ImGui_ImplGlfw_Shutdown();
    ImGui::DestroyContext();
    glfwDestroyWindow(window);
    glfwTerminate();
    return 0;
}
