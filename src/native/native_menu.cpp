// SPDX-License-Identifier: MIT
#include "native_menu.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdio>

#include <imgui.h>

#include "ui_style.h"
#include "ui_widgets.h"

namespace glasir::native {
namespace {

struct State {
    bool more_display = true, more_sound = false;  // a card's group is open
};
State g_state;

float column() { return ImGui::GetFontSize() * 4.4f; }

constexpr const char *kNotYet = "Not in the native engine yet: engine.backend = classic has it.";

}  // namespace

void apply_style(float scale) { ui::apply_style(scale, 0.92f); }

std::string picture_line(const MenuModel &m) {
    if (m.video_w <= 0 || m.video_h <= 0) return {};
    char text[160];
    std::snprintf(text, sizeof(text), "%dx%d", m.video_w, m.video_h);
    std::string out = text;
    if (m.place_w > 0 && (std::abs(m.place_w - m.video_w) > 2 || std::abs(m.place_h - m.video_h) > 2)) {
        std::snprintf(text, sizeof(text), " \xE2\x86\x92 %dx%d (%s)", m.place_w, m.place_h,
                      m.place_w > m.video_w ? "bilinear" : "scaled down");
        out += text;
    }
    return out;
}

std::string status_line(const MenuModel &m) {
    std::string out = m.hdr ? "HDR" : "SDR";
    if (m.picture == 0) out += " (auto)";
    if (m.hdr && m.windows_hdr_off) out += "  \xC2\xB7  Windows HDR off";
    if (m.fps >= 1) {
        char text[48];
        std::snprintf(text, sizeof(text), "  \xC2\xB7  %.0f fps", m.fps);
        out += text;
    }
    if (m.gsync == 1) out += "  \xC2\xB7  G-SYNC";
    out += "  \xC2\xB7  native";
    return out;
}

void draw_menu(const MenuModel &m, MenuChanges &c, float scale, bool opened) {
    ImGuiIO &io = ImGui::GetIO();
    const float width = std::min(io.DisplaySize.x, std::max(io.DisplaySize.x * 0.27f, 400.0f * scale));
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x - width, 0));
    ImGui::SetNextWindowSize(ImVec2(width, io.DisplaySize.y));
    if (opened) ImGui::SetNextWindowFocus();
    ImGui::Begin("Glasir", nullptr,
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                     ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings);
    if (opened) ImGui::SetNavCursorVisible(true);

    ImGui::PushFont(ui::bold_font(), ImGui::GetStyle().FontSizeBase * 1.5f);
    ImGui::PushStyleColor(ImGuiCol_Text, ui::kGold);
    ImGui::TextUnformatted("Glasir");
    ImGui::PopStyleColor();
    ImGui::PopFont();
    const std::string way = picture_line(m);
    if (!way.empty()) ui::note(way.c_str());
    ui::note(status_line(m).c_str());

    // PICTURE: what a player switches while playing, then the Display group.
    ui::section("PICTURE");
    ui::begin_card("picture");
    {
        ImGui::BeginDisabled();
        bool off = false;
        ui::toggle("DLSS 5", &off);
        ui::toggle("Frame generation", &off);
        ImGui::EndDisabled();
        ui::note(kNotYet);
    }
    if (m.hdr && m.windows_hdr_off)
        ui::warn("Windows HDR is off on this display. Press Win+Alt+B or turn on Use HDR in Windows Display settings.");
    if (ui::disclosure("Display", &g_state.more_display)) {
        const int shown = ui::choice("Show as", {"Full screen", "Borderless", "Window"},
                                     m.fullscreen ? 0 : m.borderless ? 1 : 2, column());
        if (shown >= 0) c.show_as = shown;
        if (m.hdr || m.hdr_available) {
            const int picture = ui::choice(
                "Picture", {"Automatic", "SDR", "HDR"}, m.picture, column(),
                m.live ? "Automatic tells SDR from HDR by the picture and follows the console. SDR and HDR say it "
                         "yourself."
                       : "Automatic tells SDR from HDR by the picture and follows the console. A change here "
                         "starts the picture again: the card has to be opened in another mode.");
            if (picture >= 0) c.picture = picture;
            if (m.picture == 0) ui::note(m.hdr ? "The console sends HDR." : "The console sends SDR.");
        }
        bool hud = m.hud;
        if (ui::toggle("Status HUD", &hud,
                       "Shows a small status strip (SDR/HDR, fps, G-SYNC) in the top-left corner. F7 toggles it while "
                       "playing."))
            c.hud = hud;
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("Scaling");
        ImGui::SameLine(column());
        ImGui::TextDisabled("Bilinear");
        ui::tooltip("The native engine scales the capture to the screen bilinearly for now. FSR 1, NVIDIA SR, "
                    "ArtCNN, Anime4K and Sharpen are in engine.backend = classic.");
    }
    ui::end_card();

    // SOUND: volume and mute; boost and delay under More.
    ui::section("SOUND");
    ui::begin_card("sound");
    int volume = m.volume;
    if (ui::slider("Volume", "##volume", &volume, 0, 100, "%d %%", 2)) c.volume = volume;
    bool mute = m.mute;
    if (ui::toggle("Mute", &mute)) c.mute = mute;
    if (!m.audio) {
        ui::note("The card's sound is off or not found (logs\\audio.log).");
    } else if (ui::disclosure("More", &g_state.more_sound)) {
        int boost = m.boost;
        if (ui::slider("Boost", "##boost", &boost, 100, 400, "%d %%", 10)) c.boost = boost;
        int delay = m.delay;
        if (ui::slider("Audio delay", "##delay", &delay, 0, 500, "%d ms", 5)) c.delay = delay;
        ui::tooltip("Holds the sound back to match the picture.");
    }
    ui::end_card();

    ImGui::Dummy(ImVec2(0, ImGui::GetStyle().ItemSpacing.y * 0.5f));
    const float half = (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x) * 0.5f;
    if (ImGui::Button("Close", ImVec2(half, 0))) c.close = true;
    ImGui::SameLine();
    if (ImGui::Button("Quit Glasir", ImVec2(half, 0))) c.quit = true;
    ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 0.85f);
    ui::note("Tab or Esc closes \xC2\xB7 F7 HUD \xC2\xB7 S screenshot \xC2\xB7 F9 bug report");
    ImGui::PopFont();
    ImGui::End();
}

void draw_toast(const std::string &text, float alpha, float scale) {
    const ImGuiIO &io = ImGui::GetIO();
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.05f), ImGuiCond_Always,
                            ImVec2(0.5f, 0.0f));
    ImGui::SetNextWindowBgAlpha(0.88f);
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, alpha);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(18.0f * scale, 10.0f * scale));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 10.0f * scale);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::Begin("##toast", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs |
                     ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings);
    ImGui::PushFont(ui::bold_font(), ImGui::GetStyle().FontSizeBase * 1.25f);
    ImGui::PushTextWrapPos(io.DisplaySize.x * 0.5f);
    ImGui::TextUnformatted(text.c_str());
    ImGui::PopTextWrapPos();
    ImGui::PopFont();
    ImGui::End();
    ImGui::PopStyleVar(4);
}

RECT draw_hud(const std::string &text, float scale, UINT width, UINT height) {
    // On the foreground draw list, not a window (as the classic HUD: a new
    // window is hidden on its first frame and sized a frame late).
    const float margin = 14.0f * scale;
    const float pad_x = 12.0f * scale, pad_y = 6.0f * scale;
    const float rounding = 7.0f * scale;
    ImFont *font = ImGui::GetFont();
    const float font_size = ImGui::GetStyle().FontSizeBase * 0.90f;
    const ImVec2 ts = font->CalcTextSizeA(font_size, FLT_MAX, 0.0f, text.c_str(), text.c_str() + text.size());
    const ImVec2 p0(margin, margin);
    const ImVec2 p1(margin + ts.x + pad_x * 2.0f, margin + ts.y + pad_y * 2.0f);
    ImVec4 bg = ImGui::GetStyleColorVec4(ImGuiCol_WindowBg);
    bg.w = 0.68f;
    ImDrawList *dl = ImGui::GetForegroundDrawList();
    dl->AddRectFilled(p0, p1, ImGui::ColorConvertFloat4ToU32(bg), rounding);
    dl->AddText(font, font_size, ImVec2(p0.x + pad_x, p0.y + pad_y),
                ImGui::ColorConvertFloat4ToU32(ImVec4(0.84f, 0.85f, 0.87f, 0.90f)), text.c_str(),
                text.c_str() + text.size());
    auto cx = [&](float v) { return LONG(std::clamp(int(std::lround(v)), 0, int(width))); };
    auto cy = [&](float v) { return LONG(std::clamp(int(std::lround(v)), 0, int(height))); };
    return RECT{cx(p0.x - 2.0f), cy(p0.y - 2.0f), cx(p1.x + 2.0f), cy(p1.y + 2.0f)};
}

}  // namespace glasir::native
