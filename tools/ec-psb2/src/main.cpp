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

#include <array>
#include <cstdio>
#include <string>
#include <vector>

namespace {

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
    bool connected = false;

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
            if (ImGui::Combo("Станція", &client.selected_station, labels.data(), static_cast<int>(labels.size()))) {
                client.append("Вибрано станцію: " + client.stations[static_cast<std::size_t>(client.selected_station)]);
            }
            if (client.selected_station >= 0 && client.selected_station < static_cast<int>(client.station_route_counts.size()))
                ImGui::Text("Станційних маршрутів у базі: %u", client.station_route_counts[static_cast<std::size_t>(client.selected_station)]);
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
