#include <openrts/core/core.hpp>
#include <openrts/core/installation.hpp>
#include <openrts/core/vfs.hpp>
#include <openrts/core/virtual_path.hpp>
#include <openrts/formats/route_database.hpp>
#include <openrts/signalling/route_line.hpp>
#include <openrts/signalling/derive_stations.hpp>
#include <openrts/simulation/track_network.hpp>
#include <openrts/ui/text.hpp>

#include <algorithm>
#include <array>
#include <set>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <memory>
#include <optional>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

namespace fs = std::filesystem;
namespace sg = openrts::signalling;
namespace diagram = openrts::diagram;

namespace {

std::string station_name(const sg::Infrastructure& in, const sg::StationId id) {
    return id != sg::StationId::none && sg::ix(id) < in.stations.size() ? in.at(id).name : "кінець лінії";
}

const char* system_name(const sg::StretchBlockSystem system) {
    switch (system) {
    case sg::StretchBlockSystem::automatic: return "АБ";
    case sg::StretchBlockSystem::semi_automatic: return "НАБ";
    case sg::StretchBlockSystem::unknown: return "не визначено";
    }
    return "не визначено";
}

std::string setting_key(std::string_view value) {
    std::string folded = openrts::ui::search_form(value);
    std::string out;
    bool space = false;
    for (const unsigned char c : folded) {
        if (c == ' ' || c == '\\t' || c == '\\r' || c == '\\n') {
            space = !out.empty();
            continue;
        }
        if (space) out.push_back(' ');
        space = false;
        out.push_back(static_cast<char>(c));
    }
    return out;
}

bool same_ends(const openrts::formats::RouteBlockSystem& setting, const std::string& a, const std::string& b,
               const std::string& track) {
    const auto sa = setting_key(setting.station_a), sb = setting_key(setting.station_b);
    const auto ka = setting_key(a), kb = setting_key(b);
    return setting_key(setting.track) == setting_key(track) &&
           ((sa == ka && sb == kb) || (sa == kb && sb == ka));
}

void show_graph(const sg::Infrastructure& in, const std::vector<openrts::formats::RouteBlockSystem>& settings) {
    std::cout << "\n================ ГРАФ ПЕРЕГОНІВ ================\n";
    if (in.stretches.empty()) {
        std::cout << "Перегони не знайдені. Перевірте розпізнавання станцій і колій маршруту.\n";
        return;
    }
    for (std::size_t i = 0; i < in.stretches.size(); ++i) {
        const auto& stretch = in.stretches[i];
        const auto a = station_name(in, stretch.a);
        const auto b = station_name(in, stretch.b);
        std::cout << "[" << (i + 1) << "] " << a << "  <====>  " << b << "\n";
        for (const auto& track : stretch.tracks) {
            const auto found = std::find_if(settings.begin(), settings.end(), [&](const auto& s) {
                return same_ends(s, a, b, track.name);
            });
            const auto system = found == settings.end() ? track.block_system
                : found->system == 0 ? sg::StretchBlockSystem::automatic : sg::StretchBlockSystem::semi_automatic;
            std::cout << "      Колія " << track.name << " | " << system_name(system)
                      << " | блокових сигналів: " << track.automatic_signal_count
                      << " | налаштування .rtsdb: " << track.nab_signal_count << "\n";
        }
    }
    std::cout << "=================================================\n";
}


bool save_database(const fs::path& path, const std::string& original,
                   openrts::formats::RouteDatabase& database) {
    std::string error;
    const auto bytes = openrts::formats::write_route_database(original, database, error);
    if (bytes.empty()) {
        std::cerr << "Не вдалося сформувати .rtsdb: " << error << "\n";
        return false;
    }

    // Keep the previous database beside the edited one before replacing it.
    std::error_code ec;
    const auto backup = fs::path(path.string() + ".bak");
    fs::copy_file(path, backup, fs::copy_options::overwrite_existing, ec);
    if (ec) {
        std::cerr << "Не вдалося створити резервну копію " << backup.string() << ": " << ec.message() << "\n";
        return false;
    }

    const auto temporary = fs::path(path.string() + ".tmp");
    {
        std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
        if (!out || !out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()))) {
            std::cerr << "Не вдалося записати тимчасовий файл: " << temporary.string() << "\n";
            return false;
        }
    }
    fs::rename(temporary, path, ec);
    if (ec) {
        // Windows does not replace an existing destination with rename.
        ec.clear();
        fs::remove(path, ec);
        ec.clear();
        fs::rename(temporary, path, ec);
    }
    if (ec) {
        std::cerr << "Не вдалося замінити .rtsdb: " << ec.message()
                  << ". Стару копію збережено у " << backup.string() << "\n";
        return false;
    }
    std::cout << "\nЗбережено: " << path.string()
              << "\nРезервна копія: " << backup.string()
              << "\nПеребудуйте лінію або перезапустіть сервер, щоб застосувати зміни.\n";
    return true;
}

} // namespace


#if defined(_WIN32) && !defined(OPENRTS_NAB_EDITOR_GUI)
#error "Windows openrts-nab-editor must be built with its standalone graphical frontend"
#endif

#ifdef OPENRTS_NAB_EDITOR_GUI
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define GLFW_INCLUDE_NONE
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <objbase.h>
#include <GL/gl.h>
#include <GLFW/glfw3.h>
#include <imgui.h>
#include <imgui_impl_glfw.h>
#include <imgui_impl_opengl3.h>
#include <openrts/diagram/draw.hpp>

std::string utf8_name(const fs::path& p) {
    const auto u = p.filename().u8string();
    return std::string(reinterpret_cast<const char*>(u.data()), u.size());
}

std::optional<fs::path> choose_folder() {
    BROWSEINFOW bi{};
    bi.lpszTitle = L"Виберіть кореневу папку RTS";
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    PIDLIST_ABSOLUTE id = SHBrowseForFolderW(&bi);
    if (!id) return std::nullopt;
    std::wstring path(32768, L'\0');
    const bool ok = SHGetPathFromIDListW(id, path.data()) != FALSE;
    CoTaskMemFree(id);
    if (!ok) return std::nullopt;
    path.resize(std::wcslen(path.c_str()));
    return fs::path(path);
}

struct NabEditorApp {
    fs::path root;
    std::string route;
    std::vector<std::string> routes;
    std::unique_ptr<openrts::core::Vfs> vfs;
    std::unique_ptr<openrts::simulation::TrackNetwork> network;
    openrts::formats::RouteDatabase database;
    std::shared_ptr<const sg::RouteLine> line;
    std::string original;
    fs::path database_path;
    std::string error;
    std::size_t selected_stretch = 0;
    std::size_t selected_track = 0;
    std::set<std::uint32_t> selected_crossings;
    std::array<char, 128> crossing_group_name{};
    int crossing_kind = 1;
    std::int32_t selected_signal_unit = -1;
    std::array<char, 192> signal_name{};
    std::array<char, 96> signal_aspect{};
    bool changed = false;
    bool loaded = false;
    std::string selected_diagram_object;

    void scan_routes() {
        routes.clear();
        std::error_code ec;
        const auto folder = root / "ROUTES";
        if (!fs::is_directory(folder, ec)) return;
        for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
            if (it->is_directory(ec)) routes.push_back(utf8_name(it->path()));
        }
        std::sort(routes.begin(), routes.end());
        if (!route.empty() && std::find(routes.begin(), routes.end(), route) == routes.end())
            routes.insert(routes.begin(), route);
        if (route.empty() && !routes.empty()) route = routes.front();
    }

    bool load() {
        loaded = false;
        line.reset();
        network.reset();
        error.clear();
        changed = false;
        if (root.empty() || route.empty()) { error = "Вкажіть папку RTS і маршрут."; return false; }
        std::error_code ec;
        if (!fs::is_directory(root / "ROUTES", ec)) { error = "У вибраній папці немає ROUTES."; return false; }
        vfs = std::make_unique<openrts::core::Vfs>();
        openrts::core::mount_installation(*vfs, root, openrts::core::load_installation_config(root));
        vfs->build_index();
        const auto vp = openrts::core::VirtualPath::parse("ROUTES/" + route);
        if (!vp) { error = "Некоректна назва маршруту."; return false; }
        network = openrts::simulation::TrackNetwork::load(*vfs, *vp, &error);
        if (!network) return false;
        const auto db = openrts::formats::route_database_file(*vfs, *vp);
        if (!db) { error = "У маршруті не знайдено .rtsdb."; return false; }
        const auto origin = vfs->origin(*db);
        if (!origin || origin->archive) { error = "Маршрут у ZIP. Для редагування розпакуйте його в ROUTES."; return false; }
        database_path = origin->location;
        const auto bytes = vfs->read(*db, &error);
        if (!bytes) return false;
        original = *bytes;
        database = openrts::formats::parse_route_database(original);
        if (!database.ok()) { error = "Помилка .rtsdb: " + database.error; return false; }
        const auto built = sg::build_route_line(*network, database);
        if (!built.ok()) { error = "Не вдалося побудувати граф: " + built.error; return false; }
        line = built.line;
        selected_stretch = 0;
        selected_track = 0;
        loaded = true;
        return true;
    }

    const sg::Infrastructure* infra() const { return line ? line->infra.get() : nullptr; }

    int override_mode(std::size_t stretch, std::size_t track) const {
        const auto& in = *infra();
        const auto& s = in.stretches[stretch];
        const auto& t = s.tracks[track];
        const auto a = station_name(in, s.a), b = station_name(in, s.b);
        const auto found = std::find_if(database.block_systems.begin(), database.block_systems.end(),
            [&](const auto& v) { return same_ends(v, a, b, t.name); });
        if (found == database.block_systems.end()) return 0;
        return found->system == 0 ? 1 : 2;
    }

    void set_mode(std::size_t stretch, std::size_t track, int mode) {
        const auto& in = *infra();
        const auto& s = in.stretches[stretch];
        const auto& t = s.tracks[track];
        const auto a = station_name(in, s.a), b = station_name(in, s.b);
        std::erase_if(database.block_systems, [&](const auto& v) { return same_ends(v, a, b, t.name); });
        if (mode != 0)
            database.block_systems.push_back({a, b, t.name, static_cast<std::uint8_t>(mode == 1 ? 0 : 1)});
        changed = true;
    }

    bool save() {
        if (!loaded || !changed) return true;
        // Refuse to write an incomplete НАБ configuration. A half-configured
        // detector must never be mistaken for a working arrival interlocking.
        for (const auto& block : database.block_systems) {
            if (block.system != 1) continue;
            const auto check_direction = [&](const std::string& from, const std::string& to) {
                const auto found = std::find_if(database.nab_directions.begin(), database.nab_directions.end(), [&](const auto& d) {
                    return setting_key(d.station_from) == setting_key(from) &&
                           setting_key(d.station_to) == setting_key(to) &&
                           setting_key(d.track) == setting_key(block.track);
                });
                if (found == database.nab_directions.end()) return false;
                return !found->entry_signal.empty() && !found->exit_signal.empty() &&
                       found->first_circuit != 0xFFFFFFFFu && found->second_circuit != 0xFFFFFFFFu &&
                       found->first_circuit != found->second_circuit &&
                       found->arrival_pedal != 0xFFFFFFFFu;
            };
            if (!check_direction(block.station_a, block.station_b) ||
                !check_direction(block.station_b, block.station_a)) {
                error = "НАБ не збережено: для обох напрямків потрібні вхідний/вихідний сигнали, два різні рейкові кола та педаль прибуття.";
                return false;
            }
        }
        std::string why;
        const auto bytes = openrts::formats::write_route_database(original, database, why);
        if (bytes.empty()) { error = "Не вдалося сформувати .rtsdb: " + why; return false; }
        std::error_code ec;
        const fs::path backup(database_path.string() + ".bak");
        fs::copy_file(database_path, backup, fs::copy_options::overwrite_existing, ec);
        if (ec) { error = "Не вдалося створити резервну копію: " + ec.message(); return false; }
        const fs::path temp(database_path.string() + ".tmp");
        {
            std::ofstream out(temp, std::ios::binary | std::ios::trunc);
            if (!out || !out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()))) {
                error = "Не вдалося записати тимчасовий .rtsdb."; return false;
            }
        }
        fs::rename(temp, database_path, ec);
        if (ec) {
            ec.clear();
            fs::remove(database_path, ec);
            ec.clear();
            fs::rename(temp, database_path, ec);
        }
        if (ec) { error = "Не вдалося замінити .rtsdb: " + ec.message(); return false; }
        original = bytes;
        changed = false;
        error = "Збережено. Резервна копія: " + backup.filename().string();
        return true;
    }

    void draw_graph() {
        const auto& in = *infra();
        ImGui::Text("Граф перегонів · %zu перегонів · %zu станцій", in.stretches.size(), in.stations.size());
        const float width = std::max(500.0f, ImGui::GetContentRegionAvail().x);
        const float height = std::max(260.0f, 75.0f + static_cast<float>(in.stretches.size()) * 58.0f);
        const ImVec2 origin = ImGui::GetCursorScreenPos();
        ImGui::InvisibleButton("##route_graph_canvas", ImVec2(width, height));
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(origin, ImVec2(origin.x + width, origin.y + height), IM_COL32(25, 31, 40, 255), 5.0f);
        if (in.stretches.empty()) {
            dl->AddText(ImVec2(origin.x + 18, origin.y + 18), IM_COL32(240,240,240,255), "Перегони не визначені");
            return;
        }
        std::int64_t min_at = 0, max_at = 1;
        if (!in.stations.empty()) {
            min_at = max_at = in.stations.front().at_mm;
            for (const auto& st : in.stations) { min_at = std::min(min_at, st.at_mm); max_at = std::max(max_at, st.at_mm); }
            if (max_at <= min_at) max_at = min_at + static_cast<std::int64_t>(in.stations.size());
        }
        auto x_of = [&](sg::StationId id, bool left_end) {
            if (id == sg::StationId::none || sg::ix(id) >= in.stations.size())
                return origin.x + (left_end ? 28.0f : width - 28.0f);
            const double f = static_cast<double>(in.at(id).at_mm - min_at) / static_cast<double>(max_at - min_at);
            return origin.x + 28.0f + static_cast<float>(f) * (width - 56.0f);
        };
        for (std::size_t i = 0; i < in.stations.size(); ++i) {
            const auto& st = in.stations[i];
            const float x = x_of(static_cast<sg::StationId>(i), false);
            dl->AddLine(ImVec2(x, origin.y + 12), ImVec2(x, origin.y + height - 12), IM_COL32(80, 92, 108, 100), 1.0f);
            dl->AddText(ImVec2(x + 4, origin.y + 8), IM_COL32(215, 224, 235, 255), st.name.c_str());
        }
        for (std::size_t si = 0; si < in.stretches.size(); ++si) {
            const auto& s = in.stretches[si];
            const float x1 = x_of(s.a, true), x2 = x_of(s.b, false);
            const float left = std::min(x1, x2), right = std::max(x1, x2);
            const float base_y = origin.y + 52.0f + static_cast<float>(si) * 58.0f;
            dl->AddText(ImVec2(left, base_y - 18), IM_COL32(190, 202, 216, 255), s.name.c_str());
            for (std::size_t ti = 0; ti < s.tracks.size(); ++ti) {
                const auto& t = s.tracks[ti];
                const float y = base_y + static_cast<float>(ti) * 13.0f;
                const int mode = override_mode(si, ti);
                const auto derived = t.block_system;
                const ImU32 col = mode == 1 ? IM_COL32(65, 160, 255, 255)
                    : mode == 2 ? IM_COL32(245, 185, 65, 255)
                    : derived == sg::StretchBlockSystem::automatic ? IM_COL32(80, 205, 130, 255)
                    : derived == sg::StretchBlockSystem::semi_automatic ? IM_COL32(245, 185, 65, 255)
                    : IM_COL32(145, 155, 170, 255);
                const ImVec2 a(left, y), b(right, y);
                dl->AddLine(a, b, col, (selected_stretch == si && selected_track == ti) ? 5.0f : 3.0f);
                std::string label = t.name + " · " + (mode == 1 ? "АБ*" : mode == 2 ? "НАБ*" : system_name(derived));
                label += " · СВ: ";
                bool first_signal = true;
                for (const auto& signal : in.signals) {
                    if (signal.stretch != static_cast<sg::StretchId>(si) || signal.stretch_track != ti) continue;
                    if (!first_signal) label += ", ";
                    label += signal.name;
                    first_signal = false;
                }
                if (first_signal) label += "—";
                dl->AddText(ImVec2(left + 5, y + 3), IM_COL32(235, 239, 245, 255), label.c_str());
                const ImVec2 hit_min(left, y - 9), hit_max(right, y + 12);
                if (ImGui::IsMouseHoveringRect(hit_min, hit_max) && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                    selected_stretch = si; selected_track = ti;
                }
            }
        }
        if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    }

    void draw_full_track_map() {
        const auto& track = line->track;
        const auto& binding = line->binding;
        std::size_t unbound = 0;
        for (const auto& piece : track.pieces)
            if (!binding.pieces.contains(piece.tdb)) ++unbound;
        ImGui::Text("Уся колійна мережа TDB: %zu векторних ділянок · %zu вузлів · %zu сигналів · %zu не прив\x27язані до станційних перегонів",
                    track.pieces.size(), track.nodes.size(), track.signals.size(), unbound);
        const float width = std::max(600.0f, ImGui::GetContentRegionAvail().x);
        const float height = 470.0f;
        const ImVec2 origin = ImGui::GetCursorScreenPos();
        ImGui::InvisibleButton("##full_tdb_map", ImVec2(width, height));
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImVec2 clip_min(origin.x, origin.y);
        const ImVec2 clip_max(origin.x + width, origin.y + height);
        dl->AddRectFilled(clip_min, clip_max, IM_COL32(18, 25, 34, 255), 5.0f);
        dl->PushClipRect(clip_min, clip_max, true);
        double min_x = 0.0, max_x = 0.0, min_z = 0.0, max_z = 0.0;
        bool have_point = false;
        const auto include = [&](double x, double z) {
            if (!have_point) { min_x = max_x = x; min_z = max_z = z; have_point = true; }
            else { min_x = std::min(min_x, x); max_x = std::max(max_x, x);
                   min_z = std::min(min_z, z); max_z = std::max(max_z, z); }
        };
        for (const auto& piece : track.pieces)
            for (const auto& point : piece.line) include(point[0], point[1]);
        for (const auto& node : track.nodes) include(node.x, node.z);
        if (!have_point) {
            dl->AddText(ImVec2(origin.x + 16, origin.y + 16), IM_COL32(240, 190, 100, 255),
                        "У TDB не знайдено геометрії колії.");
            dl->PopClipRect();
            return;
        }
        if (max_x - min_x < 1.0) { min_x -= 0.5; max_x += 0.5; }
        if (max_z - min_z < 1.0) { min_z -= 0.5; max_z += 0.5; }
        const double sx = (width - 44.0) / (max_x - min_x);
        const double sy = (height - 44.0) / (max_z - min_z);
        const double scale = std::min(sx, sy);
        const double used_w = (max_x - min_x) * scale;
        const double used_h = (max_z - min_z) * scale;
        const double left = origin.x + (width - used_w) * 0.5;
        const double top = origin.y + (height - used_h) * 0.5;
        const auto screen = [&](double x, double z) {
            return ImVec2(static_cast<float>(left + (x - min_x) * scale),
                          static_cast<float>(top + (max_z - z) * scale));
        };
        for (const auto& piece : track.pieces) {
            if (piece.line.size() < 2) continue;
            const bool bound = binding.pieces.contains(piece.tdb);
            const ImU32 color = bound ? IM_COL32(95, 175, 215, 220) : IM_COL32(235, 165, 65, 235);
            for (std::size_t i = 1; i < piece.line.size(); ++i)
                dl->AddLine(screen(piece.line[i - 1][0], piece.line[i - 1][1]),
                            screen(piece.line[i][0], piece.line[i][1]), color, 1.8f);
        }
        for (const auto& node : track.nodes) {
            if (!node.junction) continue;
            const auto p = screen(node.x, node.z);
            dl->AddCircleFilled(p, 3.4f, IM_COL32(240, 220, 125, 255));
            char node_label[24]{};
            std::snprintf(node_label, sizeof(node_label), "СТР %u", node.tdb);
            dl->AddText(ImVec2(p.x + 4.0f, p.y - 10.0f), IM_COL32(235, 220, 155, 230), node_label);
        }
        // Platform and siding marks are part of the same route-derived
        // topology; display them as station/track labels on the schematic.
        for (const auto& mark : track.marks) {
            for (const auto& span : mark.spans) {
                if (span.piece >= track.pieces.size()) continue;
                const auto a = track.point(span.piece, span.from);
                const auto b = track.point(span.piece, span.to);
                const auto pa = screen(a[0], a[1]);
                const auto pb = screen(b[0], b[1]);
                dl->AddLine(pa, pb, mark.kind == sg::RouteTrack::Mark::Kind::platform
                    ? IM_COL32(175, 125, 220, 220) : IM_COL32(145, 155, 170, 190), 3.0f);
                const auto middle = track.point(span.piece, (span.from + span.to) * 0.5);
                const auto pm = screen(middle[0], middle[1]);
                const std::string text = !mark.station.empty() ? mark.station + " · " + mark.text : mark.text;
                if (!text.empty()) dl->AddText(ImVec2(pm.x + 3.0f, pm.y - 13.0f),
                    IM_COL32(210, 190, 235, 255), text.c_str());
            }
        }
        const auto item_units = openrts::formats::rts_signal_units(network->database(), database);
        for (const auto& signal : track.signals) {
            if (signal.piece >= track.pieces.size()) continue;
            const auto point = track.point(signal.piece, signal.offset);
            const auto p = screen(point[0], point[1]);
            std::int32_t unit_index = -1;
            for (const auto item : signal.items)
                if (item < item_units.size() && item_units[item] >= 0) { unit_index = item_units[item]; break; }
            const bool selected = unit_index >= 0 && unit_index == selected_signal_unit;
            if (selected) dl->AddCircle(p, 9.0f, IM_COL32(255, 235, 120, 255), 0, 2.0f);
            dl->AddCircleFilled(p, 4.5f, IM_COL32(245, 95, 95, 255));
            const auto& label = unit_index >= 0 && static_cast<std::size_t>(unit_index) < database.signal_units.size()
                ? database.signal_units[static_cast<std::size_t>(unit_index)].name : signal.name;
            if (!label.empty())
                dl->AddText(ImVec2(p.x + 4.0f, p.y - 12.0f), IM_COL32(255, 225, 225, 255), label.c_str());
            if (unit_index >= 0 && ImGui::IsMouseHoveringRect(ImVec2(p.x - 9.0f, p.y - 9.0f),
                    ImVec2(p.x + 9.0f, p.y + 9.0f)) && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                selected_signal_unit = unit_index;
                const auto& unit = database.signal_units[static_cast<std::size_t>(unit_index)];
                std::snprintf(signal_name.data(), signal_name.size(), "%s", unit.name.c_str());
                std::snprintf(signal_aspect.data(), signal_aspect.size(), "%s", unit.default_aspect.c_str());
                ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            }
        }
        // LevelCr objects are placed on the same TDB geometry as the server.
        // Click a marker to include/exclude its WORLD UID from the group edit.
        for (const auto& [uid, tdb_node, distance] : line->level_crossings) {
            for (std::size_t pi = 0; pi < track.pieces.size(); ++pi) {
                const auto& piece = track.pieces[pi];
                if (piece.tdb != tdb_node || piece.line.size() < 2) continue;
                const auto point = track.point(static_cast<std::uint32_t>(pi), distance);
                const auto p = screen(point[0], point[1]);
                const auto setting = std::find_if(database.crossing_settings.begin(), database.crossing_settings.end(),
                    [&](const auto& value) { return value.uid == uid; });
                const bool is_line = setting != database.crossing_settings.end() && setting->kind == 1;
                const bool selected = selected_crossings.contains(uid);
                const ImU32 color = is_line ? IM_COL32(255, 175, 55, 255) : IM_COL32(75, 210, 155, 255);
                if (selected) dl->AddCircle(p, 10.0f, IM_COL32(255, 245, 125, 255), 0, 2.5f);
                dl->AddCircleFilled(p, 6.0f, color);
                char label[32]{};
                std::snprintf(label, sizeof(label), "#%u", uid);
                dl->AddText(ImVec2(p.x + 7.0f, p.y + 4.0f), IM_COL32(245, 245, 245, 255), label);
                if (ImGui::IsMouseHoveringRect(ImVec2(p.x - 10.0f, p.y - 10.0f),
                                               ImVec2(p.x + 10.0f, p.y + 10.0f)) &&
                    ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                    if (!selected_crossings.erase(uid)) selected_crossings.insert(uid);
                    ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                }
                break;
            }
        }
        dl->PopClipRect();
        if (ImGui::IsItemHovered()) {
            ImGui::BeginTooltip();
            ImGui::Text("Блакитний — ділянки, прив\x27язані до міжстанційного графа.");
            ImGui::Text("Помаранчевий — ділянки TDB, які не потрапили до жодного розпізнаного перегону.");
            ImGui::Text("Жовті вузли — стрілки; червоні точки — сигнали.");
            ImGui::EndTooltip();
        }
        ImGui::Separator();
        ImGui::Text("Редагування сигналу на схемі");
        if (selected_signal_unit >= 0 && static_cast<std::size_t>(selected_signal_unit) < database.signal_units.size()) {
            auto& unit = database.signal_units[static_cast<std::size_t>(selected_signal_unit)];
            bool edited = false;
            ImGui::SetNextItemWidth(220.0f);
            edited |= ImGui::InputText("Літера сигналу", signal_name.data(), signal_name.size());
            ImGui::SameLine();
            ImGui::SetNextItemWidth(150.0f);
            edited |= ImGui::InputText("DefaultAspect", signal_aspect.data(), signal_aspect.size());
            ImGui::SameLine();
            edited |= ImGui::InputScalar("NumSigItems", ImGuiDataType_U32, &unit.items);
            ImGui::SameLine();
            edited |= ImGui::InputScalar("UnitFlags", ImGuiDataType_U32, &unit.flags);
            if (edited) {
                unit.name = signal_name.data();
                unit.default_aspect = signal_aspect.data();
                changed = true;
            }
            ImGui::SameLine();
            ImGui::TextDisabled("RTSDB SignalUnit #%d", selected_signal_unit);
        } else {
            ImGui::TextDisabled("Клацніть червоний сигнал на схемі, щоб редагувати його RTSDB SignalUnit.");
        }
        ImGui::Separator();
        ImGui::Text("Редагування переїздів безпосередньо на схемі");
        ImGui::TextDisabled("Зелений маркер — станційний · помаранчевий — перегінний · жовте кільце — вибраний. Клацніть кілька UID на схемі.");
        ImGui::Text("Вибрано переїздів: %zu", selected_crossings.size());
        ImGui::SetNextItemWidth(260.0f);
        ImGui::InputText("Група переїздів", crossing_group_name.data(), crossing_group_name.size());
        ImGui::SameLine();
        const char* crossing_kinds[] = {"Станційний", "Перегінний"};
        ImGui::SetNextItemWidth(150.0f);
        ImGui::Combo("Тип", &crossing_kind, crossing_kinds, 2);
        ImGui::SameLine();
        ImGui::BeginDisabled(selected_crossings.empty());
        if (ImGui::Button("Застосувати до вибраних")) {
            for (const auto uid : selected_crossings) {
                auto found = std::find_if(database.crossing_settings.begin(), database.crossing_settings.end(),
                    [&](const auto& value) { return value.uid == uid; });
                if (found == database.crossing_settings.end()) {
                    database.crossing_settings.push_back({uid, crossing_group_name.data(), static_cast<std::uint8_t>(crossing_kind)});
                } else {
                    found->group = crossing_group_name.data();
                    found->kind = static_cast<std::uint8_t>(crossing_kind);
                }
            }
            changed = true;
        }
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (ImGui::Button("Зняти групу / тип")) {
            for (const auto uid : selected_crossings) {
                database.crossing_settings.erase(std::remove_if(database.crossing_settings.begin(), database.crossing_settings.end(),
                    [&](const auto& value) { return value.uid == uid; }), database.crossing_settings.end());
            }
            changed = true;
        }
        if (ImGui::CollapsingHeader("Налаштування всіх переїздів", ImGuiTreeNodeFlags_DefaultOpen)) {
            if (ImGui::BeginTable("crossing_settings_table", 4,
                    ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable |
                    ImGuiTableFlags_ScrollY, ImVec2(0, 180))) {
                ImGui::TableSetupColumn("WORLD UID", ImGuiTableColumnFlags_WidthFixed, 100.0f);
                ImGui::TableSetupColumn("Група");
                ImGui::TableSetupColumn("Тип", ImGuiTableColumnFlags_WidthFixed, 130.0f);
                ImGui::TableSetupColumn("Вибір", ImGuiTableColumnFlags_WidthFixed, 90.0f);
                ImGui::TableHeadersRow();
                for (const auto& [uid, node, distance] : line->level_crossings) {
                    auto found = std::find_if(database.crossing_settings.begin(), database.crossing_settings.end(),
                        [&](const auto& value) { return value.uid == uid; });
                    ImGui::PushID(static_cast<int>(uid));
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn(); ImGui::Text("%u", uid);
                    ImGui::TableNextColumn(); ImGui::TextUnformatted(found == database.crossing_settings.end() || found->group.empty() ? "—" : found->group.c_str());
                    ImGui::TableNextColumn(); ImGui::TextUnformatted(found == database.crossing_settings.end() ? "Не задано" : found->kind == 0 ? "Станційний" : "Перегінний");
                    ImGui::TableNextColumn();
                    if (ImGui::SmallButton(selected_crossings.contains(uid) ? "Зняти" : "Вибрати")) {
                        if (!selected_crossings.erase(uid)) selected_crossings.insert(uid);
                    }
                    ImGui::PopID();
                }
                ImGui::EndTable();
            }
        }
        if (unbound > 0 && ImGui::CollapsingHeader("Нерозпізнані ділянки TDB — не приховувати")) {
            if (ImGui::BeginTable("##unbound_tdb_pieces", 5,
                    ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY |
                    ImGuiTableFlags_Resizable, ImVec2(0, 220))) {
                ImGui::TableSetupColumn("TDB vector node");
                ImGui::TableSetupColumn("Довжина, м");
                ImGui::TableSetupColumn("Точок геометрії");
                ImGui::TableSetupColumn("Початок X/Z");
                ImGui::TableSetupColumn("Кінець X/Z");
                ImGui::TableHeadersRow();
                for (const auto& piece : track.pieces) {
                    if (binding.pieces.contains(piece.tdb)) continue;
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn(); ImGui::Text("%u", piece.tdb);
                    ImGui::TableNextColumn(); ImGui::Text("%.1f", piece.length);
                    ImGui::TableNextColumn(); ImGui::Text("%zu", piece.line.size());
                    ImGui::TableNextColumn();
                    if (!piece.line.empty()) ImGui::Text("%.1f / %.1f", piece.line.front()[0], piece.line.front()[1]);
                    else ImGui::TextUnformatted("—");
                    ImGui::TableNextColumn();
                    if (!piece.line.empty()) ImGui::Text("%.1f / %.1f", piece.line.back()[0], piece.line.back()[1]);
                    else ImGui::TextUnformatted("—");
                }
                ImGui::EndTable();
            }
        }
    }

    void draw_station_diagrams() {
        if (!line) return;
        const auto& in = *infra();
        ImGui::Text("Схеми станцій побудовані тим самим RouteLine, що й сервер OpenRTS.");
        ImGui::TextDisabled("Виберіть сигнал, стрілку або ділянку на схемі для перегляду її ключа.");
        for (std::size_t i = 0; i < line->diagrams.size() && i < in.stations.size(); ++i) {
            const auto& station_diagram = line->diagrams[i];
            if (!station_diagram.made) continue;
            const auto& layout = station_diagram.built.layout;
            const std::string title = in.stations[i].name + "##station_diagram_" + std::to_string(i);
            if (!ImGui::CollapsingHeader(title.c_str(), i == 0 ? ImGuiTreeNodeFlags_DefaultOpen : 0)) continue;
            const float width = std::max(480.0f, ImGui::GetContentRegionAvail().x);
            const float height = 330.0f;
            const ImVec2 top_left = ImGui::GetCursorScreenPos();
            ImGui::InvisibleButton(("##station_diagram_canvas_" + std::to_string(i)).c_str(), ImVec2(width, height));
            const ImRect rect(top_left, ImVec2(top_left.x + width, top_left.y + height));
            diagram::LiveState live;
            diagram::DrawOptions options;
            options.style = diagram::Style::relay;
            options.section_names = true;
            options.track_numbers = true;
            options.stretches = true;
            options.platforms = true;
            options.background = IM_COL32(18, 25, 34, 255);
            options.view = std::array<double, 4>{layout.view[0], layout.view[1], layout.view[2], layout.view[3]};
            diagram::Interaction interaction;
            diagram::draw(ImGui::GetWindowDrawList(), rect, layout, live, options, &interaction);
            if (interaction.clicked) {
                const char* kind = interaction.clicked->kind == diagram::PickKind::signal ? "Сигнал"
                    : interaction.clicked->kind == diagram::PickKind::switch_ ? "Стрілка"
                    : interaction.clicked->kind == diagram::PickKind::section ? "Ділянка" : "Поїзд";
                selected_diagram_object = std::string(kind) + ": " + interaction.clicked->key;
            }
            if (interaction.right_clicked) {
                const char* kind = interaction.right_clicked->kind == diagram::PickKind::signal ? "Сигнал"
                    : interaction.right_clicked->kind == diagram::PickKind::switch_ ? "Стрілка"
                    : interaction.right_clicked->kind == diagram::PickKind::section ? "Ділянка" : "Поїзд";
                selected_diagram_object = std::string(kind) + ": " + interaction.right_clicked->key;
            }
            ImGui::Spacing();
        }
        if (!selected_diagram_object.empty())
            ImGui::Text("Вибраний елемент схеми: %s", selected_diagram_object.c_str());
    }

    void draw() {
        ImGui::SetNextWindowSize(ImVec2(1180, 780), ImGuiCond_FirstUseEver);
        ImGui::Begin("openRTS · Редактор графа АБ / НАБ");
        ImGui::Text("Маршрутна інфраструктура · редагування системи блокування перегонів");
        ImGui::Separator();
        ImGui::TextUnformatted("Папка RTS:");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(420);
        static char root_text[2048]{};
        const auto root_utf8 = root.u8string();
        const std::string r(reinterpret_cast<const char*>(root_utf8.data()), root_utf8.size());
        if (root_text[0] == '\0' && !r.empty()) std::snprintf(root_text, sizeof(root_text), "%s", r.c_str());
        if (ImGui::InputText("##root", root_text, sizeof(root_text))) {
            root = openrts::core::utf8_path(root_text);
            scan_routes();
        }
        ImGui::SameLine();
        if (ImGui::Button("Огляд...")) {
            if (auto selected = choose_folder()) {
                root = *selected;
                const auto u = root.u8string();
                const std::string value(reinterpret_cast<const char*>(u.data()), u.size());
                std::snprintf(root_text, sizeof(root_text), "%s", value.c_str());
                scan_routes();
            }
        }
        ImGui::SameLine();
        ImGui::SetNextItemWidth(250);
        const char* current = route.empty() ? "(виберіть маршрут)" : route.c_str();
        if (ImGui::BeginCombo("Маршрут", current)) {
            for (const auto& name : routes) {
                const bool selected = route == name;
                if (ImGui::Selectable(name.c_str(), selected)) route = name;
                if (selected) ImGui::SetItemDefaultFocus();
            }
            ImGui::EndCombo();
        }
        ImGui::SameLine();
        if (ImGui::Button("Відкрити / перебудувати")) load();
        ImGui::SameLine();
        ImGui::BeginDisabled(!loaded || !changed);
        if (ImGui::Button("Зберегти .rtsdb")) save();
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::BeginDisabled(!loaded);
        if (ImGui::Button("Скасувати зміни")) load();
        ImGui::EndDisabled();
        if (!error.empty()) ImGui::TextWrapped("%s", error.c_str());
        if (!loaded) {
            ImGui::Separator();
            ImGui::TextWrapped("Виберіть папку RTS та маршрут у ROUTES. Редактор читає TDB і .rtsdb, показує визначені перегони та дозволяє задати АБ або НАБ окремо для кожної колії. Перед збереженням створюється .rtsdb.bak.");
            ImGui::End();
            return;
        }
        ImGui::Separator();
        ImGui::BeginChild("graph_area", ImVec2(0, 380), true);
        draw_graph();
        ImGui::EndChild();

        if (ImGui::CollapsingHeader("Повна схема всіх колій TDB (включно з відгалуженнями та нерозпізнаними ділянками)",
                                    ImGuiTreeNodeFlags_DefaultOpen)) {
            draw_full_track_map();
        }

        if (ImGui::CollapsingHeader("Повні станційні схеми сервера (колії, стрілки, сигнали, ділянки, переїзди)",
                                    ImGuiTreeNodeFlags_DefaultOpen)) {
            draw_station_diagrams();
        }
        ImGui::Separator();
        const auto& in = *infra();
        ImGui::Text("Таблиця перегонів і систем блокування");
        if (ImGui::BeginTable("block_systems_table", 8,
                ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable |
                ImGuiTableFlags_ScrollX | ImGuiTableFlags_SizingStretchProp)) {
            ImGui::TableSetupColumn("№", ImGuiTableColumnFlags_WidthFixed, 34.0f);
            ImGui::TableSetupColumn("Станція А");
            ImGui::TableSetupColumn("Станція Б");
            ImGui::TableSetupColumn("Колія", ImGuiTableColumnFlags_WidthFixed, 70.0f);
            ImGui::TableSetupColumn("Система блокування", ImGuiTableColumnFlags_WidthStretch, 1.7f);
            ImGui::TableSetupColumn("Сигнали АБ", ImGuiTableColumnFlags_WidthFixed, 75.0f);
            ImGui::TableSetupColumn("Ознаки НАБ", ImGuiTableColumnFlags_WidthFixed, 75.0f);
            ImGui::TableSetupColumn("Редагування", ImGuiTableColumnFlags_WidthFixed, 92.0f);
            ImGui::TableHeadersRow();
            for (std::size_t si = 0; si < in.stretches.size(); ++si) {
                const auto& stretch = in.stretches[si];
                for (std::size_t ti = 0; ti < stretch.tracks.size(); ++ti) {
                    const auto& track = stretch.tracks[ti];
                    ImGui::PushID(static_cast<int>(si * 1024 + ti));
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::Text("%zu", si + 1);
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(station_name(in, stretch.a).c_str());
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(station_name(in, stretch.b).c_str());
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(track.name.c_str());
                    ImGui::TableNextColumn();
                    int mode = override_mode(si, ti);
                    const char* modes[] = {"Авто", "АБ", "НАБ"};
                    ImGui::SetNextItemWidth(-1.0f);
                    if (ImGui::Combo("##system", &mode, modes, 3)) set_mode(si, ti, mode);
                    ImGui::TableNextColumn();
                    ImGui::Text("%u", track.automatic_signal_count);
                    ImGui::TableNextColumn();
                    ImGui::Text("%u", track.nab_signal_count);
                    ImGui::TableNextColumn();
                    if (ImGui::SmallButton("Налаштувати")) {
                        selected_stretch = si;
                        selected_track = ti;
                    }
                    ImGui::PopID();
                }
            }
            ImGui::EndTable();
        }
        ImGui::Separator();
        ImGui::Text("Налаштування вибраного перегону");
        if (selected_stretch < in.stretches.size()) {
            const auto& s = in.stretches[selected_stretch];
            ImGui::Text("%s  —  %s", station_name(in, s.a).c_str(), station_name(in, s.b).c_str());
            for (std::size_t ti = 0; ti < s.tracks.size(); ++ti) {
                const auto& t = s.tracks[ti];
                ImGui::PushID(static_cast<int>(ti));
                if (ImGui::Selectable(("Колія " + t.name).c_str(), selected_track == ti, ImGuiSelectableFlags_SpanAllColumns, ImVec2(110, 0)))
                    selected_track = ti;
                ImGui::SameLine();
                const int mode = override_mode(selected_stretch, ti);
                const char* modes[] = {"Авто — за даними маршруту", "АБ — автоматичне блокування", "НАБ — напівавтоматичне блокування"};
                int selected_mode = mode;
                ImGui::SetNextItemWidth(390);
                if (ImGui::Combo("##block_mode", &selected_mode, modes, 3)) set_mode(selected_stretch, ti, selected_mode);
                ImGui::SameLine();
                ImGui::Text("Сигнали АБ: %u · НАБ задається у .rtsdb", t.automatic_signal_count, t.nab_signal_count);
                ImGui::PopID();
            }
        }
        ImGui::Separator();
        ImGui::Text("НАБ — таблиця параметрів обох напрямків вибраної колії");
        if (selected_stretch < in.stretches.size() && selected_track < in.stretches[selected_stretch].tracks.size()) {
            const auto& selected = in.stretches[selected_stretch];
            const auto& selected_track_data = selected.tracks[selected_track];
            const std::string from[2] = {
                station_name(in, selected.a),
                station_name(in, selected.b)
            };
            const std::string to[2] = {from[1], from[0]};
            std::size_t row_index[2]{};
            for (std::size_t d = 0; d < 2; ++d) {
                auto it = std::find_if(database.nab_directions.begin(), database.nab_directions.end(), [&](const auto& value) {
                    return setting_key(value.station_from) == setting_key(from[d]) &&
                           setting_key(value.station_to) == setting_key(to[d]) &&
                           setting_key(value.track) == setting_key(selected_track_data.name);
                });
                if (it == database.nab_directions.end()) {
                    database.nab_directions.push_back({from[d], to[d], selected_track_data.name});
                    it = std::prev(database.nab_directions.end());
                    changed = true;
                }
                row_index[d] = static_cast<std::size_t>(std::distance(database.nab_directions.begin(), it));
            }
            static char entry[2][128]{}, exit_signal[2][128]{};
            static char editor_key[2][512]{};
            static std::uint32_t first[2]{0xFFFFFFFFu, 0xFFFFFFFFu};
            static std::uint32_t second[2]{0xFFFFFFFFu, 0xFFFFFFFFu};
            static std::uint32_t pedal[2]{0xFFFFFFFFu, 0xFFFFFFFFu};
            if (ImGui::BeginTable("nab_direction_settings", 7,
                    ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable |
                    ImGuiTableFlags_ScrollX | ImGuiTableFlags_SizingStretchProp)) {
                ImGui::TableSetupColumn("Напрямок", ImGuiTableColumnFlags_WidthStretch, 1.2f);
                ImGui::TableSetupColumn("Вхідний сигнал", ImGuiTableColumnFlags_WidthStretch, 1.0f);
                ImGui::TableSetupColumn("Вихідний сигнал", ImGuiTableColumnFlags_WidthStretch, 1.0f);
                ImGui::TableSetupColumn("1ІД · ID кола", ImGuiTableColumnFlags_WidthFixed, 112.0f);
                ImGui::TableSetupColumn("2ІД · ID кола", ImGuiTableColumnFlags_WidthFixed, 112.0f);
                ImGui::TableSetupColumn("Педаль · ID", ImGuiTableColumnFlags_WidthFixed, 112.0f);
                ImGui::TableSetupColumn("Стан", ImGuiTableColumnFlags_WidthFixed, 112.0f);
                ImGui::TableHeadersRow();
                for (std::size_t d = 0; d < 2; ++d) {
                    auto& config = database.nab_directions[row_index[d]];
                    char key[512]{};
                    std::snprintf(key, sizeof(key), "%s|%s|%s", from[d].c_str(), to[d].c_str(), selected_track_data.name.c_str());
                    if (std::strcmp(editor_key[d], key) != 0) {
                        std::snprintf(editor_key[d], sizeof(editor_key[d]), "%s", key);
                        std::snprintf(entry[d], sizeof(entry[d]), "%s", config.entry_signal.c_str());
                        std::snprintf(exit_signal[d], sizeof(exit_signal[d]), "%s", config.exit_signal.c_str());
                        first[d] = config.first_circuit;
                        second[d] = config.second_circuit;
                        pedal[d] = config.arrival_pedal;
                    }
                    bool edited = false;
                    ImGui::PushID(static_cast<int>(d));
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::Text("%s → %s", from[d].c_str(), to[d].c_str());
                    ImGui::Text("Колія %s", selected_track_data.name.c_str());
                    ImGui::TableNextColumn();
                    ImGui::SetNextItemWidth(-1.0f);
                    edited |= ImGui::InputText("##entry", entry[d], sizeof(entry[d]));
                    ImGui::TableNextColumn();
                    ImGui::SetNextItemWidth(-1.0f);
                    edited |= ImGui::InputText("##exit", exit_signal[d], sizeof(exit_signal[d]));
                    ImGui::TableNextColumn();
                    ImGui::SetNextItemWidth(-1.0f);
                    edited |= ImGui::InputScalar("##first", ImGuiDataType_U32, &first[d], nullptr, nullptr, "%08X");
                    ImGui::TableNextColumn();
                    ImGui::SetNextItemWidth(-1.0f);
                    edited |= ImGui::InputScalar("##second", ImGuiDataType_U32, &second[d], nullptr, nullptr, "%08X");
                    ImGui::TableNextColumn();
                    ImGui::SetNextItemWidth(-1.0f);
                    edited |= ImGui::InputScalar("##pedal", ImGuiDataType_U32, &pedal[d], nullptr, nullptr, "%08X");
                    ImGui::TableNextColumn();
                    if (edited) {
                        config.entry_signal = entry[d];
                        config.exit_signal = exit_signal[d];
                        config.first_circuit = first[d];
                        config.second_circuit = second[d];
                        config.arrival_pedal = pedal[d];
                        changed = true;
                    }
                    const bool valid = !config.entry_signal.empty() && !config.exit_signal.empty() &&
                        config.first_circuit != 0xFFFFFFFFu && config.second_circuit != 0xFFFFFFFFu &&
                        config.first_circuit != config.second_circuit && config.arrival_pedal != 0xFFFFFFFFu;
                    ImGui::TextColored(valid ? ImVec4(0.35f, 0.85f, 0.48f, 1.0f)
                                              : ImVec4(1.0f, 0.68f, 0.25f, 1.0f),
                                       valid ? "Заповнено" : "Не повністю");
                    ImGui::PopID();
                }
                ImGui::EndTable();
            }
            ImGui::TextWrapped("ID вводяться у шістнадцятковому форматі (TrItem ID з TDB); FFFFFFFF — об'єкт не задано. Для збереження НАБ мають бути заповнені обидва напрямки.");
        }
        ImGui::Text("Легенда: зелений — АБ за маршрутом; синій — примусово АБ; жовтий — НАБ; * — ручне налаштування.");
        ImGui::Text("Після збереження перезапустіть сервер або перебудуйте лінію, щоб застосувати зміни.");
        ImGui::End();
    }
};

int run_graphical_editor(int argc, char** argv) {
    NabEditorApp app;
    if (argc > 1) app.root = openrts::core::utf8_path(argv[1]);
    if (argc > 2) app.route = argv[2];
    if (app.root.empty()) {
        if (const auto registered = openrts::core::registered_installation()) app.root = *registered;
    }
    app.scan_routes();
    if (!glfwInit()) {
        MessageBoxW(nullptr, L"Не вдалося ініціалізувати графічну підсистему GLFW.", L"Редактор АБ / НАБ", MB_ICONERROR);
        return 3;
    }
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 0);
    glfwWindowHint(GLFW_MAXIMIZED, GLFW_TRUE);
    GLFWwindow* window = glfwCreateWindow(1280, 850, "openRTS · Редактор графа АБ / НАБ", nullptr, nullptr);
    if (!window) { glfwTerminate(); return 3; }
    glfwMakeContextCurrent(window);
    glfwSwapInterval(1);
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    // The default ImGui bitmap font has no Ukrainian/Cyrillic glyphs.
    // Use the standard Windows UI font so the whole editor is readable.
    ImFontConfig font_config{};
    font_config.OversampleH = 2;
    io.Fonts->AddFontFromFileTTF("C:/Windows/Fonts/segoeui.ttf", 18.0f,
                                 &font_config, io.Fonts->GetGlyphRangesCyrillic());
    ImGui::StyleColorsDark();
    ImGui::GetStyle().ScaleAllSizes(1.15f);
    ImGui_ImplGlfw_InitForOpenGL(window, true);
    ImGui_ImplOpenGL3_Init("#version 130");
    while (!glfwWindowShouldClose(window)) {
        glfwPollEvents();
        ImGui_ImplOpenGL3_NewFrame();
        ImGui_ImplGlfw_NewFrame();
        ImGui::NewFrame();
        app.draw();
        ImGui::Render();
        int w = 0, h = 0;
        glfwGetFramebufferSize(window, &w, &h);
        glViewport(0, 0, w, h);
        glClearColor(0.055f, 0.065f, 0.08f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
        glfwSwapBuffers(window);
    }
    if (app.changed) {
        const int answer = MessageBoxW(nullptr, L"Є незбережені зміни. Зберегти їх перед виходом?", L"Редактор АБ / НАБ", MB_YESNO | MB_ICONQUESTION);
        if (answer == IDYES) app.save();
    }
    ImGui_ImplOpenGL3_Shutdown();
    ImGui_ImplGlfw_Shutdown();
    ImGui::DestroyContext();
    glfwDestroyWindow(window);
    glfwTerminate();
    return 0;
}
#endif


#ifndef OPENRTS_NAB_EDITOR_GUI
int main(int argc, char** argv) {
    openrts::core::Utf8CommandLine command_line(argc, argv);
    openrts::core::utf8_console();
    if (argc < 3) {
        std::cerr << "Використання: openrts-nab-editor <папка-гри> <папка-маршруту-в-ROUTES>\n"
                     "Наприклад: openrts-nab-editor D:\\RTS Savelovo_2_OR\n";
        return 2;
    }

    const fs::path root = openrts::core::utf8_path(argv[1]);
    const std::string route = argv[2];
    std::error_code ec;
    if (!fs::is_directory(root / "ROUTES", ec)) {
        std::cerr << "Не знайдено папку ROUTES у: " << root.string() << "\n";
        return 1;
    }

    openrts::core::Vfs vfs;
    openrts::core::mount_installation(vfs, root, openrts::core::load_installation_config(root));
    vfs.build_index();
    const auto route_path = openrts::core::VirtualPath::parse("ROUTES/" + route);
    if (!route_path) {
        std::cerr << "Некоректний шлях маршруту.\n";
        return 1;
    }

    std::string error;
    const auto network = openrts::simulation::TrackNetwork::load(vfs, *route_path, &error);
    if (!network) {
        std::cerr << "Не вдалося прочитати TDB маршруту: " << error << "\n";
        return 1;
    }
    const auto db_path = openrts::formats::route_database_file(vfs, *route_path);
    if (!db_path) {
        std::cerr << "У маршруті немає .rtsdb. Спочатку додайте його до папки маршруту.\n";
        return 1;
    }
    const auto origin = vfs.origin(*db_path);
    if (!origin || origin->archive) {
        std::cerr << "Редагування .rtsdb усередині ZIP/пакета не підтримується. Розпакуйте маршрут у ROUTES.\n";
        return 1;
    }
    const auto original = vfs.read(*db_path, &error);
    if (!original) {
        std::cerr << "Не вдалося прочитати .rtsdb: " << error << "\n";
        return 1;
    }

    auto database = openrts::formats::parse_route_database(*original);
    if (!database.ok()) {
        std::cerr << "Помилка формату .rtsdb: " << database.error << "\n";
        return 1;
    }
    auto built = sg::build_route_line(*network, database);
    if (!built.ok()) {
        const auto route_track = sg::route_track(*network, database);
        const auto stations = sg::derive_stations(route_track, *network, database);
        std::cerr << "Не вдалося побудувати перегони: " << built.error << "\n"
                  << "Діагностика: вузлів колії " << route_track.nodes.size()
                  << ", ділянок " << route_track.pieces.size()
                  << ", сигналів " << route_track.signals.size()
                  << ", розпізнаних станцій " << stations.stations.size() << ".\n";
        for (const auto& station : stations.stations)
            std::cerr << "  Станція: " << station.name << ", колій: " << station.tracks.size() << "\n";
        for (const auto& item : stations.unparsed) std::cerr << "  Не розпізнано: " << item << "\n";
        for (const auto& note : stations.notes) std::cerr << "  Примітка: " << note << "\n";
        std::cerr << "Файл .rtsdb не змінено: редактор не визначив межі перегонів.\n";
        return 1;
    }

    const auto& in = *built.line->infra;
    auto settings = database.block_systems;
    bool changed = false;
    std::cout << "\nРедактор графа НАБ/АБ: " << route
              << "\nВиберіть номер перегону для редагування."
              << "\nУ режимі редагування: 0 — автоматично/за ознаками маршруту, 1 — АБ, 2 — НАБ."
              << "\nКоманди: G — показати граф, S — зберегти, Q — вихід без збереження.\n";

    for (;;) {
        show_graph(in, settings);
        std::cout << "\nПерегін [номер/G/S/Q]: " << std::flush;
        std::string answer;
        if (!std::getline(std::cin, answer)) break;
        if (answer == "q" || answer == "Q") {
            std::cout << (changed ? "Зміни не збережені.\n" : "Вихід без змін.\n");
            return 0;
        }
        if (answer == "g" || answer == "G" || answer.empty()) continue;
        if (answer == "s" || answer == "S") {
            if (!changed) {
                std::cout << "Змін немає. Файл не перезаписувався.\n";
                continue;
            }
            if (save_database(origin->location, *original, database)) return 0;
            return 1;
        }

        char* end = nullptr;
        const auto index = std::strtoul(answer.c_str(), &end, 10);
        if (!end || *end != '\0' || index == 0 || index > in.stretches.size()) {
            std::cout << "Невірний номер перегону.\n";
            continue;
        }

        const auto& stretch = in.stretches[index - 1];
        const auto a = station_name(in, stretch.a);
        const auto b = station_name(in, stretch.b);
        std::cout << "\nПерегін " << a << " — " << b << "\n";
        for (const auto& track : stretch.tracks) {
            const auto found = std::find_if(settings.begin(), settings.end(), [&](const auto& s) {
                return same_ends(s, a, b, track.name);
            });
            const auto current = found == settings.end() ? track.block_system
                : found->system == 0 ? sg::StretchBlockSystem::automatic : sg::StretchBlockSystem::semi_automatic;
            std::cout << "\nКолія " << track.name << " | зараз " << system_name(current)
                      << " | сигнали АБ " << track.automatic_signal_count
                      << " | ознаки НАБ " << track.nab_signal_count
                      << "\nНовий режим [0/1/2, Enter — без змін]: " << std::flush;
            std::string mode;
            if (!std::getline(std::cin, mode)) return 0;
            if (mode.empty()) continue;
            if (mode != "0" && mode != "1" && mode != "2") {
                std::cout << "Некоректний режим — залишено без змін.\n";
                continue;
            }
            std::erase_if(settings, [&](const auto& s) { return same_ends(s, a, b, track.name); });
            if (mode != "0")
                settings.push_back({a, b, track.name, static_cast<std::uint8_t>(mode == "1" ? 0 : 1)});
            changed = true;
        }
        database.block_systems = settings;
    }

    if (changed) {
        std::cout << "Зміни не збережені. Запустіть редактор знову та виберіть S для збереження.\n";
        return 1;
    }
    return 0;
}

#else
int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    int argc = 0;
    LPWSTR* wide_argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!wide_argv) return run_graphical_editor(0, nullptr);

    std::vector<std::string> utf8_storage(static_cast<std::size_t>(argc));
    std::vector<char*> argv(static_cast<std::size_t>(argc));
    for (int i = 0; i < argc; ++i) {
        const int bytes = WideCharToMultiByte(CP_UTF8, 0, wide_argv[i], -1, nullptr, 0, nullptr, nullptr);
        if (bytes <= 0) continue;
        auto& value = utf8_storage[static_cast<std::size_t>(i)];
        value.resize(static_cast<std::size_t>(bytes));
        WideCharToMultiByte(CP_UTF8, 0, wide_argv[i], -1, value.data(), bytes, nullptr, nullptr);
        value.pop_back();
        argv[static_cast<std::size_t>(i)] = value.data();
    }
    LocalFree(wide_argv);
    return run_graphical_editor(argc, argv.data());
}
#endif
