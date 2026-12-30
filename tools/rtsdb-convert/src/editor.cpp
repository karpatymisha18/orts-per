#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <shlobj.h>
#include <GLFW/glfw3.h>
#include <imgui.h>
#include <backends/imgui_impl_glfw.h>
#include <backends/imgui_impl_opengl3.h>

#include <openrts/formats/route_database.hpp>
#include <openrts/formats/route_world.hpp>
#include <openrts/formats/track_database.hpp>
#include "../../common/diagram_canvas.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cctype>
#include <cstdio>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <vector>
#include <utility>

namespace fs = std::filesystem;
using namespace openrts::formats;

namespace {

std::string utf8(const fs::path& path) {
    const auto value = path.u8string();
    return {reinterpret_cast<const char*>(value.data()), value.size()};
}

fs::path from_utf8(const char* value) {
    return fs::u8path(value ? value : "");
}

std::string lower(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return value;
}

std::string read_file(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return {};
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

std::optional<fs::path> find_file(const fs::path& folder, const std::string& stem, const std::string& extension) {
    std::error_code ec;
    const auto preferred = folder / fs::u8path(stem + extension);
    if (fs::is_regular_file(preferred, ec)) return preferred;
    std::optional<fs::path> result;
    for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file(ec)) continue;
        const auto name = lower(utf8(it->path().filename()));
        if (name.size() < extension.size() ||
            name.substr(name.size() - extension.size()) != extension) continue;
        if (result) return std::nullopt;
        result = it->path();
    }
    return result;
}

std::optional<fs::path> choose_folder() {
    BROWSEINFOW info{};
    info.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    info.lpszTitle = L"Виберіть папку маршруту з TDB / RDB / RTSDB";
    PIDLIST_ABSOLUTE id = SHBrowseForFolderW(&info);
    if (!id) return std::nullopt;
    std::wstring selected(32768, L'\0');
    const bool ok = SHGetPathFromIDListW(id, selected.data()) != FALSE;
    CoTaskMemFree(id);
    if (!ok) return std::nullopt;
    selected.resize(std::wcslen(selected.c_str()));
    return fs::path(selected);
}

struct SignalRow {
    std::uint32_t item{};
    std::size_t unit{};
};

struct Editor {
    fs::path folder;
    fs::path output;
    std::string route_id;
    std::string original;
    RouteDatabase database;
    TrackDatabase tdb;
    std::vector<SignalRow> rows;
    std::string error;
    std::string status;
    std::size_t selected_row = 0;
    std::array<char, 192> name{};
    std::array<char, 96> aspect{};
    std::uint32_t world_tiles = 0;
    std::uint32_t world_signals = 0;
    std::uint32_t world_heads = 0;
    std::uint32_t world_crossings = 0;
    std::uint32_t world_crossing_rail_refs = 0;
    std::uint32_t world_crossing_road_refs = 0;
    std::uint32_t rdb_found = 0;
    bool loaded = false;
    bool changed = false;
    openrts::tools::DiagramCanvasView scheme_view;

    void select_row(std::size_t index) {
        if (index >= rows.size()) return;
        selected_row = index;
        const auto& unit = database.signal_units[rows[index].unit];
        std::snprintf(name.data(), name.size(), "%s", unit.name.c_str());
        std::snprintf(aspect.data(), aspect.size(), "%s", unit.default_aspect.c_str());
    }

    bool load() {
        loaded = false;
        changed = false;
        rows.clear();
        error.clear();
        status.clear();
        world_tiles = world_signals = world_heads = world_crossings = 0;
        world_crossing_rail_refs = world_crossing_road_refs = rdb_found = 0;
        if (!fs::is_directory(folder)) { error = "Виберіть існуючу папку маршруту."; return false; }

        route_id = utf8(folder.filename());
        if (const auto trk_file = find_file(folder, route_id, ".trk")) {
            const auto trk_bytes = read_file(*trk_file);
            if (trk_bytes.empty()) { error = "Не вдалося прочитати .trk."; return false; }
            const auto definition = parse_route_definition(trk_bytes);
            if (!definition.ok()) { error = "Помилка .trk: " + definition.error; return false; }
            if (!definition.route_id.empty()) route_id = definition.route_id;
        }

        const auto tdb_file = find_file(folder, route_id, ".tdb");
        if (!tdb_file) { error = "Не знайдено однозначний .tdb маршруту."; return false; }
        const auto tdb_bytes = read_file(*tdb_file);
        if (tdb_bytes.empty()) { error = "Не вдалося прочитати .tdb."; return false; }
        tdb = parse_track_database(tdb_bytes);
        if (!tdb.ok()) { error = "Помилка TDB: " + tdb.error; return false; }

        const auto rtsdb_file = find_file(folder, route_id, ".rtsdb");
        original.clear();
        database = {};
        if (rtsdb_file) {
            original = read_file(*rtsdb_file);
            if (original.empty()) { error = "Не вдалося прочитати .rtsdb."; return false; }
            database = parse_route_database(original);
            if (!database.ok()) { error = "Помилка RTSDB: " + database.error; return false; }
            output = *rtsdb_file;
        } else {
            output = folder / fs::u8path(route_id + ".rtsdb");
        }

        const RouteDatabase previous = database;
        const auto item_to_unit = rts_signal_units(tdb, previous);
        std::vector<bool> old_used(previous.signal_units.size(), false);
        std::vector<RouteSignalUnit> aligned_units;
        std::size_t matched = 0;
        std::size_t added = 0;
        for (std::uint32_t item_id = 0; item_id < tdb.items.size(); ++item_id) {
            const auto& item = tdb.items[item_id];
            if (item.kind != TrackItemKind::signal || !item.has_position) continue;
            const auto old_index = item_id < item_to_unit.size() ? item_to_unit[item_id] : -1;
            if (old_index >= 0 && static_cast<std::size_t>(old_index) < previous.signal_units.size() &&
                !old_used[static_cast<std::size_t>(old_index)]) {
                auto unit = previous.signal_units[static_cast<std::size_t>(old_index)];
                unit.position = {item.tile_x, item.tile_z, item.x, item.y, item.z};
                aligned_units.push_back(std::move(unit));
                old_used[static_cast<std::size_t>(old_index)] = true;
                ++matched;
            } else {
                RouteSignalUnit unit;
                unit.position = {item.tile_x, item.tile_z, item.x, item.y, item.z};
                unit.items = 1;
                unit.default_aspect = "STOP";
                aligned_units.push_back(std::move(unit));
                ++added;
            }
            rows.push_back({item_id, aligned_units.size() - 1});
        }
        std::size_t retained = 0;
        for (std::size_t i = 0; i < old_used.size(); ++i) {
            if (old_used[i]) continue;
            aligned_units.push_back(previous.signal_units[i]);
            ++retained;
        }
        database.signal_units = std::move(aligned_units);

        std::error_code ec;
        for (fs::recursive_directory_iterator it(folder, ec), end; it != end && !ec; it.increment(ec)) {
            if (!it->is_regular_file(ec) || lower(utf8(it->path().extension())) != ".w") continue;
            const auto bytes = read_file(it->path());
            if (bytes.empty()) continue;
            const auto tile = parse_world_tile(bytes, utf8(it->path().filename()));
            if (!tile.ok()) continue;
            ++world_tiles;
            for (const auto& object : tile.objects) {
                if (object.kind == WorldObjectKind::signal) {
                    ++world_signals;
                    world_heads += static_cast<std::uint32_t>(object.signal_units.size());
                } else if (object.kind == WorldObjectKind::level_crossing) {
                    ++world_crossings;
                    world_crossing_rail_refs += static_cast<std::uint32_t>(object.rail_items.size());
                    world_crossing_road_refs += static_cast<std::uint32_t>(object.road_items.size());
                }
            }
        }
        if (find_file(folder, route_id, ".rdb")) rdb_found = 1;
        selected_row = 0;
        if (!rows.empty()) select_row(0);
        loaded = true;
        changed = true; // conversion is ready to write even when the operator only wants to rebuild the file
        status = "TDB SignalItems: " + std::to_string(rows.size()) +
                 " · збережено старих назв/параметрів: " + std::to_string(matched) +
                 " · створено нових без вигаданих назв: " + std::to_string(added) +
                 " · старих RTSDB без відповідника залишено: " + std::to_string(retained);
        return true;
    }

    bool save() {
        if (!loaded) return false;
        std::string write_error;
        const auto bytes = write_route_database(original, database, write_error);
        if (bytes.empty()) { error = "Не вдалося сформувати RTSDB: " + write_error; return false; }
        std::error_code ec;
        if (!original.empty()) {
            auto backup = output;
            backup += L".bak";
            fs::copy_file(output, backup, fs::copy_options::overwrite_existing, ec);
            if (ec) { error = "Не вдалося створити .bak: " + ec.message(); return false; }
        }
        auto temporary = output;
        temporary += L".tmp";
        {
            std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
            if (!out || !out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()))) {
                error = "Не вдалося записати тимчасовий RTSDB.";
                return false;
            }
        }
        if (fs::exists(output, ec)) fs::remove(output, ec);
        ec.clear();
        fs::rename(temporary, output, ec);
        if (ec) { error = "Не вдалося замінити RTSDB: " + ec.message(); return false; }
        original = bytes;
        changed = false;
        error.clear();
        auto backup = output;
        backup += L".bak";
        status = "Збережено " + utf8(output.filename()) +
                 (fs::exists(backup) ? " · резервна копія .bak створена" : "");
        return true;
    }

    void draw_tdb_scheme() {
        scheme_view.draw_controls("rtsdb_tdb");
        ImGui::TextDisabled("Колесо — масштаб · середня кнопка миші — переміщення · подвійне клацання — скинути вид.");
        const float width = std::max(520.0f, ImGui::GetContentRegionAvail().x);
        const float height = 300.0f;
        const ImVec2 origin = ImGui::GetCursorScreenPos();
        const bool hovered = scheme_view.begin("##rtsdb_tdb_scheme", ImVec2(width, height));
        auto* draw = ImGui::GetWindowDrawList();
        const ImVec2 lo = origin, hi(origin.x + width, origin.y + height);
        draw->AddRectFilled(lo, hi, IM_COL32(18, 25, 34, 255), 5.0f);
        draw->PushClipRect(lo, hi, true);

        struct XY { double x, z; };
        const auto world = [](std::int32_t tile, float local) {
            return static_cast<double>(tile) * 2048.0 + static_cast<double>(local);
        };
        std::vector<std::vector<XY>> lines;
        double min_x = 0, max_x = 0, min_z = 0, max_z = 0;
        bool have = false;
        const auto include = [&](XY p) {
            if (!have) { min_x = max_x = p.x; min_z = max_z = p.z; have = true; }
            else { min_x = std::min(min_x, p.x); max_x = std::max(max_x, p.x);
                   min_z = std::min(min_z, p.z); max_z = std::max(max_z, p.z); }
        };
        for (const auto& node : tdb.nodes) {
            if (node.kind != TrackNodeKind::vector || node.sections.empty()) continue;
            std::vector<XY> points;
            points.reserve(node.sections.size());
            for (const auto& section : node.sections) {
                XY p{world(section.tile_x, section.x), world(section.tile_z, section.z)};
                points.push_back(p);
                include(p);
            }
            lines.push_back(std::move(points));
        }
        for (const auto& node : tdb.nodes) if (node.uid) {
            include({world(node.uid->tile_x, node.uid->x), world(node.uid->tile_z, node.uid->z)});
        }
        for (const auto& item : tdb.items) if (item.has_position &&
                (item.kind == TrackItemKind::signal || item.kind == TrackItemKind::level_crossing))
            include({world(item.tile_x, item.x), world(item.tile_z, item.z)});

        if (!have) {
            draw->AddText(ImVec2(origin.x + 14, origin.y + 14), IM_COL32(235, 190, 110, 255),
                          "У TDB немає геометрії для схеми.");
        } else {
            if (max_x - min_x < 1.0) { min_x -= 0.5; max_x += 0.5; }
            if (max_z - min_z < 1.0) { min_z -= 0.5; max_z += 0.5; }
            const double fit = std::min((width - 36.0) / (max_x - min_x),
                                        (height - 36.0) / (max_z - min_z));
            const double scale = fit * scheme_view.zoom;
            const double used_w = (max_x - min_x) * scale, used_h = (max_z - min_z) * scale;
            const double left = origin.x + (width - used_w) * 0.5 + scheme_view.pan.x;
            const double top = origin.y + (height - used_h) * 0.5 + scheme_view.pan.y;
            const auto screen = [&](XY p) {
                return ImVec2(static_cast<float>(left + (p.x - min_x) * scale),
                              static_cast<float>(top + (max_z - p.z) * scale));
            };
            for (const auto& points : lines)
                for (std::size_t i = 1; i < points.size(); ++i)
                    draw->AddLine(screen(points[i-1]), screen(points[i]), IM_COL32(100, 180, 220, 220), 2.0f);
            for (const auto& node : tdb.nodes) if (node.kind == TrackNodeKind::junction && node.uid) {
                const auto p = screen({world(node.uid->tile_x, node.uid->x), world(node.uid->tile_z, node.uid->z)});
                draw->AddCircleFilled(p, 3.5f, IM_COL32(245, 215, 120, 255));
            }
            for (const auto& item : tdb.items) if (item.has_position &&
                    (item.kind == TrackItemKind::signal || item.kind == TrackItemKind::level_crossing)) {
                const auto p = screen({world(item.tile_x, item.x), world(item.tile_z, item.z)});
                const bool signal = item.kind == TrackItemKind::signal;
                const ImU32 color = signal ? IM_COL32(245, 95, 95, 255) : IM_COL32(245, 175, 65, 255);
                draw->AddCircleFilled(p, signal ? 4.5f : 5.0f, color);
                if (signal) {
                    char label[24]{};
                    std::snprintf(label, sizeof(label), "%u", item.id);
                    draw->AddText(ImVec2(p.x + 5, p.y - 11), IM_COL32(255, 225, 225, 240), label);
                    if (hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left) &&
                        ImGui::IsMouseHoveringRect(ImVec2(p.x-8,p.y-8), ImVec2(p.x+8,p.y+8))) {
                        const auto row = std::find_if(rows.begin(), rows.end(),
                            [&](const SignalRow& candidate) { return candidate.item == item.id; });
                        if (row != rows.end()) select_row(static_cast<std::size_t>(row - rows.begin()));
                    }
                }
            }
        }
        draw->PopClipRect();
        if (hovered) {
            ImGui::BeginTooltip();
            ImGui::TextUnformatted("Блакитні лінії — вектори TDB · жовті точки — стрілочні вузли.");
            ImGui::TextUnformatted("Червоні точки — сигнали (натисніть, щоб вибрати у таблиці) · помаранчеві — переїзди.");
            ImGui::EndTooltip();
        }
    }

    void draw() {
        ImGui::SetNextWindowSize(ImVec2(1180, 820), ImGuiCond_FirstUseEver);
        ImGui::Begin("openRTS · Графічний конвертер RTSDB");
        ImGui::TextWrapped("Синхронізація SignalUnit з TDB, перегляд сигналів WORLD та збереження RTSDB без втрати станційних маршрутів.");
        ImGui::Separator();
        static std::array<char, 2048> path{};
        const auto folder_text = utf8(folder);
        if (path[0] == '\0' && !folder_text.empty())
            std::snprintf(path.data(), path.size(), "%s", folder_text.c_str());
        ImGui::SetNextItemWidth(650.0f);
        if (ImGui::InputText("Папка маршруту", path.data(), path.size())) folder = from_utf8(path.data());
        ImGui::SameLine();
        if (ImGui::Button("Огляд...")) {
            if (auto selected = choose_folder()) {
                folder = *selected;
                const auto value = utf8(folder);
                std::snprintf(path.data(), path.size(), "%s", value.c_str());
            }
        }
        ImGui::SameLine();
        if (ImGui::Button("Відкрити / конвертувати")) load();
        ImGui::SameLine();
        ImGui::BeginDisabled(!loaded || !changed);
        if (ImGui::Button("Зберегти RTSDB")) save();
        ImGui::EndDisabled();
        if (!error.empty()) ImGui::TextColored(ImVec4(1.0f, 0.48f, 0.35f, 1.0f), "%s", error.c_str());
        if (!status.empty()) ImGui::TextWrapped("%s", status.c_str());
        if (!loaded) {
            ImGui::Separator();
            ImGui::TextWrapped("Виберіть папку конкретного маршруту з ROUTES. Конвертер читає .trk, .tdb, наявний .rtsdb та всі .w тайли. Існуючі назви сигналів і станційні маршрути зберігаються; новим сигналам назви не вигадуються.");
            ImGui::End();
            return;
        }
        ImGui::Separator();
        ImGui::Text("Маршрут: %s", route_id.c_str());
        ImGui::Text("TDB: %zu TrItems · %zu SignalItems · RTSDB: %zu SignalUnits · %zu станційних точок · %zu маршрутів · %zu шляхів",
                    tdb.items.size(), rows.size(), database.signal_units.size(),
                    database.points.size(), database.routes.size(), database.paths.size());
        ImGui::Text("WORLD: %u тайлів · %u об'єктів сигналів · %u голів · %u переїздів · rail/road refs %u/%u · RDB %s",
                    world_tiles, world_signals, world_heads, world_crossings,
                    world_crossing_rail_refs, world_crossing_road_refs, rdb_found ? "знайдено" : "немає");
        ImGui::Separator();
        if (ImGui::CollapsingHeader("Повна схема колій TDB", ImGuiTreeNodeFlags_DefaultOpen)) draw_tdb_scheme();
        ImGui::Separator();
        if (ImGui::BeginTable("##rtsdb_signals", 6,
                ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable |
                ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingStretchProp, ImVec2(0, 300))) {
            ImGui::TableSetupColumn("TDB ID", ImGuiTableColumnFlags_WidthFixed, 70.0f);
            ImGui::TableSetupColumn("Tile X/Z", ImGuiTableColumnFlags_WidthFixed, 100.0f);
            ImGui::TableSetupColumn("X / Y / Z", ImGuiTableColumnFlags_WidthStretch, 1.2f);
            ImGui::TableSetupColumn("Літера RTSDB", ImGuiTableColumnFlags_WidthStretch, 1.0f);
            ImGui::TableSetupColumn("Aspect", ImGuiTableColumnFlags_WidthFixed, 90.0f);
            ImGui::TableSetupColumn("Редагування", ImGuiTableColumnFlags_WidthFixed, 90.0f);
            ImGui::TableHeadersRow();
            for (std::size_t i = 0; i < rows.size(); ++i) {
                const auto& item = tdb.items[rows[i].item];
                const auto& unit = database.signal_units[rows[i].unit];
                ImGui::PushID(static_cast<int>(i));
                ImGui::TableNextRow();
                ImGui::TableNextColumn(); ImGui::Text("%u", rows[i].item);
                ImGui::TableNextColumn(); ImGui::Text("%d / %d", item.tile_x, item.tile_z);
                ImGui::TableNextColumn(); ImGui::Text("%.1f / %.1f / %.1f", item.x, item.y, item.z);
                ImGui::TableNextColumn(); ImGui::TextUnformatted(unit.name.empty() ? "— (без літери)" : unit.name.c_str());
                ImGui::TableNextColumn(); ImGui::TextUnformatted(unit.default_aspect.c_str());
                ImGui::TableNextColumn();
                if (ImGui::SmallButton("Вибрати")) select_row(i);
                ImGui::PopID();
            }
            ImGui::EndTable();
        }
        if (!rows.empty() && selected_row < rows.size()) {
            auto& unit = database.signal_units[rows[selected_row].unit];
            ImGui::Separator();
            ImGui::Text("Сигнал TDB ID %u · RTSDB SignalUnit #%zu", rows[selected_row].item, rows[selected_row].unit);
            bool edited = false;
            ImGui::SetNextItemWidth(300.0f);
            edited |= ImGui::InputText("Літера / назва", name.data(), name.size());
            ImGui::SameLine();
            ImGui::SetNextItemWidth(180.0f);
            edited |= ImGui::InputText("DefaultAspect", aspect.data(), aspect.size());
            ImGui::SameLine();
            edited |= ImGui::InputScalar("NumSigItems", ImGuiDataType_U32, &unit.items);
            ImGui::SameLine();
            edited |= ImGui::InputScalar("UnitFlags", ImGuiDataType_U32, &unit.flags);
            if (edited) {
                unit.name = name.data();
                unit.default_aspect = aspect.data();
                changed = true;
            }
            ImGui::Text("Позиція: tile %d/%d · %.2f / %.2f / %.2f",
                        unit.position.tile_x, unit.position.tile_z,
                        unit.position.x, unit.position.y, unit.position.z);
        }
        ImGui::Separator();
        ImGui::TextWrapped("RDB містить дорожні об'єкти та не є джерелом залізничних літер сигналів. Геометрія сигналів і переїздів звіряється з WORLD .w; назви та параметри SignalUnit беруться з RTSDB. Станційні RoutePoints / TrainRoutes / TrainPaths зберігаються незмінними.");
        ImGui::End();
    }
};

int run_editor() {
    Editor app;
    if (!glfwInit()) {
        MessageBoxW(nullptr, L"Не вдалося ініціалізувати GLFW.", L"openRTS RTSDB", MB_ICONERROR);
        return 2;
    }
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 0);
    glfwWindowHint(GLFW_MAXIMIZED, GLFW_TRUE);
    GLFWwindow* window = glfwCreateWindow(1280, 900, "openRTS · RTSDB Converter", nullptr, nullptr);
    if (!window) { glfwTerminate(); return 2; }
    glfwMakeContextCurrent(window);
    glfwSwapInterval(1);
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    ImFontConfig font{};
    font.OversampleH = 2;
    io.Fonts->AddFontFromFileTTF("C:/Windows/Fonts/segoeui.ttf", 17.0f, &font, io.Fonts->GetGlyphRangesCyrillic());
    ImGui::StyleColorsDark();
    ImGui::GetStyle().ScaleAllSizes(1.1f);
    ImGui_ImplGlfw_InitForOpenGL(window, true);
    ImGui_ImplOpenGL3_Init("#version 130");
    while (!glfwWindowShouldClose(window)) {
        glfwPollEvents();
        ImGui_ImplOpenGL3_NewFrame();
        ImGui_ImplGlfw_NewFrame();
        ImGui::NewFrame();
        app.draw();
        ImGui::Render();
        int width = 0, height = 0;
        glfwGetFramebufferSize(window, &width, &height);
        glViewport(0, 0, width, height);
        glClearColor(0.055f, 0.065f, 0.08f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
        glfwSwapBuffers(window);
    }
    ImGui_ImplOpenGL3_Shutdown();
    ImGui_ImplGlfw_Shutdown();
    ImGui::DestroyContext();
    glfwDestroyWindow(window);
    glfwTerminate();
    return 0;
}

} // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    return run_editor();
}
