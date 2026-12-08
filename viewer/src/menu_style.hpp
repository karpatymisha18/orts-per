#pragma once

// The start menu's look and its forms, shared by the menus drawn with ImGui
// (openrts_game's launcher, openrts-zds-convert's window).

#ifdef OPENRTS_HAS_IMGUI
#include <cfloat>

#include <imgui.h>

namespace openrts::viewer::menu {

// The menu's look, pushed around its window only: rounded frames, more air,
// a calm dark background, blue for what is chosen and green for Start.
class MenuStyle {
public:
    MenuStyle() {
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {22.0f, 16.0f});
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {9.0f, 5.0f});
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {9.0f, 7.0f});
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 4.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 6.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, 4.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_GrabRounding, 4.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, {6.0f, 4.0f});
        ImGui::PushStyleVar(ImGuiStyleVar_TabRounding, 5.0f);
        colour(ImGuiCol_WindowBg, {0.085f, 0.095f, 0.115f, 1.0f});
        colour(ImGuiCol_ChildBg, {0.115f, 0.125f, 0.150f, 1.0f});
        colour(ImGuiCol_PopupBg, {0.115f, 0.125f, 0.150f, 0.98f});
        colour(ImGuiCol_Border, {0.22f, 0.24f, 0.29f, 1.0f});
        colour(ImGuiCol_FrameBg, {0.17f, 0.19f, 0.23f, 1.0f});
        colour(ImGuiCol_FrameBgHovered, {0.21f, 0.24f, 0.29f, 1.0f});
        colour(ImGuiCol_FrameBgActive, {0.24f, 0.28f, 0.34f, 1.0f});
        colour(ImGuiCol_Header, {0.20f, 0.40f, 0.68f, 0.85f});
        colour(ImGuiCol_HeaderHovered, {0.24f, 0.46f, 0.76f, 0.70f});
        colour(ImGuiCol_HeaderActive, {0.26f, 0.50f, 0.82f, 1.0f});
        colour(ImGuiCol_Button, {0.19f, 0.22f, 0.27f, 1.0f});
        colour(ImGuiCol_ButtonHovered, {0.24f, 0.29f, 0.36f, 1.0f});
        colour(ImGuiCol_ButtonActive, {0.28f, 0.34f, 0.42f, 1.0f});
        colour(ImGuiCol_CheckMark, {0.42f, 0.66f, 0.98f, 1.0f});
        colour(ImGuiCol_SliderGrab, {0.36f, 0.58f, 0.90f, 1.0f});
        colour(ImGuiCol_SliderGrabActive, {0.46f, 0.68f, 1.0f, 1.0f});
        colour(ImGuiCol_TableHeaderBg, {0.15f, 0.17f, 0.21f, 1.0f});
        colour(ImGuiCol_Separator, {0.24f, 0.27f, 0.32f, 1.0f});
        colour(ImGuiCol_Text, {0.90f, 0.92f, 0.95f, 1.0f});
        colour(ImGuiCol_TextDisabled, {0.55f, 0.58f, 0.64f, 1.0f});
        colour(ImGuiCol_Tab, {0.13f, 0.145f, 0.175f, 1.0f});
        colour(ImGuiCol_TabHovered, {0.24f, 0.46f, 0.76f, 0.80f});
        colour(ImGuiCol_TabSelected, {0.20f, 0.40f, 0.68f, 1.0f});
        colour(ImGuiCol_TabSelectedOverline, {0.46f, 0.68f, 1.0f, 1.0f});
        colour(ImGuiCol_TabDimmed, {0.13f, 0.145f, 0.175f, 1.0f});
        colour(ImGuiCol_TabDimmedSelected, {0.20f, 0.40f, 0.68f, 1.0f});
        colour(ImGuiCol_TabDimmedSelectedOverline, {0.46f, 0.68f, 1.0f, 1.0f});
    }
    ~MenuStyle() {
        ImGui::PopStyleColor(colours_);
        ImGui::PopStyleVar(9);
    }
    MenuStyle(const MenuStyle&) = delete;
    MenuStyle& operator=(const MenuStyle&) = delete;

private:
    void colour(const ImGuiCol which, const ImVec4& value) {
        ImGui::PushStyleColor(which, value);
        ++colours_;
    }
    int colours_ = 0;
};

// A row of a form: the label on the left, the control filling the rest.
inline void form_row(const char* label) {
    ImGui::TableNextRow();
    ImGui::TableNextColumn();
    ImGui::AlignTextToFramePadding();
    // Wrapped at the label column's edge (a long one, a narrow window: cut
    // off before; testers 2026-11-30).
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted(label);
    ImGui::PopTextWrapPos();
    ImGui::TableNextColumn();
    ImGui::SetNextItemWidth(-FLT_MIN);
}

[[nodiscard]] inline bool begin_form(const char* id, const float label_width) {
    if (!ImGui::BeginTable(id, 2, ImGuiTableFlags_SizingFixedFit)) return false;
    ImGui::TableSetupColumn("label", ImGuiTableColumnFlags_WidthFixed, label_width);
    ImGui::TableSetupColumn("value", ImGuiTableColumnFlags_WidthStretch);
    return true;
}

// What a choice means, on the screen under it (dim, wrapped), not only in a
// tooltip.
inline void hint(const char* text) {
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
    ImGui::TextWrapped("%s", text);
    ImGui::PopStyleColor();
}

// Something to fix before going on (amber, wrapped).
inline void warning(const char* text) {
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4{0.95f, 0.80f, 0.45f, 1.0f});
    ImGui::TextWrapped("%s", text);
    ImGui::PopStyleColor();
}

inline constexpr auto panel_flags = ImGuiChildFlags_Borders | ImGuiChildFlags_AlwaysUseWindowPadding;

} // namespace openrts::viewer::menu
#endif
