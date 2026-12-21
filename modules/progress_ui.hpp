#pragma once
// The install progress block shared by the launcher and the module windows: one bar with two regions (blue:
// downloaded and verified, green: installed), a line per region with exact sizes, and the install log.
// Include imgui.h before this header.
#include "progress.hpp"
#include <algorithm>
#include <string>

namespace crane::progress_ui {
inline constexpr ImU32 DownloadedColor = IM_COL32(66, 140, 230, 255);
inline constexpr ImU32 InstalledColor = IM_COL32(70, 185, 95, 255);

inline float fraction(uint64_t part, uint64_t whole) {
    return whole ? std::clamp(float(double(part) / double(whole)), 0.f, 1.f) : 0.f;
}
inline void swatch(ImU32 colour) {
    float h = ImGui::GetTextLineHeight();
    ImVec2 p = ImGui::GetCursorScreenPos();
    ImGui::GetWindowDrawList()->AddRectFilled({p.x, p.y + h * 0.15f}, {p.x + h * 0.7f, p.y + h * 0.85f}, colour, 2.f);
    ImGui::Dummy({h * 0.8f, h});
    ImGui::SameLine();
}
// The bar. Installed is drawn over downloaded, so the blue that shows is what is downloaded but not installed yet.
inline void bar(const release::Progress::Snapshot& s) {
    auto& style = ImGui::GetStyle();
    float w = ImGui::GetContentRegionAvail().x, h = ImGui::GetFrameHeight() * 1.25f;
    ImVec2 a = ImGui::GetCursorScreenPos(), b{a.x + w, a.y + h};
    ImGui::Dummy({w, h});
    auto* dl = ImGui::GetWindowDrawList();
    float r = style.FrameRounding;
    dl->AddRectFilled(a, b, ImGui::GetColorU32(ImGuiCol_FrameBg), r);
    float down = fraction(s.downloaded, s.total), inst = fraction(s.installed, s.installTotal);
    if (down > 0) dl->AddRectFilled(a, {a.x + w * down, b.y}, DownloadedColor, r);
    if (inst > 0) dl->AddRectFilled(a, {a.x + w * inst, b.y}, InstalledColor, r);
    dl->AddRect(a, b, ImGui::GetColorU32(ImGuiCol_Border), r);
    char text[64];
    if (!s.total && !s.installTotal) std::snprintf(text, sizeof text, "%s", s.active ? "Preparing..." : "");
    else std::snprintf(text, sizeof text, "%d%% installed", int(inst * 100 + 0.5f));
    ImVec2 size = ImGui::CalcTextSize(text);
    dl->AddText({a.x + (w - size.x) / 2, a.y + (h - size.y) / 2}, IM_COL32(255, 255, 255, 255), text);
}
inline void legend(const release::Progress::Snapshot& s) {
    swatch(DownloadedColor);
    ImGui::Text("Downloaded  %s of %s", release::byteText(s.downloaded).c_str(), release::byteText(s.total).c_str());
    ImGui::SameLine(0, ImGui::GetFontSize() * 2);
    swatch(InstalledColor);
    ImGui::Text("Installed  %s of %s", release::byteText(s.installed).c_str(), release::byteText(s.installTotal).c_str());
}
// Bar, legend, current step and the log. `logFile` is shown so the log can be found after the window closes.
// Draws nothing until the first job has started.
inline void panel(const release::Progress& p, const std::string& logFile) {
    if (!p.lineCount()) return;
    auto s = p.snapshot();
    ImGui::PushID(&p);
    ImGui::SeparatorText(s.active ? "Installing" : "Last install");
    bar(s);
    legend(s);
    if (!s.phase.empty()) ImGui::TextDisabled("%s", s.phase.c_str());
    ImGui::SetNextItemOpen(true, ImGuiCond_Once);
    if (ImGui::TreeNode("log", "Install log (%d lines)", int(s.lines.size()))) {
        float em = ImGui::GetFontSize();
        if (ImGui::BeginChild("lines", {0, em * 9}, ImGuiChildFlags_Borders, ImGuiWindowFlags_HorizontalScrollbar)) {
            bool atEnd = ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 1;
            for (auto& line : s.lines) ImGui::TextUnformatted(line.c_str());
            if (atEnd) ImGui::SetScrollHereY(1.0f);   // follows new lines unless you scrolled up to read
        }
        ImGui::EndChild();
        if (ImGui::SmallButton("Copy log")) {
            std::string all;
            for (auto& line : s.lines) all += line + "\n";
            ImGui::SetClipboardText(all.c_str());
        }
        if (!logFile.empty()) { ImGui::SameLine(); ImGui::TextDisabled("Saved to %s", logFile.c_str()); }
        ImGui::TreePop();
    }
    ImGui::PopID();
}
}
