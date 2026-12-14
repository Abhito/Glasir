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
    bool more_scaling = false, more_display = true, more_sound = false, more_dlss5 = false;  // a card's group is open
    int supersample_lines = 0;  // the size Supersample last had, for switching it on again
};
State g_state;

float column() { return ImGui::GetFontSize() * 4.4f; }

const char *const kSharpenNames[] = {"", "Low", "Medium", "High"};

}  // namespace

void apply_style(float scale) { ui::apply_style(scale, 0.92f); }

std::string picture_line(const MenuModel &m) {
    if (m.video_w <= 0 || m.video_h <= 0) return {};
    char text[200];
    std::snprintf(text, sizeof(text), "%dx%d", m.video_w, m.video_h);
    std::string out = text;
    std::string by = m.scaling_way;
    if (m.sharpen > 0) by += std::string(by.empty() ? "" : ", ") + "Sharpen " + kSharpenNames[std::min(m.sharpen, 3)];
    // In the order it happens: DLSS 5 on the capture before the scaling, or
    // on the scaled picture after it.
    const bool dlss5 = m.dlss5 && m.dlss5_state == "on";
    if (dlss5 && m.enhance_first) out += ", DLSS 5";
    if (m.place_w > 0 && (std::abs(m.place_w - m.video_w) > 2 || std::abs(m.place_h - m.video_h) > 2)) {
        std::snprintf(text, sizeof(text), " \xE2\x86\x92 %dx%d", m.place_w, m.place_h);
        out += text;
    }
    if (!by.empty()) out += " (" + by + ")";
    if (dlss5 && !m.enhance_first) out += ", DLSS 5";
    return out;
}

std::string status_line(const MenuModel &m) {
    std::string out = m.rtx_now ? "SDR (RTX HDR)" : m.hdr ? "HDR" : "SDR";
    if (m.picture == 0) out += " (auto)";
    if ((m.hdr || m.rtx_now) && m.windows_hdr_off) out += "  \xC2\xB7  Windows HDR off";
    if (m.fps >= 1) {
        char text[64];
        if (m.framegen && m.framegen_now > 1 && m.shown_fps > m.fps * 1.2)
            std::snprintf(text, sizeof(text), "  \xC2\xB7  %.0f \xE2\x86\x92 %.0f fps", m.fps, m.shown_fps);
        else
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
        bool on = m.dlss5;
        if (ui::toggle("DLSS 5", &on,
                       "NVIDIA's neural rendering on the picture: more detail and cleaner edges, for a few "
                       "milliseconds of GPU time a frame. RTX 30, 40 and 50 series. F6 switches it for the session."))
            c.dlss5 = on;
        if (m.dlss5 && m.dlss5_state == "unavailable" && !m.dlss5_why.empty()) {
            const std::string why = "Not running: " + m.dlss5_why + ".";
            ui::note(why.c_str());
        } else if (m.dlss5 && ui::disclosure("DLSS 5 settings", &g_state.more_dlss5)) {
            int intensity = m.dlss5_intensity;
            if (ui::slider("Intensity", "##dlss5_intensity", &intensity, 0, 100, "%d %%", 5))
                c.dlss5_intensity = intensity;
            ui::tooltip("How much of DLSS 5's picture is shown: 100 % is the model's own, lower blends the capture "
                        "back in, 0 % leaves it as it is.");
            ImGui::PushID("dlss5");
            const int preset = ui::choice("Model", {"Default", "Alternate"}, std::clamp(m.dlss5_preset, 0, 1), column(),
                                          "DLSS 5 has two models: Alternate changes the picture a little more. "
                                          "Switching loads it, and the picture stops for a moment.");
            ImGui::PopID();
            if (preset >= 0) c.dlss5_preset = preset;
            if (m.hdr || m.rtx_now) {
                int white = m.dlss5_white;
                if (ui::slider("HDR white", "##dlss5_white", &white, 203, 1000, "%d nits", 10)) c.dlss5_white = white;
                ui::tooltip("HDR only: the brightness DLSS 5 takes as white (its model is made for SDR pictures). "
                            "Brighter than it, a highlight is kept as it was. Higher: DLSS 5 works on more of the "
                            "highlights, and the rest of the picture looks darker to it. Lower: the other way. 515 is "
                            "the classic engine's.");
            }
        }
    }
    {
        if (!m.framegen_available) ImGui::BeginDisabled();
        bool fg = m.framegen && m.framegen_available;
        if (ui::toggle("Frame generation", &fg)) c.framegen = fg;
        if (!m.framegen_available) {
            ImGui::EndDisabled();
            const std::string why = "Frame generation cannot run here: " + m.framegen_why + ".";
            ui::note(why.c_str());
        } else if (m.framegen) {
            const int frames = ui::choice("Rate", {"2x", "3x", "4x"}, std::clamp(m.multiplier, 2, 4) - 2, column(),
                                          "How many frames are shown for each of the game's: 2x makes 30 fps look "
                                          "like 60, 3x like 90, 4x like 120. Where the display or the GPU cannot keep "
                                          "up with that many, the highest that holds steady is shown.");
            if (frames >= 0) c.multiplier = frames + 2;
            // NVIDIA Video Frame Generation, where it is downloaded (or chosen).
            if (m.vfg_offered || m.framegen_nvidia) {
                const int by = ui::choice("Made by", {"Glasir", "NVIDIA"}, m.framegen_nvidia ? 1 : 0, column(),
                                          "Glasir: its own frame generation. NVIDIA: NVIDIA Video Frame Generation.");
                if (by >= 0) c.framegen_nvidia = by == 1;
            }
            // Chosen, but it could not run: Glasir's own makes the frames.
            const bool fallen_back = m.framegen_nvidia && m.vfg_state == "unavailable";
            if (fallen_back) {
                const std::string why = "NVIDIA Video Frame Generation could not run (" + m.vfg_why +
                                        "): Glasir's own makes the frames.";
                ui::warn(why.c_str());
            } else if (m.framegen_nvidia) {
                static const char *const kPicked[] = {"Auto: Low", "Auto: Medium", "Auto: High"};
                const char *const pick =
                    m.nvidia_quality == 3 && m.vfg_state == "on" ? kPicked[std::clamp(m.vfg_mode, 0, 2)] : "Auto";
                ImGui::PushID("nvidia");
                const int q = ui::choice("Quality", {"Low", "Medium", "High", pick}, std::clamp(m.nvidia_quality, 0, 3),
                                         column(),
                                         "NVIDIA's model. A larger one is cleaner and takes more GPU time, which adds "
                                         "delay. High is for 30 fps games with DLSS 5 off: with DLSS 5 on, Medium "
                                         "gives more even frames.\nAuto picks the largest that keeps up with the game, "
                                         "and picks again when the load changes.");
                ImGui::PopID();
                if (q >= 0) c.nvidia_quality = q;
                if (m.nvidia_quality == 2 && m.dlss5 && m.dlss5_state == "on")
                    ui::note("With DLSS 5 on, Medium gives more even frames.");
            }
            if (m.framegen_state == "paused" && !m.framegen_why.empty()) {
                const std::string why = "Paused: " + m.framegen_why + ".";
                ui::note(why.c_str());
            } else if (m.framegen_now > 1 && m.framegen_now < m.multiplier && !m.framegen_why.empty()) {
                char text[160];
                std::snprintf(text, sizeof(text), "Showing %dx: %s.", m.framegen_now, m.framegen_why.c_str());
                ui::note(text);
            }
        }
    }
    if (ui::disclosure("Sharpness and scaling", &g_state.more_scaling)) {
        const int sharpen = ui::choice("Sharpen", {"Off", "Low", "Medium", "High"}, std::clamp(m.sharpen, 0, 3), column(),
                                       "Sharpens the picture as it is shown, whatever its size, for next to no GPU "
                                       "time. High also brings up a game's grain. FSR 1 has sharpening of its own: "
                                       "this adds to it. With NVIDIA's scaling it sharpens what that made.");
        if (sharpen >= 0) c.sharpen = sharpen;
        // native::Scaling for each choice: Lanczos, FSR 1, and NVIDIA's on an NVIDIA GPU (or chosen).
        static constexpr int kModes[] = {0, 1, 2, 5};
        const bool nvidia_modes = m.nvidia_gpu || m.scaling == 2 || m.scaling == 5;
        int mode_at = -1;
        for (int i = 0; i < 4; ++i)
            if (kModes[i] == m.scaling) mode_at = i;
        const char *const kTip =
            "How the capture is scaled to its place on the screen. Lanczos: as mpv scales. FSR 1: AMD's "
            "edge-adaptive upscaling, sharper (scaling down, Lanczos either way). VSR: NVIDIA RTX Video Super "
            "Resolution, its quality level set in the NVIDIA app (System, Video). NVIDIA SR: NVIDIA's Video Super "
            "Resolution with quality levels. G-SYNC stays on with both here.";
        const int scaling = nvidia_modes ? ui::choice("Scaling", {"Lanczos", "FSR 1", "VSR", "NVIDIA SR"}, mode_at, column(), kTip)
                                         : ui::choice("Scaling", {"Lanczos", "FSR 1"}, mode_at, column(), kTip);
        if (scaling >= 0) c.scaling = kModes[scaling];
        const bool upscaling = m.place_w > 0 && (m.place_w > m.video_w * 1.001 || m.place_h > m.video_h * 1.001);
        const bool target_larger = m.scale_to > 0 && m.video_h > 0 && m.scale_to > m.video_h * 1.001;
        if (m.scaling == 5) {
            ImGui::PushID("scaling");
            const int q = ui::choice("Quality", {"Low", "Medium", "High", "Ultra"}, std::clamp(m.scaling_quality, 0, 3),
                                     column(),
                                     "NVIDIA's quality level. A higher one is a larger model and takes more GPU time, "
                                     "which DLSS 5 and frame generation also need.");
            ImGui::PopID();
            if (q >= 0) c.scaling_quality = q;
        }
        if (m.scaling == 3 || m.scaling == 4) {
            ui::note("Not in the native engine: ArtCNN and Anime4K are in engine.backend = classic. FSR 1 scales "
                     "instead.");
        } else if (m.scaling == 2 && !m.vsr_ok && !m.vsr_why.empty() && (upscaling || target_larger)) {
            const std::string why = "RTX VSR cannot run here (" + m.vsr_why + "): FSR 1 scales instead.";
            ui::warn(why.c_str());
        } else if (m.scaling == 5 && !m.sr_ok && !m.sr_why.empty() && (upscaling || target_larger)) {
            const std::string why = "NVIDIA Super Resolution cannot run here (" + m.sr_why + "): FSR 1 scales instead.";
            ui::warn(why.c_str());
        } else if (m.place_w > 0 && m.place_w <= m.video_w && m.place_h <= m.video_h && m.scale_to <= 0)
            ui::note(m.place_w < m.video_w ? "Not used now: the capture is larger than the window, and is scaled "
                                             "down to it (Lanczos)."
                                           : "Not used now: the capture already fills the window.");
        static constexpr int kLines[] = {1440, 2160, 4320};
        if (m.scale_to > 0) g_state.supersample_lines = m.scale_to;
        bool on = m.scale_to > 0;
        if (ui::toggle("Supersample", &on,
                       "Has the scaling make a size of its own first (Scale to), from which the picture goes to the "
                       "screen: larger than the screen, it is scaled down to it, for smoother edges and more GPU "
                       "time. Off: the picture is scaled to the screen and no further.")) {
            int lines = g_state.supersample_lines;
            for (int i = 0; lines <= 0 && i < 3; ++i)
                if (kLines[i] > std::max(m.place_h, m.video_h) || i == 2) lines = kLines[i];
            c.scale_to = on ? lines : 0;
        }
        if (m.scale_to > 0) {
            int at = -1;
            for (int i = 0; i < 3; ++i)
                if (kLines[i] == m.scale_to) at = i;
            const int to = ui::choice("Scale to", {"1440p", "4K", "8K"}, at, column(),
                                      "The size the picture is scaled up to before it goes to the screen. A scaling "
                                      "makes it at most four times larger.");
            if (to >= 0) c.scale_to = kLines[to];
            if (m.scaling == 0)
                ui::note("Not used now: Lanczos goes straight to the screen. Pick FSR 1.");
            else if (m.video_h > 0 && m.scale_to <= m.video_h)
                ui::note("Not used now: the capture is as large as this size.");
        }
        bool first = m.enhance_first;
        if (ui::toggle("DLSS 5 before scaling", &first,
                       "Runs DLSS 5 on the capture at its own size, then scales it. Off: the picture is scaled "
                       "first and DLSS 5 runs at the screen's size, as in the classic engine."))
            c.enhance_first = first;
        if (m.enhance_first && !(m.dlss5 && m.dlss5_state == "on")) ui::note("Not used now: DLSS 5 is off.");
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
            // NVIDIA RTX Video HDR, on an NVIDIA GPU: the screen stays in HDR and an SDR signal is turned into HDR.
            const bool rtx_offered = m.live && m.picture == 2 && m.nvidia_gpu;
            bool rtx = m.rtx_hdr;
            if (rtx_offered &&
                ui::toggle("RTX HDR for SDR", &rtx,
                           "When the console sends SDR, NVIDIA RTX Video HDR turns it into HDR and the screen stays in "
                           "HDR. Glasir tells SDR from HDR by the picture. Off: everything is shown as HDR."))
                c.rtx_hdr = rtx;
            if (m.picture == 0) {
                ui::note(m.hdr ? "The console sends HDR." : "The console sends SDR.");
            } else if (rtx_offered && m.rtx_hdr && m.rtx_now) {
                const std::string why = "The console sends SDR. RTX Video HDR could not start here (" + m.rtx_why + ").";
                ui::note(m.rtx_state == "unavailable" ? why.c_str() : "The console sends SDR: shown in HDR by RTX Video HDR.");
            }
        }
        bool hud = m.hud;
        if (ui::toggle("Status HUD", &hud,
                       "Shows a small status strip (SDR/HDR, fps, G-SYNC) in the top-left corner. F7 toggles it while "
                       "playing."))
            c.hud = hud;
        // NVIDIA Reflex's low latency mode, where the driver has it.
        if (m.reflex) {
            // "Reflex" alone: the label has the room of "Scale to".
            const int latency = ui::choice("Reflex", {"Off", "On", "Boost"}, std::clamp(m.low_latency, 0, 2), column(),
                                           "NVIDIA Reflex's low latency mode. With frame generation on a GPU that has "
                                           "time to spare, frames reach the screen a few milliseconds sooner and more "
                                           "evenly. Where DLSS 5 keeps the GPU busy it changes little. Boost also keeps "
                                           "the GPU at full clock speed: more power and heat.");
            if (latency >= 0) c.low_latency = latency;
        }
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
    ui::note("Tab or Esc closes \xC2\xB7 F6 DLSS 5 \xC2\xB7 F7 HUD \xC2\xB7 F8 frame generation \xC2\xB7 S screenshot \xC2\xB7 "
             "F9 bug report");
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
