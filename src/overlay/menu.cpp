// SPDX-License-Identifier: MIT
#include "menu.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <string>

#include <imgui.h>

#include "ini_edit.h"
#include "ui_style.h"
#include "ui_widgets.h"

namespace glasir::overlay {
namespace {

// A value the menu shows that mpv owns: mpv's value, except for a moment
// after the menu changed it (until mpv's answer comes back) and while it is
// being dragged.
struct Synced {
    int value = 0;
    double hold_until = -1;
    void follow(int from_mpv, double now) {
        if (now >= hold_until) value = from_mpv;
    }
    void changed(double now) { hold_until = now + 0.75; }
};

struct MenuState {
    int last_frame = -10;
    Synced volume, boost, delay;
    int borderless = -1;  // full screen (1) or a window (0) since the menu switched it; -1: as mpv started
    int picture = -1;     // Automatic, SDR or HDR since the menu switched it; -1: as mpv started
    int rtx_hdr = -1;     // RTX HDR for SDR likewise
    bool more_scaling = false, more_display = false, more_sound = false;  // a card's group of settings is open
    int supersample_lines = 0;  // the size Supersample last had, for switching it on again; 0: none yet
};
MenuState g_menu;

void save(const MenuFrame &f, const char *section, const char *key, const std::string &value) {
    if (f.settings_path.empty()) return;
    if (!ini_save_values(f.settings_path, {{section, key, value}}))
        reshade::log::message(reshade::log::level::warning, "Glasir menu: could not save a setting to glasir.ini");
}

// Where a line's control starts, after its label (ui::choice puts the
// choices under the label where they would be squeezed beside it).
float column() { return ImGui::GetFontSize() * 4.4f; }

// What the frames are shown as now: Glasir says when it changes while playing.
bool signal_hdr(const MenuFrame &f, const MpvState &mpv) { return mpv.signal.empty() ? f.source_hdr : mpv.signal == "hdr"; }
int picture_mode(const MenuFrame &f) { return g_menu.picture >= 0 ? g_menu.picture : f.picture; }

// The picture as large as fits mpv's window: how many times its own size
// (0: not known yet). Over 1, it is scaled up to get there.
double window_fit(const MpvState &mpv) {
    if (mpv.width <= 0 || mpv.height <= 0 || mpv.osd.w <= 0 || mpv.osd.h <= 0) return 0;
    return std::min(double(mpv.osd.w) / mpv.width, double(mpv.osd.h) / mpv.height);
}

// The menu's first line: the picture's way to the screen, in order - its size
// as it comes, the size a scaling makes it and which, the size it is shown at
// where that is another, and Sharpen where it runs: on mpv's finished
// picture, which with NVIDIA Super Resolution is the capture before the
// add-on scales it.
std::string picture_line(const MpvState &mpv) {
    char text[160];
    std::string out;
    if (mpv.width <= 0 || mpv.height <= 0) return out;
    std::snprintf(text, sizeof(text), "%dx%d", mpv.width, mpv.height);
    out = text;
    static const char *const kSharpen[] = {"", "Low", "Medium", "High"};
    const std::string sharpen = mpv.sharpen > 0 ? std::string("Sharpen ") + kSharpen[std::min(mpv.sharpen, 3)] : "";
    // Its place in the window (as large as fits), once mpv has said how large the window is.
    const double fit = window_fit(mpv);
    const int place_w = int(std::lround(mpv.width * fit)), place_h = int(std::lround(mpv.height * fit));
    auto size = [&](int w, int h, const char *note) {
        std::snprintf(text, sizeof(text), " \xE2\x86\x92 %dx%d%s%s%s", w, h, note ? " (" : "", note ? note : "", note ? ")" : "");
        out += text;
    };
    // What a scaling makes it, and which: the add-on says for its own (of the frame being presented),
    // glasir_scaling.lua for what it has in place in mpv.
    static const char *const kModes[] = {"fsr", "vsr", "cnn", "anime4k"};
    static const char *const kNames[] = {"FSR 1", "VSR", "ArtCNN", "Anime4K"};
    int w = 0, h = 0;
    char mode[16] = "";
    const char *by = nullptr;
    const ScalerHost &scaler = scaler_host();
    if (scaler.made && scaler.made(w, h)) {
        by = "NVIDIA SR";
        if (!sharpen.empty()) out += " (" + sharpen + ")";  // sharpened before NVIDIA's model
    } else if (sscanf_s(mpv.scaled.c_str(), "%dx%d %15s", &w, &h, mode, unsigned(sizeof(mode))) == 3) {
        for (int i = 0; i < 4; ++i)
            if (std::strcmp(mode, kModes[i]) == 0) by = kNames[i];
    }
    if (by) {
        size(w, h, by);
        // From there to its place, where that is another size (Supersample: down from a larger one).
        if (fit > 0 && (std::abs(w - place_w) > 2 || std::abs(h - place_h) > 2)) size(place_w, place_h, nullptr);
    } else if (fit > 1.001) {
        size(place_w, place_h, "mpv");  // mpv's own scaler takes it there
    } else if (fit > 0 && fit < 0.999) {
        size(place_w, place_h, "scaled down");
    }
    if (!sharpen.empty() && !(by && std::strcmp(by, "NVIDIA SR") == 0)) out += "  \xC2\xB7  " + sharpen;
    return out;
}

// Its second: SDR or HDR, the frame rate, and G-SYNC.
std::string status_line(const MenuFrame &f, const MpvState &mpv) {
    char text[160];
    const bool hdr = signal_hdr(f, mpv);
    const bool rtx_on = mpv.rtx_hdr == "on";
    std::string out = hdr ? "HDR" : rtx_on ? "SDR (RTX HDR)" : "SDR";
    if (picture_mode(f) == 0) out += " (auto)";
    if ((hdr || rtx_on) && mpv.windows_hdr == "off") out += "  \xC2\xB7  Windows HDR off";
    if (f.host && f.host->rates) {
        double source = 0, real = 0, generated = 0;
        f.host->rates(source, real, generated);
        if (generated >= 1)
            std::snprintf(text, sizeof(text), "  \xC2\xB7  %.0f \xE2\x86\x92 %.0f fps", source, real + generated);
        else if (source >= 1)
            std::snprintf(text, sizeof(text), "  \xC2\xB7  %.0f fps", source);
        else
            text[0] = 0;
        out += text;
    }
    // As the NVIDIA driver has it for mpv's window, which is in front while the menu is open.
    if (f.host && f.host->gsync && f.host->gsync() == 1) out += "  \xC2\xB7  G-SYNC";
    return out;
}

void scaling_more(const MenuFrame &f, const MpvState &mpv);
void display_more(const MenuFrame &f, const MpvState &mpv);

// What a player switches while playing: DLSS 5 and frame generation. What
// is set once is in the card's two groups, "Sharpness and scaling" and
// "Display".
void picture(const MenuFrame &f, const MpvState &mpv) {
    ui::section("PICTURE");
    ui::begin_card("picture");
    reshade::api::effect_runtime *rt = f.runtime;
    const reshade::api::effect_technique feed = rt->find_technique("DLSS5_Feed.fx", "DLSS5_Feed");
    // LumeniteFX's motion vectors, in an install whose DLSS 5 is from Glasir
    // 0.1.3 or before (reshade_config.cpp); switched with the feed.
    const reshade::api::effect_technique kernel = rt->find_technique("lumenite_Kernel.fx", "Lumenite_Kernel");
    bool dlss5_on = false;  // for what to say when frame generation falls short
    if (feed.handle == 0) {
        ImGui::BeginDisabled();
        bool off = false;
        ui::toggle("DLSS 5", &off);
        ImGui::EndDisabled();
        ui::note("Not available: needs an NVIDIA RTX 30, 40 or 50 series GPU and its download (Glasir.exe --setup).");
    } else {
        bool on = rt->get_technique_state(feed);
        static double switched_on = -100;
        if (ui::toggle("DLSS 5", &on)) {
            rt->set_technique_state(feed, on);
            if (kernel.handle != 0) rt->set_technique_state(kernel, on);
            save(f, "dlss5", "enabled", on ? "on" : "off");
            if (on) switched_on = ImGui::GetTime();
        }
        if (on && ImGui::GetTime() - switched_on < 10) ui::note("DLSS 5 takes a few seconds to start.");
        dlss5_on = on;
    }

    const Host &h = *f.host;
    const bool ready = h.framegen_ready && h.framegen_ready();
    if (!ready) ImGui::BeginDisabled();
    bool fg = ready && h.framegen_enabled && h.framegen_enabled();
    if (ui::toggle("Frame generation", &fg) && h.set_framegen_enabled) {
        h.set_framegen_enabled(fg);
        save(f, "framegen", "enabled", fg ? "1" : "0");
    }
    if (ready && fg) {
        const bool fast = h.framegen_fast && h.framegen_fast();
        // NVIDIA Video Frame Generation, where it is installed: who makes the
        // frames, and its model's size in place of Glasir's quality.
        if (h.multiplier && h.set_multiplier) {
            const int frames = ui::choice("Rate", {"2x", "3x", "4x"}, h.multiplier() - 2, column(),
                                          "Frames shown for each of the game's. Where the display or GPU cannot keep "
                                          "up, the highest steady rate is shown.",
                                          {"Two frames for each of the game's: 30 fps looks like 60, 60 like 120.",
                                           "Three frames for each of the game's: 30 fps looks like 90.",
                                           "Four frames for each of the game's: 30 fps looks like 120."});
            if (frames >= 0) {
                h.set_multiplier(frames + 2);
                save(f, "framegen", "multiplier", std::to_string(frames + 2));
            }
        }
        const bool offered = h.nvidia_offered && h.nvidia_offered() && h.framegen_nvidia && h.set_framegen_nvidia;
        bool nvidia = offered && h.framegen_nvidia();
        if (offered) {
            const int by = ui::choice("Made by", {"Glasir", "NVIDIA"}, nvidia ? 1 : 0, column(),
                                      "Whose frame generation makes the frames.",
                                      {"Glasir's own frame generation, on any GPU.",
                                       "NVIDIA Video Frame Generation (RTX 40 or 50 series)."});
            if (by >= 0) {
                nvidia = by == 1;
                h.set_framegen_nvidia(nvidia);
                save(f, "framegen", "method", nvidia ? "nvidia" : "glasir");
            }
        }
        // Chosen, but it could not run: Glasir's own makes the frames, and its quality is the one to set.
        const bool fallen_back = nvidia && h.nvidia_state && h.nvidia_state() < 0;
        if (fallen_back)
            ui::warn("NVIDIA Video Frame Generation could not run (ReShade.log says why): Glasir's own makes the frames.");
        nvidia = nvidia && !fallen_back;
        if (nvidia && h.nvidia_quality && h.set_nvidia_quality) {
            static const char *const kQuality[] = {"low", "medium", "high", "auto"};
            // Auto says which model it has picked.
            static const char *const kPicked[] = {"Auto: Low", "Auto: Medium", "Auto: High"};
            const int now = h.nvidia_quality_now ? std::clamp(h.nvidia_quality_now(), 0, 2) : 1;
            const char *const pick = h.nvidia_quality() == 3 && h.nvidia_state && h.nvidia_state() > 0 ? kPicked[now] : "Auto";
            ImGui::PushID("nvidia");
            const int q = ui::choice("Quality", {"Low", "Medium", "High", pick}, h.nvidia_quality(), column(),
                                     "NVIDIA's model: a larger one is cleaner, and takes more GPU time and delay.",
                                     {"The smallest model: the least GPU time and delay.",
                                      "A middle model: the most even frames with DLSS 5 on.",
                                      "The largest model: for 30 fps games with DLSS 5 off.",
                                      "Picks the largest model that keeps up, and again when the load changes."});
            ImGui::PopID();
            if (q >= 0) {
                h.set_nvidia_quality(q);
                save(f, "framegen", "nvidia_quality", kQuality[q]);
            }
            // The largest model behind the DLSS 5 pass leaves the real frame little time after it.
            if (h.nvidia_quality() == 2 && dlss5_on) ui::note("With DLSS 5 on, Medium gives more even frames.");
        } else {
            const int q = ui::choice("Quality", {"High", "Fast"}, fast ? 1 : 0, column(),
                                     "How Glasir's frame generation spends GPU time.",
                                     {"The cleanest frames.", "About half the GPU time, a little less clean."});
            if (q >= 0 && h.set_framegen_fast) {
                h.set_framegen_fast(q == 1);
                save(f, "framegen", "quality", q == 1 ? "fast" : "high");
            }
        }
        if (h.framegen_status) {
            const FramegenStatus st = h.framegen_status();
            char text[200];
            if (st.kind == FramegenStatus::Paused) {
                std::snprintf(text, sizeof(text),
                              "Paused, back in %.0f s: the GPU could not keep up (mpv dropped frames). "
                              "Fast quality or a lighter DLSS 5 setting leaves it more room.",
                              std::ceil(st.seconds_left));
                ui::warn(text);
            } else if (st.kind == FramegenStatus::TooFast) {
                std::snprintf(text, sizeof(text), "Not doubling: the display shows at most %d Hz.", st.display_hz);
                ui::note(text);
            } else if (st.kind == FramegenStatus::Fewer) {
                std::snprintf(text, sizeof(text), "Showing %dx, not %dx: the display shows at most %d Hz.", st.frames,
                              st.wanted, st.display_hz);
                ui::alert(text);
            } else if (st.kind == FramegenStatus::Behind) {
                // What would leave it room: DLSS 5 takes the most by far, then NVIDIA's larger models.
                const char *room = dlss5_on ? " Turning DLSS 5 off leaves it room."
                                   : nvidia && h.nvidia_quality && (h.nvidia_quality() == 1 || h.nvidia_quality() == 2)
                                       ? " A lower Quality leaves it room."
                                   : !nvidia && !fast ? " Fast quality leaves it room."
                                                      : "";
                std::snprintf(text, sizeof(text),
                              "Showing %dx, not %dx: the GPU cannot finish more frames in time here, and uneven "
                              "frames look worse than fewer.%s",
                              st.frames, st.wanted, room);
                ui::alert(text);
            } else if (st.kind == FramegenStatus::Short) {
                std::snprintf(text, sizeof(text),
                              "Reaching about %.0f of %.0f fps: frames are being left out, so motion is uneven. A "
                              "lower rate looks smoother.",
                              st.fps, st.target_fps);
                ui::alert(text);
            }
        }
    }
    if (!ready) {
        ImGui::EndDisabled();
        ui::note("Frame generation needs Glasir's own capture with dedup (not the DirectShow fallback).");
    }
    const bool hdr_now = signal_hdr(f, mpv) || mpv.rtx_hdr == "on";
    if (hdr_now && mpv.windows_hdr == "off")
        ui::warn("Windows HDR is off on this display. Press Win+Alt+B or turn on Use HDR in Windows Display settings.");
    // What is set once, in two groups that say what is in them.
    if (mpv.connected) {
        if (ui::disclosure("Sharpness and scaling", &g_menu.more_scaling)) scaling_more(f, mpv);
        if (ui::disclosure("Display", &g_menu.more_display)) display_more(f, mpv);
    }
    ui::end_card();
}

// Volume and mute; boost and delay are under the card's "More".
void sound(const MenuFrame &f, const MpvState &mpv, double now) {
    ui::section("SOUND");
    ui::begin_card("sound");
    MpvClient &c = *f.mpv;
    if (mpv.volume >= 0) g_menu.volume.follow(int(std::lround(mpv.volume)), now);
    if (ui::slider("Volume", "##volume", &g_menu.volume.value, 0, 100, "%d %%", 2)) {
        g_menu.volume.changed(now);
        c.command({"set", "volume", std::to_string(g_menu.volume.value)});
    }
    if (ImGui::IsItemActive()) g_menu.volume.changed(now);
    bool mute = mpv.mute;
    if (ui::toggle("Mute", &mute)) c.command({"set", "mute", mute ? "yes" : "no"});
    if (mpv.boost < 0) {
        ui::note("The card's sound is off or not found (logs\\audio.log).");
    } else if (ui::disclosure("More", &g_menu.more_sound)) {
        g_menu.boost.follow(mpv.boost, now);
        if (ui::slider("Boost", "##boost", &g_menu.boost.value, 100, 400, "%d %%", 10)) {
            g_menu.boost.changed(now);
            c.command({"script-message", "glasir-audio-boost", std::to_string(g_menu.boost.value), "quiet"});
        }
        if (ImGui::IsItemActive()) g_menu.boost.changed(now);
        g_menu.delay.follow(std::max(mpv.delay, 0), now);
        if (ui::slider("Audio delay", "##delay", &g_menu.delay.value, 0, 500, "%d ms", 5)) {
            g_menu.delay.changed(now);
            c.command({"script-message", "glasir-audio-delay", std::to_string(g_menu.delay.value), "quiet"});
        }
        if (ImGui::IsItemActive()) g_menu.delay.changed(now);
        ui::tooltip("Holds the sound back to match the picture, which DLSS 5 and frame generation delay.");
        if (mpv.auto_delay >= 0) {
            bool auto_delay = mpv.auto_delay == 1;
            if (ui::toggle("Follow frame generation", &auto_delay,
                           "Adds frame generation's delay to Audio delay while it runs. Set Audio delay with frame "
                           "generation off.")) {
                c.command({"script-message", "glasir-audio-auto-delay", auto_delay ? "1" : "0"});
                save(f, "audio", "auto_delay", auto_delay ? "1" : "0");
            }
            if (auto_delay && !(f.host && f.host->framegen_enabled && f.host->framegen_enabled())) {
                ui::note("Not used now: frame generation is off.");
            } else if (auto_delay && mpv.fg_delay > 0) {
                char note[96];
                const int total = std::min(g_menu.delay.value + mpv.fg_delay, 1000);
                std::snprintf(note, sizeof(note), "+%d ms for frame generation (total %d ms).", mpv.fg_delay, total);
                ui::note(note);
            }
        }
    }
    ui::end_card();
}

// What is set once about how sharp the picture is, under "Sharpness and
// scaling" in its card: Sharpen, how a smaller capture is scaled up, and
// Supersample. Each says so when it does nothing as things are.
void scaling_more(const MenuFrame &f, const MpvState &mpv) {
    // FSR 1's sharpening pass on the picture as it is shown (glasir_rcas.glsl), whatever scaled it.
    if (mpv.sharpen >= 0) {
        static const char *const kSharpen[] = {"off", "low", "medium", "high"};
        const int sharpen = ui::choice("Sharpen", {"Off", "Low", "Medium", "High"}, std::min(mpv.sharpen, 3), column(),
                                       "Sharpens the picture as it is shown, for next to no GPU time. It adds to "
                                       "FSR 1's own; with NVIDIA SR it sharpens the capture first.",
                                       {"No sharpening pass.", "A light touch.", "Clearly crisper.",
                                        "The strongest: also brings up a game's grain."});
        if (sharpen >= 0) {
            f.mpv->command({"script-message", "glasir-sharpen", std::to_string(sharpen)});
            save(f, "video", "sharpen", kSharpen[sharpen]);
        }
    }
    // Scaling up (glasir_scaling.lua in mpv): switched at once.
    if (!mpv.scaling.empty()) {
        // What is used as things are: a scaling where the picture is made larger - to the size
        // Supersample names, or else to its place in the window.
        const double fit = window_fit(mpv);
        const bool supersample = mpv.target > 0;
        const bool target_larger = supersample && mpv.height > 0 && mpv.target > mpv.height * 1.001;
        static const char *const kModes[] = {"mpv", "fsr", "vsr", "nvidia", "cnn", "anime4k"};
        static const char *const kLabels[] = {"mpv (Lanczos)", "FSR 1 (sharper)", "VSR (NVIDIA RTX, Intel)",
                                              "NVIDIA SR (quality levels, G-SYNC)", "ArtCNN (more GPU time)",
                                              "Anime4K (more GPU time)"};
        static const char *const kTips[] = {
            "mpv's own scaler: soft and clean, the lightest on the GPU.",
            "AMD's edge-adaptive upscaling: sharper, on any GPU.",
            "The GPU's video super resolution. NVIDIA's: quality set in the NVIDIA app, and no G-SYNC while it runs.",
            "NVIDIA's models for clean pictures, run by Glasir: a choice of quality, and G-SYNC stays on.",
            "A neural scaler with the most detail, for more GPU time.",
            "Made for cel-shaded and drawn styles, for more GPU time.",
        };
        constexpr int kCount = 6, kNvidia = 3;
        int current = -1;
        for (int i = 0; i < kCount; ++i)
            if (mpv.scaling == kModes[i]) current = i;
        // Glasir's own run of NVIDIA's super resolution: on an NVIDIA GPU (the driver answers the add-on).
        const ScalerHost &scaler = scaler_host();
        const bool nvidia_gpu = f.host->low_latency && f.host->low_latency() >= 0;
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("Scaling");
        ui::tooltip("How a capture smaller than the screen is scaled up, before DLSS 5.");
        ImGui::SameLine(column());
        ImGui::SetNextItemWidth(-1);
        if (ui::begin_combo("##scaling", current >= 0 ? kLabels[current] : mpv.scaling.c_str())) {
            for (int i = 0; i < kCount; ++i) {
                if (i == kNvidia && !nvidia_gpu && i != current) continue;
                const bool picked = ImGui::Selectable(kLabels[i], i == current) && i != current;
                ui::tooltip(kTips[i]);
                if (picked) {
                    f.mpv->command({"script-message", "glasir-scaling", kModes[i]});
                    save(f, "video", "scaling", kModes[i]);
                }
                if (i == current) ImGui::SetItemDefaultFocus();  // the keyboard starts on the one in use
            }
            ImGui::EndCombo();
        }
        // Nothing for it to scale up: say so, or the choice looks as if it did something.
        if (fit > 0 && fit <= 1.001 && !(target_larger && mpv.scaling != "mpv"))
            ui::note(fit < 0.999 ? "Not used now: the capture is larger than the window, and is scaled down to it."
                                 : "Not used now: the capture already fills the window.");
        else if (fit > 1.001 && supersample && mpv.height > 0 && !target_larger && mpv.scaling != "mpv")
            ui::note("Not used now: the capture is as large as Supersample's size, so mpv's own scaler takes it to "
                     "the window.");
        // NVIDIA Super Resolution's model, switched at once.
        if (current == kNvidia && scaler.level && scaler.set_level) {
            static const char *const kQuality[] = {"low", "medium", "high", "ultra"};
            ImGui::PushID("scaling");
            const int q = ui::choice("Quality", {"Low", "Medium", "High", "Ultra"}, scaler.level(), column(),
                                     "NVIDIA's model: a higher level is larger and takes more GPU time.",
                                     {"The smallest model: leaves the most GPU time for DLSS 5 and frame generation.",
                                      "A middle model: a good pick beside DLSS 5 or frame generation.",
                                      "A larger model: best without DLSS 5 or frame generation.",
                                      "The largest model: the most GPU time, for when nothing else runs."});
            ImGui::PopID();
            if (q >= 0) {
                scaler.set_level(q);
                save(f, "video", "scaling_quality", kQuality[q]);
            }
            if (scaler.state && scaler.state() < 0)
                ui::warn("NVIDIA Super Resolution cannot run here (ReShade.log says why; Glasir's window offers its "
                         "download): FSR 1 scales instead.");
            // Supersampling a capture larger than the window: the add-on only gets the picture at the window's
            // size, so FSR 1 makes the larger one in mpv.
            else if (fit > 0 && fit < 0.999 && target_larger)
                ui::note("Not used now: the capture is larger than the window, so FSR 1 makes Supersample's size.");
        }
        // Supersample (glasir.ini video.scale_to): the scaling makes a size of its own, which then
        // goes to the screen - down from a larger one. One switch to have it or not; its size only
        // while it is on.
        if (mpv.target >= 0) {
            static constexpr int kLines[] = {1440, 2160, 4320};
            if (supersample) g_menu.supersample_lines = mpv.target;
            bool on = supersample;
            if (ui::toggle("Supersample", &on,
                           "Scales to a size larger than the screen first, then down to it: smoother edges for more "
                           "GPU time. Off: scaled to the screen only.")) {
                // The size it had before, or the first one taller than the window and the capture.
                int lines = g_menu.supersample_lines;
                for (int i = 0; lines <= 0 && i < 3; ++i)
                    if (kLines[i] > std::max(mpv.osd.h, mpv.height) || i == 2) lines = kLines[i];
                f.mpv->command({"script-message", "glasir-target", std::to_string(on ? lines : 0)});
                save(f, "video", "scale_to", on ? std::to_string(lines) : "screen");
            }
            if (supersample) {
                int at = -1;  // a height from glasir.ini that is none of these: none is lit
                for (int i = 0; i < 3; ++i)
                    if (kLines[i] == mpv.target) at = i;
                const int to = ui::choice("Scale to", {"1440p", "4K", "8K"}, at, column(),
                                          "The size the picture is scaled up to before it goes to the screen.",
                                          {"2560x1440: the lightest; supersamples a 1080p screen.",
                                           "3840x2160: supersamples a 1440p screen.",
                                           "7680x4320: the most GPU time. A scaling makes at most 4x the capture's "
                                           "size."});
                if (to >= 0) {
                    f.mpv->command({"script-message", "glasir-target", std::to_string(kLines[to])});
                    save(f, "video", "scale_to", std::to_string(kLines[to]));
                }
                if (mpv.scaling == "mpv")
                    ui::note("Not used now: mpv's own scaling goes straight to the screen. Pick another Scaling.");
                else if (mpv.height > 0 && !target_larger)
                    ui::note("Not used now: the capture is as large as this size.");
            }
        }
    }
}

// How the picture is shown, under "Display" in its card: the window, SDR or
// HDR, and NVIDIA Reflex.
void display_more(const MenuFrame &f, const MpvState &mpv) {
    // Glasir moves mpv's window (and the black around a picture of another
    // shape than the screen); mpv changes its border.
    // Full screen is mpv's own (f and a double-click switch it too); leaving
    // it goes back to the borderless window or the window it came from.
    const bool borderless = g_menu.borderless < 0 ? f.borderless : g_menu.borderless == 1;
    const int shown = ui::choice("Show as", {"Full screen", "Borderless", "Window"}, mpv.fullscreen ? 0 : borderless ? 1 : 2,
                                 column(), "How the picture's window is shown.",
                                 {"mpv's own full screen, as f or a double-click switches it.",
                                  "A window without a frame that fills the screen.",
                                  "An ordinary window with a frame, to move and size."});
    if (shown == 0) {
        f.mpv->command({"set", "fullscreen", "yes"});
        save(f, "window", "mode", "fullscreen");
    } else if (shown > 0) {
        g_menu.borderless = shown == 1 ? 1 : 0;
        f.mpv->command({"script-message", "glasir-window", shown == 1 ? "borderless" : "windowed"});
        save(f, "window", "mode", shown == 1 ? "borderless" : "windowed");
    }
    // A borderless window smaller than the screen (the black bars skipped) is flipped straight to the
    // screen only while Windows gives it an overlay plane; composed, G-SYNC cannot follow it.
    if (borderless && !mpv.fullscreen && f.host->composed && f.host->composed() == 1)
        ui::note("Windows is composing this window, so G-SYNC cannot follow it. Full screen does not have that; "
                 "nor does Borderless with \"Skip the black bars\" off (Glasir's window).");
    const bool hdr = signal_hdr(f, mpv);
    if (hdr || f.hdr_available) {  // a card without HDR modes has nothing to switch to
        static constexpr const char *kPicture[] = {"auto", "sdr", "hdr"};
        const int mode = picture_mode(f);
        const int picture = ui::choice(
            "Picture", {"Automatic", "SDR", "HDR"}, mode, column(),
            f.picture_live ? "Whether the picture is shown as SDR or HDR."
                           : "Whether the picture is shown as SDR or HDR. A change restarts the picture in another mode.",
            {"Tells SDR from HDR by the picture, and follows the console.", "Always SDR, whatever the console sends.",
             "Always HDR, whatever the console sends."});
        if (picture >= 0) {
            save(f, "video", "mode", kPicture[picture]);
            if (f.picture_live) {
                // A 10-bit capture: Glasir shows the same frames as that from now on.
                g_menu.picture = picture;
                f.mpv->command({"script-message", "glasir-picture", kPicture[picture]});
            } else {
                // Glasir starts the picture again in that mode (mpv's exit
                // code 42 asks for that).
                f.mpv->command({"quit", "42"});
            }
        }
        // NVIDIA RTX Video HDR, where the GPU has it: the screen stays in HDR
        // and an SDR signal is turned into HDR.
        bool rtx = (g_menu.rtx_hdr >= 0 ? g_menu.rtx_hdr : f.rtx_hdr) == 1;
        const bool rtx_offered = f.rtx_hdr >= 0 && f.picture_live && picture_mode(f) == 2;
        if (rtx_offered &&
            ui::toggle("RTX HDR for SDR", &rtx,
                       "When the console sends SDR, NVIDIA RTX Video HDR turns it into HDR. Off: everything is "
                       "shown as HDR.")) {
            g_menu.rtx_hdr = rtx ? 1 : 0;
            save(f, "video", "rtx_hdr", rtx ? "1" : "0");
            f.mpv->command({"script-message", "glasir-rtx-hdr", rtx ? "on" : "off"});
        }
        if (picture_mode(f) == 0)
            ui::note(hdr ? "The console sends HDR." : "The console sends SDR.");
        else if (rtx_offered && rtx && !hdr)
            ui::note(mpv.rtx_hdr == "unavailable"
                         ? "The console sends SDR. RTX Video HDR could not start here (it needs HDR on in Windows)."
                         : "The console sends SDR: shown in HDR by RTX Video HDR.");
    }
    if (f.hud) {
        if (ui::toggle("Status HUD", f.hud,
                       "A small strip in the top-left corner: SDR/HDR, fps, G-SYNC. F7 switches it while playing."))
            save(f, "window", "hud", *f.hud ? "1" : "0");
    }
    // NVIDIA Reflex's low latency mode, where the driver has it.
    const Host &h = *f.host;
    if (h.low_latency && h.set_low_latency && h.low_latency() >= 0) {
        static const char *const kLatency[] = {"off", "on", "boost"};
        // "Reflex" alone: the label has the room of "Scale to".
        const int latency = ui::choice("Reflex", {"Off", "On", "Boost"}, h.low_latency(), column(),
                                       "NVIDIA Reflex's low latency mode. It helps most with frame generation on a GPU "
                                       "with time to spare.",
                                       {"No low latency mode.",
                                        "Frames reach the screen a few milliseconds sooner and more evenly.",
                                        "As On, and keeps the GPU at full clock speed: more power and heat."});
        if (latency >= 0) {
            h.set_low_latency(latency);
            save(f, "video", "low_latency", kLatency[latency]);
        }
    }
}

}  // namespace

void apply_style(float scale) { ui::apply_style(scale, 0.92f); }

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

std::string hud_text(const MenuFrame &f, const MpvState &mpv) {
    std::string out = status_line(f, mpv);
    if (f.host && f.host->framegen_enabled && f.host->framegen_enabled() && f.host->framegen_status) {
        const FramegenStatus st = f.host->framegen_status();
        if (st.kind == FramegenStatus::Paused) out += "  \xC2\xB7  FG paused";
    }
    const bool borderless = g_menu.borderless < 0 ? f.borderless : g_menu.borderless == 1;
    if (borderless && !mpv.fullscreen && f.host && f.host->composed && f.host->composed() == 1)
        out += "  \xC2\xB7  Composed";
    return out;
}

D3D11_RECT draw_hud(const std::string &text, float scale, UINT width, UINT height) {
    // Drawn directly onto the foreground draw list rather than an ImGui window:
    // ImGui hides a new window on its first frame and sizes AlwaysAutoResize
    // one frame late, which would cache an empty or clipped pill.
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
    auto clamp_x = [&](float v) { return LONG(std::clamp(int(std::lround(v)), 0, int(width))); };
    auto clamp_y = [&](float v) { return LONG(std::clamp(int(std::lround(v)), 0, int(height))); };
    return D3D11_RECT{clamp_x(p0.x - 2.0f), clamp_y(p0.y - 2.0f), clamp_x(p1.x + 2.0f), clamp_y(p1.y + 2.0f)};
}

// The panel at the right of the picture: what is switched while playing
// (DLSS 5, frame generation, the volume) in sight, what is set once behind
// each card's groups, which stay as they were left while Glasir runs. At the
// top, two lines say what happens to the picture: its way to the screen, and
// SDR or HDR, the rate and G-SYNC.
bool draw_menu(const MenuFrame &f) {
    ImGuiIO &io = ImGui::GetIO();
    const double now = ImGui::GetTime();
    const bool opened = ImGui::GetFrameCount() != g_menu.last_frame + 1;
    g_menu.last_frame = ImGui::GetFrameCount();

    const float width = std::min(io.DisplaySize.x, std::max(io.DisplaySize.x * 0.27f, 400.0f * f.scale));
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x - width, 0));
    ImGui::SetNextWindowSize(ImVec2(width, io.DisplaySize.y));
    if (opened) ImGui::SetNextWindowFocus();
    bool keep = true;
    ImGui::Begin("Glasir", nullptr,
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                     ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings);
    if (opened) ImGui::SetNavCursorVisible(true);  // the first item shows as chosen at once
    const MpvState mpv = f.mpv->state();

    ImGui::PushFont(ui::bold_font(), ImGui::GetStyle().FontSizeBase * 1.5f);
    ImGui::PushStyleColor(ImGuiCol_Text, ui::kGold);
    ImGui::TextUnformatted("Glasir");
    ImGui::PopStyleColor();
    ImGui::PopFont();
    const std::string way = picture_line(mpv);
    if (!way.empty()) ui::note(way.c_str());
    ui::note(status_line(f, mpv).c_str());

    picture(f, mpv);
    if (mpv.connected) {
        sound(f, mpv, now);
    } else {
        ui::note("Connecting to mpv...");
    }

    ImGui::Dummy(ImVec2(0, ImGui::GetStyle().ItemSpacing.y * 0.5f));
    const float half = (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x) * 0.5f;
    if (ImGui::Button("Close", ImVec2(half, 0))) keep = false;
    ImGui::SameLine();
    if (ImGui::Button("Quit Glasir", ImVec2(half, 0))) f.mpv->command({"quit"});
    ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 0.85f);
    ui::note("Tab or Esc closes \xC2\xB7 F6 DLSS 5 \xC2\xB7 F7 HUD \xC2\xB7 F8 frame generation \xC2\xB7 S screenshot \xC2\xB7 F9 bug report");
    ImGui::PopFont();
    ImGui::End();
    return keep;
}

}  // namespace glasir::overlay
