#include "../../zds-convert/src/model_studio.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <future>
#include <string>
#include <vector>

#include <imgui.h>
#include <imgui_impl_glfw.h>
#include <imgui_impl_opengl3.h>
#include <GLFW/glfw3.h>

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <commdlg.h>
#include <shlobj.h>
#include <shellapi.h>

namespace fs = std::filesystem;

namespace {

std::string utf8(const std::wstring& value) {
    if (value.empty()) return {};
    const int size = WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()),
                                         nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<std::size_t>(size), '\0');
    if (size > 0) WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()),
                                     out.data(), size, nullptr, nullptr);
    return out;
}

std::wstring wide(const std::string& value) {
    if (value.empty()) return {};
    const int size = MultiByteToWideChar(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), nullptr, 0);
    std::wstring out(static_cast<std::size_t>(size), L'\0');
    if (size > 0) MultiByteToWideChar(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), out.data(), size);
    return out;
}

template<std::size_t N>
void set_text(std::array<char, N>& target, const std::string& value) {
    const auto count = (std::min)(N - 1, value.size());
    std::copy_n(value.data(), count, target.data());
    target[count] = '\0';
}

bool choose_model(std::array<char, 2048>& path) {
    std::array<wchar_t, 32768> file{};
    OPENFILENAMEW dialog{};
    dialog.lStructSize = sizeof(dialog);
    dialog.lpstrFile = file.data();
    dialog.nMaxFile = static_cast<DWORD>(file.size());
    dialog.lpstrFilter = L"3D models\0*.glb;*.gltf;*.o3d;*.sco;*.cfg\0All files\0*.*\0\0";
    dialog.nFilterIndex = 1;
    dialog.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameW(&dialog)) return false;
    set_text(path, utf8(file.data()));
    return true;
}

bool choose_folder(std::array<char, 2048>& path) {
    BROWSEINFOW info{};
    info.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    info.lpszTitle = L"Select the folder for the exported MSTS shape";
    PIDLIST_ABSOLUTE item = SHBrowseForFolderW(&info);
    if (!item) return false;
    std::array<wchar_t, 32768> folder{};
    const bool ok = SHGetPathFromIDListW(item, folder.data()) != FALSE;
    CoTaskMemFree(item);
    if (!ok) return false;
    set_text(path, utf8(folder.data()));
    return true;
}

struct App {
    std::array<char, 2048> source{};
    std::array<char, 2048> output{};
    std::array<char, 256> name{};
    float scale = 1.0f;
    bool busy = false;
    std::future<openrts::zds::ModelStudioResult> job;
    std::string status = "Choose a GLB/glTF or OMSI O3D/SCO/CFG model.";
    std::vector<std::string> warnings;
    bool failed = false;
};

void begin_export(App& app) {
    if (app.busy || app.source[0] == '\0' || app.output[0] == '\0') return;
    const fs::path source = fs::u8path(app.source.data());
    const fs::path output = fs::u8path(app.output.data());
    const std::string name = app.name[0] ? app.name.data() : source.stem().string();
    const float scale = app.scale;
    app.busy = true;
    app.failed = false;
    app.warnings.clear();
    app.status = "Importing model and writing MSTS .S/.SD...";
    app.job = std::async(std::launch::async, [source, output, name, scale] {
        std::string ext = source.extension().string();
        std::transform(ext.begin(), ext.end(), ext.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (ext == ".o3d" || ext == ".sco" || ext == ".cfg")
            return openrts::zds::export_omsi_shape(source, output, name, scale);
        return openrts::zds::export_gltf_shape(source, output, name, scale);
    });
}

void draw(App& app) {
    ImGui::SetNextWindowSize(ImVec2(760, 520), ImGuiCond_FirstUseEver);
    ImGui::Begin("OpenRTS Model Studio");
    ImGui::TextWrapped("Import static GLB/glTF or OMSI 2 O3D/SCO/CFG geometry and export an MSTS .S/.SD shape.");
    ImGui::Separator();

    ImGui::TextUnformatted("Input model");
    ImGui::SetNextItemWidth(-112);
    ImGui::InputText("##source", app.source.data(), app.source.size());
    ImGui::SameLine();
    if (ImGui::Button("Browse##source")) choose_model(app.source);

    ImGui::TextUnformatted("Output folder");
    ImGui::SetNextItemWidth(-112);
    ImGui::InputText("##output", app.output.data(), app.output.size());
    ImGui::SameLine();
    if (ImGui::Button("Browse##output")) choose_folder(app.output);

    ImGui::TextUnformatted("Shape name");
    ImGui::SetNextItemWidth(360);
    ImGui::InputText("##name", app.name.data(), app.name.size());
    ImGui::SameLine();
    ImGui::SetNextItemWidth(180);
    ImGui::DragFloat("Scale", &app.scale, 0.01f, 0.001f, 1000.0f, "%.3f");

    if (app.source[0] && app.output[0]) {
        const fs::path src = fs::u8path(app.source.data());
        const auto output = fs::u8path(app.output.data()) /
            fs::u8path((app.name[0] ? std::string(app.name.data()) : src.stem().string()) + ".s");
        const auto shown = output.u8string();
        ImGui::TextWrapped("Expected output: %s", std::string(shown.begin(), shown.end()).c_str());
    }

    ImGui::Separator();
    if (app.busy) {
        if (app.job.valid() && app.job.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready) {
            auto result = app.job.get();
            app.busy = false;
            app.failed = !result.ok();
            app.status = result.ok()
                ? "Export completed: " + result.shape.string() + " (" + std::to_string(result.vertices) +
                    " vertices, " + std::to_string(result.triangles) + " triangles)."
                : "Export failed: " + result.error;
            app.warnings = std::move(result.warnings);
        } else {
            ImGui::TextUnformatted("Working...");
        }
    }
    if (!app.busy) {
        ImGui::BeginDisabled(app.source[0] == '\0' || app.output[0] == '\0' || app.scale <= 0.0f);
        if (ImGui::Button("Export MSTS shape", ImVec2(190, 36))) begin_export(app);
        ImGui::EndDisabled();
    }
    ImGui::SameLine();
    if (ImGui::Button("Open output folder") && app.output[0]) {
        const auto folder = wide(app.output.data());
        ShellExecuteW(nullptr, L"open", folder.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }

    ImGui::Separator();
    ImGui::TextColored(app.failed ? ImVec4(1, 0.35f, 0.3f, 1) : ImVec4(0.55f, 0.85f, 0.65f, 1),
                       "%s", app.status.c_str());
    for (const auto& warning : app.warnings) ImGui::BulletText("%s", warning.c_str());

    ImGui::Spacing();
    ImGui::TextWrapped("Current exporter limits: GLTF hierarchy transforms must be applied before export; only LOD 0 is written; materials, texture images and animations are not yet exported.");
    ImGui::End();
}

} // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    if (!glfwInit()) return 1;
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 0);
    GLFWwindow* window = glfwCreateWindow(1040, 720, "OpenRTS Model Studio", nullptr, nullptr);
    if (!window) {
        glfwTerminate();
        return 1;
    }
    glfwMakeContextCurrent(window);
    glfwSwapInterval(1);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGui::StyleColorsDark();
    ImGui_ImplGlfw_InitForOpenGL(window, true);
    ImGui_ImplOpenGL3_Init("#version 130");

    App app;
    while (!glfwWindowShouldClose(window)) {
        glfwPollEvents();
        ImGui_ImplOpenGL3_NewFrame();
        ImGui_ImplGlfw_NewFrame();
        ImGui::NewFrame();
        draw(app);
        ImGui::Render();
        int width = 0, height = 0;
        glfwGetFramebufferSize(window, &width, &height);
        glViewport(0, 0, width, height);
        glClearColor(0.075f, 0.085f, 0.105f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
        glfwSwapBuffers(window);
    }

    if (app.busy && app.job.valid()) app.job.wait();
    ImGui_ImplOpenGL3_Shutdown();
    ImGui_ImplGlfw_Shutdown();
    ImGui::DestroyContext();
    glfwDestroyWindow(window);
    glfwTerminate();
    return 0;
}
