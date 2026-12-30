// The graphical MSTS -> openRTS route converter (Windows).
#include <openrts/route_convert/route_convert.hpp>
#include <openrts/project/build.hpp>
#include <openrts/project/project.hpp>
#include <openrts/core/installation.hpp>
#include <openrts/formats/track_database.hpp>
#include "../../common/diagram_canvas.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cwchar>
#include <optional>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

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

namespace fs = std::filesystem;

namespace {

std::string utf8(const fs::path& path) {
    const auto u = path.u8string();
    return std::string(reinterpret_cast<const char*>(u.data()), u.size());
}
fs::path from_utf8(const char* value) {
    const std::string s = value ? value : "";
    return fs::path(std::u8string(s.begin(), s.end()));
}

std::optional<fs::path> choose_folder(const wchar_t* title) {
    BROWSEINFOW bi{};
    bi.lpszTitle = title;
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    PIDLIST_ABSOLUTE id = SHBrowseForFolderW(&bi);
    if (!id) return std::nullopt;
    std::wstring value(32768, L'\0');
    const bool ok = SHGetPathFromIDListW(id, value.data()) != FALSE;
    CoTaskMemFree(id);
    if (!ok) return std::nullopt;
    value.resize(std::wcslen(value.c_str()));
    return fs::path(value);
}

struct App {
    char root_text[2048]{};
    char project_text[2048]{};
    std::vector<std::string> routes;
    std::string route;
    openrts::formats::TrackDatabase preview_tdb;
    openrts::tools::DiagramCanvasView preview_view;
    bool preview_loaded = false;
    bool with_mods = false;
    bool native_terrain = false;
    bool build_after = true;
    bool project_was_chosen = false;
    std::thread worker;
    std::atomic_bool running{false};
    std::atomic_size_t progress_done{0};
    std::atomic_size_t progress_total{0};
    std::mutex result_mutex;
    openrts::route_convert::Report report;
    std::string build_message;
    std::atomic_bool result_ready{false};

    ~App() { if (worker.joinable()) worker.join(); }

    fs::path root() const { return from_utf8(root_text); }
    fs::path project() const { return from_utf8(project_text); }

    void scan_routes() {
        routes.clear();
        std::error_code ec;
        const auto folder = root() / "ROUTES";
        if (!fs::is_directory(folder, ec)) return;
        for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec))
            if (it->is_directory(ec)) routes.push_back(utf8(it->path().filename()));
        std::sort(routes.begin(), routes.end());
        if (route.empty() && !routes.empty()) route = routes.front();
        if (!route.empty() && std::find(routes.begin(), routes.end(), route) == routes.end())
            routes.insert(routes.begin(), route);
        load_preview();
        if (!project_was_chosen && !route.empty()) {
            const auto suggested = openrts::project::default_projects_folder() / (route + "_openrts");
            const auto value = utf8(suggested);
            std::snprintf(project_text, sizeof(project_text), "%s", value.c_str());
        }
    }

    void load_preview() {
        preview_loaded = false;
        preview_tdb = {};
        if (root_text[0] == '\0' || route.empty()) return;
        const auto folder = root() / "ROUTES" / route;
        std::error_code ec;
        fs::path file = folder / (route + ".tdb");
        if (!fs::is_regular_file(file, ec)) {
            for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
                if (it->is_regular_file(ec) && it->path().extension() == ".tdb") {
                    if (!file.empty() && file != folder / (route + ".tdb")) { file.clear(); break; }
                    file = it->path();
                }
            }
        }
        if (file.empty() || !fs::is_regular_file(file, ec)) return;
        std::ifstream in(file, std::ios::binary);
        if (!in) return;
        const std::string bytes{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
        if (bytes.empty()) return;
        preview_tdb = openrts::formats::parse_track_database(bytes);
        preview_loaded = preview_tdb.ok();
        preview_view.zoom = 1.0f;
        preview_view.pan = ImVec2(0, 0);
    }

    void draw_preview() {
        if (!preview_loaded) {
            ImGui::TextDisabled("Схема TDB з'явиться після вибору маршруту, якщо поруч є однозначний .tdb.");
            return;
        }
        preview_view.draw_controls("route_converter_tdb");
        ImGui::TextDisabled("Схема вихідної інфраструктури TDB · колесо — масштаб · середня кнопка — переміщення · подвійне клацання — скинути вид.");
        const float width = std::max(500.0f, ImGui::GetContentRegionAvail().x);
        const float height = 270.0f;
        const ImVec2 origin = ImGui::GetCursorScreenPos();
        const bool hovered = preview_view.begin("##route_converter_tdb_scheme", ImVec2(width, height));
        auto* dl = ImGui::GetWindowDrawList();
        const ImVec2 lo = origin, hi(origin.x + width, origin.y + height);
        dl->AddRectFilled(lo, hi, IM_COL32(18, 25, 34, 255), 5.0f);
        dl->PushClipRect(lo, hi, true);
        const auto coord = [](std::int32_t tile, float local) {
            return static_cast<double>(tile) * 2048.0 + local;
        };
        struct Point { double x, z; };
        std::vector<std::vector<Point>> lines;
        double min_x=0, max_x=0, min_z=0, max_z=0;
        bool have=false;
        const auto add=[&](Point p) {
            if(!have){min_x=max_x=p.x;min_z=max_z=p.z;have=true;}
            else{min_x=std::min(min_x,p.x);max_x=std::max(max_x,p.x);min_z=std::min(min_z,p.z);max_z=std::max(max_z,p.z);}
        };
        for(const auto& node:preview_tdb.nodes) if(node.kind==openrts::formats::TrackNodeKind::vector && !node.sections.empty()){
            std::vector<Point> line;
            for(const auto& sec:node.sections){Point p{coord(sec.tile_x,sec.x),coord(sec.tile_z,sec.z)};line.push_back(p);add(p);}
            lines.push_back(std::move(line));
        }
        for(const auto& item:preview_tdb.items) if(item.has_position &&
            (item.kind==openrts::formats::TrackItemKind::signal || item.kind==openrts::formats::TrackItemKind::level_crossing))
            add({coord(item.tile_x,item.x),coord(item.tile_z,item.z)});
        if(have){
            if(max_x-min_x<1){min_x-=.5;max_x+=.5;} if(max_z-min_z<1){min_z-=.5;max_z+=.5;}
            const double fit=std::min((width-32.0)/(max_x-min_x),(height-32.0)/(max_z-min_z));
            const double scale=fit*preview_view.zoom;
            const double left=origin.x+(width-(max_x-min_x)*scale)*.5+preview_view.pan.x;
            const double top=origin.y+(height-(max_z-min_z)*scale)*.5+preview_view.pan.y;
            const auto screen=[&](Point p){return ImVec2(static_cast<float>(left+(p.x-min_x)*scale),static_cast<float>(top+(max_z-p.z)*scale));};
            for(const auto& line:lines) for(std::size_t i=1;i<line.size();++i)
                dl->AddLine(screen(line[i-1]),screen(line[i]),IM_COL32(105,180,220,220),1.8f);
            for(const auto& item:preview_tdb.items) if(item.has_position &&
                (item.kind==openrts::formats::TrackItemKind::signal || item.kind==openrts::formats::TrackItemKind::level_crossing)){
                const auto p=screen({coord(item.tile_x,item.x),coord(item.tile_z,item.z)});
                dl->AddCircleFilled(p,item.kind==openrts::formats::TrackItemKind::signal?4.0f:5.0f,
                    item.kind==openrts::formats::TrackItemKind::signal?IM_COL32(245,95,95,255):IM_COL32(245,175,65,255));
            }
        } else dl->AddText(ImVec2(origin.x+12,origin.y+12),IM_COL32(235,190,110,255),"TDB не містить координат колійних векторів.");
        dl->PopClipRect();
        if(hovered){ImGui::BeginTooltip();ImGui::TextUnformatted("Блакитні лінії — колійні вектори · червоні точки — сигнали · помаранчеві — переїзди.");ImGui::EndTooltip();}
    }

    void start() {
        if (running || root_text[0] == '\0' || route.empty() || project_text[0] == '\0') return;
        if (worker.joinable()) worker.join();
        openrts::route_convert::Options options;
        options.root = root();
        options.route = route;
        options.project = project();
        options.with_mods = with_mods;
        options.native_terrain = native_terrain;
        progress_done = 0;
        progress_total = 0;
        result_ready = false;
        build_message.clear();
        options.progress = [this](std::size_t done, std::size_t total) {
            progress_done.store(done);
            progress_total.store(total);
        };
        const bool build_now = build_after;
        running = true;
        worker = std::thread([this, options = std::move(options), build_now]() mutable {
            auto converted = openrts::route_convert::convert_route(options);
            std::string built;
            if (converted.ok() && build_now) {
                std::string error;
                const auto project = openrts::project::load_project(options.project, error);
                if (!project) {
                    built = "Проєкт створено, але не вдалося відкрити його для збирання: " + error;
                } else {
                    openrts::project::BuildOptions build_options{.installation = options.root};
                    const auto result = openrts::project::build_project(*project, build_options);
                    built = utf8(result.output) + ": " + std::to_string(result.built) + " створено, " +
                            std::to_string(result.skipped) + " без змін, " + std::to_string(result.failed) + " помилок";
                    if (!result.error.empty()) built += " · " + result.error;
                }
            }
            {
                std::lock_guard lock(result_mutex);
                report = std::move(converted);
                build_message = std::move(built);
                result_ready = true;
            }
            running = false;
        });
    }

    void draw() {
        ImGui::SetNextWindowSize(ImVec2(1080, 760), ImGuiCond_FirstUseEver);
        ImGui::Begin("openRTS · Конвертер маршрутів MSTS → RTS");
        ImGui::TextWrapped("Перетворення маршруту MSTS у проєкт OpenRTS. Вихідні файли MSTS не змінюються.");
        ImGui::Separator();

        ImGui::TextUnformatted("Коренева папка MSTS / RTS:");
        ImGui::SetNextItemWidth(-120);
        ImGui::InputText("##root", root_text, sizeof(root_text));
        ImGui::SameLine();
        if (ImGui::Button("Огляд##root")) {
            if (auto selected = choose_folder(L"Виберіть кореневу папку MSTS / RTS")) {
                const auto value = utf8(*selected);
                std::snprintf(root_text, sizeof(root_text), "%s", value.c_str());
                scan_routes();
            }
        }
        ImGui::SameLine();
        if (ImGui::Button("Оновити список")) scan_routes();

        ImGui::SetNextItemWidth(440);
        const char* selected_route = route.empty() ? "(виберіть маршрут)" : route.c_str();
        if (ImGui::BeginCombo("Маршрут у ROUTES", selected_route)) {
            for (const auto& name : routes) {
                const bool selected = route == name;
                if (ImGui::Selectable(name.c_str(), selected)) {
                    route = name;
                    load_preview();
                    if (!project_was_chosen) {
                        const auto suggested = utf8(openrts::project::default_projects_folder() / (route + "_openrts"));
                        std::snprintf(project_text, sizeof(project_text), "%s", suggested.c_str());
                    }
                }
                if (selected) ImGui::SetItemDefaultFocus();
            }
            ImGui::EndCombo();
        }

        ImGui::Spacing();
        ImGui::TextUnformatted("Папка вихідного проєкту:");
        ImGui::SetNextItemWidth(-120);
        ImGui::InputText("##project", project_text, sizeof(project_text));
        ImGui::SameLine();
        if (ImGui::Button("Огляд##project")) {
            if (auto selected = choose_folder(L"Виберіть або створіть папку вихідного проєкту")) {
                const auto value = utf8(*selected);
                std::snprintf(project_text, sizeof(project_text), "%s", value.c_str());
                project_was_chosen = true;
            }
        }

        ImGui::Spacing();
        ImGui::Checkbox("Врахувати встановлені модифікації (VFS)", &with_mods);
        ImGui::Checkbox("Перетворити MSTS terrain у власний формат OpenRTS", &native_terrain);
        ImGui::Checkbox("Після конвертації зібрати маршрут для гри", &build_after);
        ImGui::TextWrapped("Якщо в джерелі є .rtsdb, він переноситься без змін. Якщо його немає, створюється коректний порожній .rtsdb; назви сигналів і маршрути станцій не вгадуються з TDB або назв моделей.");

        ImGui::Separator();
        if (ImGui::CollapsingHeader("Графічна схема вихідного маршруту", ImGuiTreeNodeFlags_DefaultOpen)) draw_preview();
        ImGui::Separator();
        ImGui::BeginDisabled(running || root_text[0] == '\0' || route.empty() || project_text[0] == '\0');
        if (ImGui::Button("Почати конвертацію", ImVec2(240, 38))) start();
        ImGui::EndDisabled();
        if (running) {
            const auto total = progress_total.load();
            const auto done = progress_done.load();
            const float fraction = total ? static_cast<float>(done) / static_cast<float>(total) : 0.0f;
            ImGui::ProgressBar(fraction, ImVec2(-1, 0));
            ImGui::Text("Оброблено файлів: %zu / %zu", done, total);
        }
        if (worker.joinable() && !running) worker.join();

        if (result_ready) {
            std::lock_guard lock(result_mutex);
            ImGui::Separator();
            if (report.ok()) {
                ImGui::Text("Конвертацію завершено: %zu тайлів, %zu об'єктів, %zu файлів перенесено.",
                            report.tiles, report.objects, report.copied);
                if (report.rtsdb_preserved)
                    ImGui::Text("Базу маршруту перенесено без змін: %s", report.rtsdb_file.c_str());
                else if (report.rtsdb_created)
                    ImGui::Text("Створено порожню базу маршруту: %s", report.rtsdb_file.c_str());
                if (report.track_made)
                    ImGui::Text("Колійний граф: %zu елементів, %zu сигналів, %zu переїздів.",
                                report.track_pieces, report.track_signals, report.track_crossings);
                if (!report.track_error.empty()) ImGui::TextWrapped("Попередження TDB: %s", report.track_error.c_str());
                if (!build_message.empty()) ImGui::TextWrapped("%s", build_message.c_str());
                ImGui::TextWrapped("Проєкт: %s", project_text);
            } else {
                ImGui::TextWrapped("Помилка конвертації: %s", report.error.c_str());
            }
        }
        ImGui::End();
    }
};

int run_gui() {
    if (!glfwInit()) {
        MessageBoxW(nullptr, L"Не вдалося ініціалізувати GLFW.", L"Конвертер маршрутів", MB_ICONERROR);
        return 2;
    }
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 0);
    glfwWindowHint(GLFW_MAXIMIZED, GLFW_TRUE);
    auto* window = glfwCreateWindow(1280, 900, "openRTS · Конвертер маршрутів MSTS → RTS", nullptr, nullptr);
    if (!window) { glfwTerminate(); return 2; }
    glfwMakeContextCurrent(window);
    glfwSwapInterval(1);
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    auto& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    ImFontConfig font{};
    font.OversampleH = 2;
    io.Fonts->AddFontFromFileTTF("C:/Windows/Fonts/segoeui.ttf", 18.0f, &font, io.Fonts->GetGlyphRangesCyrillic());
    ImGui::StyleColorsDark();
    ImGui::GetStyle().ScaleAllSizes(1.1f);
    ImGui_ImplGlfw_InitForOpenGL(window, true);
    ImGui_ImplOpenGL3_Init("#version 130");
    App app;
    if (const auto registered = openrts::core::registered_installation()) {
        const auto value = utf8(*registered);
        std::snprintf(app.root_text, sizeof(app.root_text), "%s", value.c_str());
        app.scan_routes();
    }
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
    return run_gui();
}
