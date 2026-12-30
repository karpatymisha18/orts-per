#pragma once

// Shared pan/zoom interaction for infrastructure diagrams in standalone
// ImGui tools. The caller draws into the current window's draw list and clips
// to the rectangle returned by the InvisibleButton.
#include <algorithm>
#include <imgui.h>

namespace openrts::tools {

struct DiagramCanvasView {
    float zoom = 1.0f;
    ImVec2 pan{0.0f, 0.0f};

    // Returns true while the canvas is hovered. Wheel zooms, middle-drag pans,
    // and a double left click resets the view. Keep one instance per diagram.
    bool begin(const char* id, ImVec2 size) {
        ImGui::InvisibleButton(id, size,
            ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonMiddle);
        const bool hovered = ImGui::IsItemHovered();
        if (hovered && ImGui::GetIO().MouseWheel != 0.0f) {
            const float factor = ImGui::GetIO().MouseWheel > 0.0f ? 1.12f : 1.0f / 1.12f;
            zoom = std::clamp(zoom * factor, 0.20f, 10.0f);
        }
        if (hovered && ImGui::IsMouseDragging(ImGuiMouseButton_Middle, 0.0f)) {
            pan.x += ImGui::GetIO().MouseDelta.x;
            pan.y += ImGui::GetIO().MouseDelta.y;
        }
        if (hovered && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
            zoom = 1.0f;
            pan = ImVec2(0.0f, 0.0f);
        }
        return hovered;
    }
};

} // namespace openrts::tools
