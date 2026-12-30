// Standalone graphical frontend for OpenRTS Model Studio.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define GLFW_INCLUDE_NONE
#include <windows.h>
#include <commdlg.h>
#include <shlobj.h>
#include <GL/gl.h>
#include <GLFW/glfw3.h>
#include <imgui.h>
#include <imgui_impl_glfw.h>
#include <imgui_impl_opengl3.h>

#include "model_studio.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <optional>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

std::string utf8(const fs::path& path) {
    const auto value = path.u8string();
    return {reinterpret_cast<const char*>(value.data()), value.size()};
}

fs::path from_utf8(const char* value) {
    return fs::u8path(value ? value : "");
}

std::optional<fs::path> choose_model() {
    std::array<wchar_t, 32768> file{};
    OPENFILENAMEW dialog{};
    dialog.lStructSize = sizeof(dialog);
    dialog.lpstrFile = file.data();
    dialog.nMaxFile = static_cast<DWORD>(file.size());
    dialog.lpstrFilter = L"Моделі (*.glb;*.gltf;*.o3d;*.sco;*.cfg)\0*.glb;*.gltf;*.o3d;*.sco;*.cfg\0Усі файли (*.*)\0*.*\0";
    dialog.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    dialog.lpstrTitle = L"Виберіть модель GLB / glTF / OMSI O3D";
    if (!GetOpenFileNameW(&dialog)) return std::nullopt;
    return fs::path(file.data());
}

std::optional<fs::path> choose_folder() {
    BROWSEINFOW dialog{};
    dialog.lpszTitle = L"Виберіть папку для експорту";
    dialog.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    PIDLIST_ABSOLUTE id = SHBrowseForFolderW(&dialog);
    if (!id) return std::nullopt;
    std::array<wchar_t, 32768> path{};
    const bool ok = SHGetPathFromIDListW(id, path.data()) != FALSE;
    CoTaskMemFree(id);
    if (!ok) return std::nullopt;
    return fs::path(path.data());
}

struct App {
    fs::path input;
    fs::path output;
    std::array<char, 2048> input_text{};
    std::array<char, 2048> output_text{};
    std::array<char, 256> name{};
    float scale = 1.0f;
    bool has_result = false;
    openrts::zds::ModelStudioResult result;

    void set_input(const fs::path& path) {
        input = path;
        const auto text = utf8(path);
        std::snprintf(input_text.data(), input_text.size(), "%s", text.c_str());
        if (output.empty()) {
            output = path.parent_path() / (path.stem().string() + "_openrts");
            const auto out = utf8(output);
            std::snprintf(output_text.data(), output_text.size(), "%s", out.c_str());
        }
        std::snprintf(name.data(), name.size(), "%s", path.stem().string().c_str());
        has_result = false;
    }

    void export_model() {
        input = from_utf8(input_text.data());
        output = from_utf8(output_text.data());
        const auto extension = input.extension().string();
        std::string ext = extension;
        std::transform(ext.begin(), ext.end(), ext.begin(),
            [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (ext == ".o3d" || ext == ".sco" || ext == ".cfg")
            result = openrts::zds::export_omsi_shape(input, output, name.data(), scale);
        else
            result = openrts::zds::export_gltf_shape(input, output, name.data(), scale);
        has_result = true;
    }

    void draw() {
        ImGui::SetNextWindowSize(ImVec2(1040, 720), ImGuiCond_FirstUseEver);
        ImGui::Begin("openRTS · Model Studio");
        ImGui::TextWrapped("Графічний імпорт моделей GLB / glTF та OMSI 2 O3D / SCO / CFG з експортом у формат MSTS .S / .SD.");
        ImGui::Separator();

        ImGui::SetNextItemWidth(-110.0f);
        if (ImGui::InputText("Вхідна модель", input_text.data(), input_text.size())) {
            input = from_utf8(input_text.data());
            has_result = false;
        }
        ImGui::SameLine();
        if (ImGui::Button("Огляд...")) {
            if (auto selected = choose_model()) set_input(*selected);
        }

        ImGui::SetNextItemWidth(-110.0f);
        if (ImGui::InputText("Папка експорту", output_text.data(), output_text.size()))
            output = from_utf8(output_text.data());
        ImGui::SameLine();
        if (ImGui::Button("Папка...")) {
            if (auto selected = choose_folder()) {
                output = *selected;
                const auto text = utf8(output);
                std::snprintf(output_text.data(), output_text.size(), "%s", text.c_str());
            }
        }

        ImGui::SetNextItemWidth(260.0f);
        ImGui::InputText("Назва shape", name.data(), name.size());
        ImGui::SameLine();
        ImGui::SetNextItemWidth(140.0f);
        ImGui::InputFloat("Масштаб", &scale, 0.1f, 1.0f, "%.3f");
        ImGui::SameLine();
        ImGui::BeginDisabled(input.empty() || output.empty() || scale <= 0.0f);
        if (ImGui::Button("Імпортувати та експортувати", ImVec2(250.0f, 0.0f))) export_model();
        ImGui::EndDisabled();

        ImGui::Separator();
        ImGui::Text("Поточний формат: %s", input.extension().string().c_str());
        ImGui::TextDisabled("Збереження вихідних вузлів/півотів, повних матеріалів і текстур потребує наступного етапу writer-а; відсутні можливості виводяться як попередження, не імітуються.");

        if (has_result) {
            ImGui::Separator();
            if (!result.ok()) {
                ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.30f, 1.0f), "Помилка експорту: %s", result.error.c_str());
            } else {
                ImGui::TextColored(ImVec4(0.35f, 0.85f, 0.50f, 1.0f), "Експорт завершено");
                ImGui::TextWrapped("Файл: %s", utf8(result.shape).c_str());
                ImGui::Text("Вершин: %zu · трикутників: %zu", result.vertices, result.triangles);
            }
            if (!result.warnings.empty() && ImGui::CollapsingHeader("Попередження та обмеження", ImGuiTreeNodeFlags_DefaultOpen))
                for (const auto& warning : result.warnings) ImGui::BulletText("%s", warning.c_str());
        }
        ImGui::End();
    }
};

int run_gui() {
    if (!glfwInit()) {
        MessageBoxW(nullptr, L"Не вдалося ініціалізувати GLFW.", L"OpenRTS Model Studio", MB_ICONERROR);
        return 2;
    }
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 0);
    glfwWindowHint(GLFW_MAXIMIZED, GLFW_TRUE);
    GLFWwindow* window = glfwCreateWindow(1280, 900, "openRTS · Model Studio", nullptr, nullptr);
    if (!window) { glfwTerminate(); return 2; }
    glfwMakeContextCurrent(window);
    glfwSwapInterval(1);
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    ImGui::StyleColorsDark();
    ImGui::GetStyle().ScaleAllSizes(1.1f);
    ImGui_ImplGlfw_InitForOpenGL(window, true);
    ImGui_ImplOpenGL3_Init("#version 130");
    App app;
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
