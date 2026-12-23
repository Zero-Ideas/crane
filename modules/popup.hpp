#pragma once
// Every popup in Crane: in the middle of its window, over a dimmed background, and not movable, because it can't leave
// the window it is drawn in. Too long for a small window, it scrolls. Include imgui.h before this header.
#include <algorithm>

namespace crane {
// As ImGui::BeginPopupModal. `width` in letter heights fixes the width, for popups with wrapped text; 0 fits the content.
// `shown` adds a close button.
inline bool beginPopup(const char* title, bool* shown = nullptr, float width = 0) {
    auto* view = ImGui::GetMainViewport();
    float em = ImGui::GetFontSize();
    ImVec2 most{std::max(8 * em, view->WorkSize.x - 2 * em), std::max(6 * em, view->WorkSize.y - 2 * em)};
    ImGui::SetNextWindowPos(view->GetWorkCenter(), ImGuiCond_Always, {0.5f, 0.5f});
    ImGui::SetNextWindowSizeConstraints({0, 0}, most);
    if (width > 0) ImGui::SetNextWindowSize({std::min(width * em, most.x), 0}, ImGuiCond_Always);
    return ImGui::BeginPopupModal(title, shown, ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings |
                                                    (width > 0 ? 0 : ImGuiWindowFlags_AlwaysAutoResize));
}
// For a popup kept open by a variable. Asks for it once; when another popup took its place, it counts as closed.
inline bool stillOpen(const char* title, bool& asked) {
    if (!asked) { ImGui::OpenPopup(title); asked = true; return true; }
    if (ImGui::IsPopupOpen(title)) return true;
    asked = false; return false;
}
}
