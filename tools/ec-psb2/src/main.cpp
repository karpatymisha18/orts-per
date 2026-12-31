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

#include <cstdio>
#include <string>

namespace {

void draw_connection_window(bool* open) {
    ImGui::SetNextWindowSize(ImVec2(640.0f, 260.0f), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin("Підключення до сервера ЕЦ", open)) {
        ImGui::End();
        return;
    }
    ImGui::TextUnformatted("ОКРЕМИЙ ПУЛЬТ ЕЦ · ПСБ-2");
    ImGui::Separator();
    ImGui::TextColored(ImVec4(1.0f, 0.72f, 0.22f, 1.0f), "Немає підключення до сервера.");
    ImGui::TextWrapped(
        "Ця збірка вже запускає ПСБ-2 як окрему програму, але мережевий адаптер "
        "стану ЕЦ і команд сервера ще не під'єднаний. Пульт не використовує "
        "імітаційні дані та не надсилає команди без підтвердженого зв'язку.");
    ImGui::Spacing();
    ImGui::TextDisabled("Потрібен сервер openRTS із --signalling-route та окремий "
                        "захищений канал обміну станом/командами ЕЦ.");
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

    bool connection_open = true;
    bool panel_open = true;
    openrts::ec::PanelState panel_state;
    openrts::ec::StationSnapshot disconnected_snapshot; // Unknown by default: fail closed.

    while (!glfwWindowShouldClose(window)) {
        glfwPollEvents();
        ImGui_ImplOpenGL3_NewFrame();
        ImGui_ImplGlfw_NewFrame();
        ImGui::NewFrame();

        draw_connection_window(&connection_open);
        if (panel_open) {
            openrts::ec::draw_psb2_panel(panel_state, disconnected_snapshot, &panel_open);
        }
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
