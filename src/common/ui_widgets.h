// SPDX-License-Identifier: MIT
// Glasir's controls in Dear ImGui, for the launcher and the in-game menu: a
// card around a group, a switch, a row of choices, a slider with its value
// beside its label, and a row that opens the settings few people change.
// Each is an ordinary ImGui item underneath (an invisible button or a
// slider), so the mouse, the keyboard's arrows and Space work on them as on
// any other (Dear ImGui draws the keyboard's ring around them). Header only;
// include it where imgui.h is available.
#pragma once
#include <imgui.h>

#include <algorithm>
#include <cfloat>
#include <cstddef>
#include <cmath>
#include <cstdio>
#include <initializer_list>

#include "ui_style.h"

namespace glasir::ui {

inline ImFont *bold_font() {
    ImGuiIO &io = ImGui::GetIO();
    return io.Fonts->Fonts.Size > 1 ? io.Fonts->Fonts[1] : nullptr;
}

// A value that moves to its target over a few frames, kept for the last item.
inline float eased(float target) {
    float *value = ImGui::GetStateStorage()->GetFloatRef(ImGui::GetItemID(), target);
    *value += (target - *value) * std::min(1.0f, ImGui::GetIO().DeltaTime * 18.0f);
    if (std::abs(target - *value) < 0.01f) *value = target;
    return *value;
}

inline void note(const char *text) {
    ImGui::PushStyleColor(ImGuiCol_Text, kTextDim);
    ImGui::TextWrapped("%s", text);
    ImGui::PopStyleColor();
}

// A note that matters now.
inline void warn(const char *text) {
    ImGui::PushStyleColor(ImGuiCol_Text, kGold);
    ImGui::TextWrapped("%s", text);
    ImGui::PopStyleColor();
}

// Something is not working as it was chosen (red).
inline void alert(const char *text) {
    ImGui::PushStyleColor(ImGuiCol_Text, kAlert);
    ImGui::TextWrapped("%s", text);
    ImGui::PopStyleColor();
}

// What the last item is for, shown while the mouse rests on it: a sentence
// or two, wrapped to a short line.
inline void tooltip(const char *text) {
    if (!text || !*text || !ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip)) return;
    const float size = ImGui::GetFontSize();
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(size * 0.65f, size * 0.5f));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(size * 0.4f, size * 0.25f));
    if (ImGui::BeginTooltip()) {
        ImGui::PushTextWrapPos(size * 18.0f);
        ImGui::TextUnformatted(text);
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }
    ImGui::PopStyleVar(2);
}

// The tooltip of a row's i-th choice: its own where it has one, else the
// row's.
inline const char *option_tip(std::initializer_list<const char *> option_tips, int i, const char *tip) {
    if (i >= 0 && std::size_t(i) < option_tips.size() && option_tips.begin()[i]) return option_tips.begin()[i];
    return tip;
}

// A group's name above its card.
inline void section(const char *title) {
    ImGui::Dummy(ImVec2(0, ImGui::GetStyle().ItemSpacing.y * 0.35f));
    ImGui::PushFont(bold_font(), ImGui::GetStyle().FontSizeBase * 0.72f);
    ImGui::PushStyleColor(ImGuiCol_Text, kTextDim);
    ImGui::TextUnformatted(title);
    ImGui::PopStyleColor();
    ImGui::PopFont();
}

// A panel around what follows, as tall as it. The keyboard moves through
// it as through the window around it.
inline void begin_card(const char *id) {
    const ImGuiStyle &s = ImGui::GetStyle();
    ImGui::PushStyleColor(ImGuiCol_ChildBg, kCard);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, s.FrameRounding * 1.5f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(s.WindowPadding.x * 0.72f, s.WindowPadding.y * 0.7f));
    ImGui::BeginChild(id, ImVec2(0, 0),
                      ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_AlwaysAutoResize |
                          ImGuiChildFlags_AlwaysUseWindowPadding | ImGuiChildFlags_NavFlattened,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
}

inline void end_card() {
    ImGui::EndChild();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor();
}

// A faint line between two parts of a card.
inline void divider() {
    const ImGuiStyle &s = ImGui::GetStyle();
    ImGui::Dummy(ImVec2(0, s.ItemSpacing.y * 0.1f));
    const ImVec2 p = ImGui::GetCursorScreenPos();
    ImGui::GetWindowDrawList()->AddLine(p, ImVec2(p.x + ImGui::GetContentRegionAvail().x, p.y),
                                        ImGui::GetColorU32(ImVec4(1, 1, 1, 0.08f)));
    ImGui::Dummy(ImVec2(0, s.ItemSpacing.y * 0.1f));
}

// A switch: the label at the left, the switch at the right, the whole line
// to click; tip: what it is for (tooltip()). True when it was switched.
inline bool toggle(const char *label, bool *value, const char *tip = nullptr) {
    const ImGuiStyle &s = ImGui::GetStyle();
    const float h = ImGui::GetFrameHeight(), w = ImGui::GetContentRegionAvail().x;
    const float track_h = std::floor(h * 0.72f), track_w = std::floor(track_h * 1.85f);
    const ImVec2 p = ImGui::GetCursorScreenPos();
    ImGui::PushID(label);
    const bool pressed = ImGui::InvisibleButton("##toggle", ImVec2(w, h), ImGuiButtonFlags_EnableNav);
    ImGui::PopID();
    if (pressed) *value = !*value;
    tooltip(tip);
    const bool hovered = ImGui::IsItemHovered();
    const float on = eased(*value ? 1.0f : 0.0f);
    ImDrawList *d = ImGui::GetWindowDrawList();
    d->AddText(ImVec2(p.x, p.y + s.FramePadding.y), ImGui::GetColorU32(ImGuiCol_Text), label);
    const ImVec2 t0(p.x + w - track_w, p.y + std::floor((h - track_h) * 0.5f)), t1(p.x + w, t0.y + track_h);
    const float off_alpha = hovered ? 0.24f : 0.16f;
    const ImVec4 track(1.0f + (kGold.x - 1.0f) * on, 1.0f + (kGold.y - 1.0f) * on, 1.0f + (kGold.z - 1.0f) * on,
                       off_alpha + (1.0f - off_alpha) * on);
    d->AddRectFilled(t0, t1, ImGui::GetColorU32(track), track_h * 0.5f);
    const float r = track_h * 0.5f, x = t0.x + r + (track_w - track_h) * on;
    const ImVec4 knob(0.95f - 0.86f * on, 0.95f - 0.87f * on, 0.95f - 0.89f * on, 1.0f);
    d->AddCircleFilled(ImVec2(x, t0.y + r), r - std::max(2.0f, track_h * 0.14f), ImGui::GetColorU32(knob), 24);
    return pressed;
}

// A row of choices, one chosen, across `width` (0: what is left of the
// line); tip: what they are for; option_tips: what each one does, shown on
// that choice alone (a null one, or none: tip). The one clicked if it is not
// the chosen one, else -1.
inline int segmented(const char *id, std::initializer_list<const char *> labels, int current, float width = 0,
                     const char *tip = nullptr, std::initializer_list<const char *> option_tips = {}) {
    const ImGuiStyle &s = ImGui::GetStyle();
    const float h = ImGui::GetFrameHeight();
    if (width <= 0) width = ImGui::GetContentRegionAvail().x;
    float text = 0, widest = 0;
    for (const char *label : labels) {
        const float w = ImGui::CalcTextSize(label).x;
        text += w;
        widest = std::max(widest, w);
    }
    // Equal parts where the longest label fits in one; else each its text
    // and an equal share of the room left.
    const float part = width / float(labels.size());
    const bool equal = widest + s.FramePadding.x <= part;
    const float share = (width - text) / float(labels.size());
    const ImVec2 p = ImGui::GetCursorScreenPos();
    ImDrawList *d = ImGui::GetWindowDrawList();
    const float inset = std::max(2.0f, h * 0.08f), round = s.FrameRounding;
    d->AddRectFilled(p, ImVec2(p.x + width, p.y + h), ImGui::GetColorU32(ImVec4(1, 1, 1, 0.07f)), round);
    ImGui::PushID(id);
    int clicked = -1, i = 0;
    for (const char *label : labels) {
        const float w = std::floor(equal ? part : ImGui::CalcTextSize(label).x + share);
        if (i > 0) ImGui::SameLine(0, 0);
        ImGui::PushID(i);
        if (ImGui::InvisibleButton("##choice", ImVec2(std::max(w, 1.0f), h), ImGuiButtonFlags_EnableNav) && i != current) clicked = i;
        ImGui::PopID();
        tooltip(option_tip(option_tips, i, tip));
        const ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
        const bool chosen = i == current, hovered = ImGui::IsItemHovered();
        if (chosen)
            d->AddRectFilled(ImVec2(a.x + inset, a.y + inset), ImVec2(b.x - inset, b.y - inset), ImGui::GetColorU32(kGold),
                             std::max(0.0f, round - inset));
        else if (hovered)
            d->AddRectFilled(ImVec2(a.x + inset, a.y + inset), ImVec2(b.x - inset, b.y - inset),
                             ImGui::GetColorU32(ImVec4(1, 1, 1, 0.09f)), std::max(0.0f, round - inset));
        const ImVec2 size = ImGui::CalcTextSize(label);
        const ImVec4 ink = chosen ? kOnGold : hovered ? kText : ImVec4(kText.x, kText.y, kText.z, 0.78f);
        d->AddText(ImVec2(std::floor(a.x + (b.x - a.x - size.x) * 0.5f), a.y + s.FramePadding.y), ImGui::GetColorU32(ink), label);
        ++i;
    }
    ImGui::PopID();
    return clicked;
}

// The width segmented() needs to show these choices unsqueezed.
inline float segmented_width(std::initializer_list<const char *> labels) {
    float text = 0;
    for (const char *label : labels) text += ImGui::CalcTextSize(label).x;
    return text + float(labels.size()) * ImGui::GetStyle().FramePadding.x * 2.0f;
}

// A label, and the choices in the rest of the line from `column` on - or
// under the label, across the line, where they would be squeezed there.
// tip: on the label (and on a choice without its own); option_tips: one for
// each choice, as segmented().
inline int choice(const char *label, std::initializer_list<const char *> labels, int current, float column,
                  const char *tip = nullptr, std::initializer_list<const char *> option_tips = {}) {
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(label);
    tooltip(tip);
    const float right = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;
    if (segmented_width(labels) <= right - column) ImGui::SameLine(column);
    return segmented(label, labels, current, 0, tip, option_tips);
}

// The track of a slider across the line (Dear ImGui's slider underneath,
// unseen); true when moved. Left and Right move it by `step` while the
// keyboard is on it (no need to press Enter on it first, as Dear ImGui
// would want).
inline bool slider_track(const char *id, int *value, int lo, int hi, int step) {
    const ImGuiStyle &s = ImGui::GetStyle();
    ImGui::SetNextItemWidth(-1);
    const ImVec4 none(0, 0, 0, 0);
    for (ImGuiCol c : {ImGuiCol_FrameBg, ImGuiCol_FrameBgHovered, ImGuiCol_FrameBgActive, ImGuiCol_SliderGrab,
                       ImGuiCol_SliderGrabActive})
        ImGui::PushStyleColor(c, none);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(s.FramePadding.x, s.FramePadding.y * 0.45f));
    bool changed = ImGui::SliderInt(id, value, lo, hi, "", ImGuiSliderFlags_AlwaysClamp);
    ImGui::PopStyleVar();
    ImGui::PopStyleColor(5);
    if (ImGui::IsItemFocused() && !ImGui::IsItemActive()) {
        int by = 0;
        if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow, true)) by -= step;
        if (ImGui::IsKeyPressed(ImGuiKey_RightArrow, true)) by += step;
        const int next = std::clamp(*value + by, lo, hi);
        if (next != *value) {
            *value = next;
            changed = true;
        }
    }
    const ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
    const bool lit = ImGui::IsItemHovered() || ImGui::IsItemActive();
    const float y = std::floor((a.y + b.y) * 0.5f), r = std::floor((b.y - a.y) * 0.34f), half = std::max(1.5f, r * 0.28f);
    const float t = hi > lo ? float(*value - lo) / float(hi - lo) : 0.0f;
    const float x = a.x + r + (b.x - a.x - 2 * r) * t;
    ImDrawList *d = ImGui::GetWindowDrawList();
    const ImVec4 &fill = kGold;  // dimmed by Dear ImGui's alpha while disabled
    d->AddRectFilled(ImVec2(a.x, y - half), ImVec2(b.x, y + half), ImGui::GetColorU32(ImVec4(1, 1, 1, lit ? 0.20f : 0.14f)), half);
    d->AddRectFilled(ImVec2(a.x, y - half), ImVec2(x, y + half), ImGui::GetColorU32(fill), half);
    d->AddCircleFilled(ImVec2(x, y), lit ? r + 1.0f : r, ImGui::GetColorU32(lit ? kGoldBright : fill), 24);
    return changed;
}

// A slider across the line with its label and value above it; true when
// moved (slider_track).
inline bool slider(const char *label, const char *id, int *value, int lo, int hi, const char *format, int step) {
    char text[32];
    std::snprintf(text, sizeof(text), format, *value);
    const float right = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;
    ImGui::TextUnformatted(label);
    ImGui::SameLine(right - ImGui::CalcTextSize(text).x);
    ImGui::PushStyleColor(ImGuiCol_Text, kTextDim);
    ImGui::TextUnformatted(text);
    ImGui::PopStyleColor();
    return slider_track(id, value, lo, hi, step);
}

// A small round button with a circular arrow: puts something back to its
// default. Dim and not clickable while it is there already. True when pressed.
inline bool reset_button(const char *id, bool active, const char *tip = "Back to the default") {
    const float size = ImGui::GetFontSize() * 1.15f;
    const ImVec2 p = ImGui::GetCursorScreenPos();
    ImGui::BeginDisabled(!active);
    const bool pressed = ImGui::InvisibleButton(id, ImVec2(size, size), ImGuiButtonFlags_EnableNav);
    ImGui::EndDisabled();
    if (active && tip) tooltip(tip);
    const bool hovered = active && ImGui::IsItemHovered();
    ImDrawList *d = ImGui::GetWindowDrawList();
    const ImVec2 c(p.x + size * 0.5f, p.y + size * 0.5f);
    if (hovered) d->AddCircleFilled(c, size * 0.5f, ImGui::GetColorU32(ImVec4(1, 1, 1, 0.12f)), 24);
    const ImU32 ink = ImGui::GetColorU32(!active ? ImVec4(1, 1, 1, 0.22f) : hovered ? kGoldBright : kTextDim);
    const float r = size * 0.26f, t = std::max(1.5f, size * 0.09f);
    const float a0 = -1.9f, a1 = 3.3f;  // radians: a gap at the top left for the arrow
    d->PathArcTo(c, r, a0, a1, 20);
    d->PathStroke(ink, 0, t);
    // The arrowhead at the arc's start, pointing along it.
    const ImVec2 tip_at(c.x + r * std::cos(a0), c.y + r * std::sin(a0));
    const float along = a0 - 1.5708f, h = size * 0.17f;
    const ImVec2 dir(std::cos(along), std::sin(along)), side(-dir.y, dir.x);
    d->AddTriangleFilled(ImVec2(tip_at.x + dir.x * h, tip_at.y + dir.y * h),
                         ImVec2(tip_at.x - side.x * h * 0.8f, tip_at.y - side.y * h * 0.8f),
                         ImVec2(tip_at.x + side.x * h * 0.8f, tip_at.y + side.y * h * 0.8f), ink);
    return pressed;
}

// A slider with its label, its value and a reset to `def` above it.
// divisor 0: the value is shown with an int format ("%d %%"); else value /
// divisor with a float one ("%.2f"). tip: what it is for. True when changed
// (moved or reset).
inline bool slider_reset(const char *label, const char *id, int *value, int lo, int hi, int step, int def,
                         const char *format, float divisor = 0.0f, const char *tip = nullptr) {
    char text[40];
    if (divisor > 0) std::snprintf(text, sizeof(text), format, double(*value) / double(divisor));
    else std::snprintf(text, sizeof(text), format, *value);
    const float button = ImGui::GetFontSize() * 1.15f, gap = ImGui::GetStyle().ItemInnerSpacing.x;
    const float right = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(label);
    if (tip) tooltip(tip);
    ImGui::SameLine(right - button - gap - ImGui::CalcTextSize(text).x);
    ImGui::PushStyleColor(ImGuiCol_Text, *value == def ? kTextDim : kText);
    ImGui::TextUnformatted(text);
    ImGui::PopStyleColor();
    ImGui::SameLine(right - button);
    const float y = ImGui::GetCursorPosY();
    ImGui::SetCursorPosY(y + (ImGui::GetFrameHeight() - button) * 0.5f);
    ImGui::PushID(id);
    bool changed = false;
    if (reset_button("##reset", *value != def)) {
        *value = def;
        changed = true;
    }
    ImGui::PopID();
    ImGui::SetCursorPosY(y + ImGui::GetFrameHeight() + ImGui::GetStyle().ItemSpacing.y * 0.25f);
    if (slider_track(id, value, lo, hi, step)) changed = true;
    if (tip) tooltip(tip);
    return changed;
}

// A row of tabs across the window: each its label, the chosen one bright
// with a gold line under it. The one clicked if it is not the chosen one,
// else -1.
// focus_current: put the keyboard's ring on the chosen tab (when the tab was
// changed some other way, or the window has just opened).
inline int tab_row(const char *id, std::initializer_list<const char *> labels, int current, bool focus_current = false) {
    const ImGuiStyle &s = ImGui::GetStyle();
    const float width = ImGui::GetContentRegionAvail().x, h = ImGui::GetFrameHeight() * 1.25f;
    float text = 0;
    for (const char *label : labels) text += ImGui::CalcTextSize(label).x;
    const float share = std::max(0.0f, (width - text) / float(labels.size()));
    const ImVec2 p = ImGui::GetCursorScreenPos();
    ImDrawList *d = ImGui::GetWindowDrawList();
    d->AddLine(ImVec2(p.x, p.y + h - 1), ImVec2(p.x + width, p.y + h - 1), ImGui::GetColorU32(ImVec4(1, 1, 1, 0.10f)), 1.0f);
    ImGui::PushID(id);
    int clicked = -1, i = 0;
    for (const char *label : labels) {
        const ImVec2 size = ImGui::CalcTextSize(label);
        const float w = std::floor(size.x + share);
        if (i > 0) ImGui::SameLine(0, 0);
        ImGui::PushID(i);
        if (focus_current && i == current) ImGui::SetKeyboardFocusHere();
        if (ImGui::InvisibleButton("##tab", ImVec2(std::max(w, 1.0f), h), ImGuiButtonFlags_EnableNav) && i != current)
            clicked = i;
        ImGui::PopID();
        const ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
        const bool chosen = i == current, hovered = ImGui::IsItemHovered();
        if (hovered && !chosen)
            d->AddRectFilled(ImVec2(a.x + 2, a.y + 2), ImVec2(b.x - 2, b.y - 3), ImGui::GetColorU32(ImVec4(1, 1, 1, 0.06f)),
                             s.FrameRounding);
        if (chosen) {
            const float line = std::max(2.0f, std::floor(h * 0.07f)), inset = std::floor(share * 0.25f);
            d->AddRectFilled(ImVec2(a.x + inset, b.y - line), ImVec2(b.x - inset, b.y), ImGui::GetColorU32(kGold), line);
        }
        const ImVec4 ink = chosen ? kText : hovered ? ImVec4(kText.x, kText.y, kText.z, 0.85f) : kTextDim;
        d->AddText(ImVec2(std::floor(a.x + (b.x - a.x - size.x) * 0.5f), std::floor(a.y + (h - size.y) * 0.5f)),
                   ImGui::GetColorU32(ink), label);
        ++i;
    }
    ImGui::PopID();
    return clicked;
}

// A small rounded label (a state, a size) in the line; colour: its ink.
inline void badge(const char *text, const ImVec4 &colour) {
    const float size = ImGui::GetFontSize() * 0.82f;
    ImFont *font = ImGui::GetFont();
    const ImVec2 ts = font->CalcTextSizeA(size, FLT_MAX, 0.0f, text);
    const float px = size * 0.5f, py = size * 0.18f;
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float h = ImGui::GetFrameHeight() * 0.82f;
    const ImVec2 box(ts.x + px * 2, h);
    ImDrawList *d = ImGui::GetWindowDrawList();
    d->AddRectFilled(p, ImVec2(p.x + box.x, p.y + box.y), ImGui::GetColorU32(ImVec4(colour.x, colour.y, colour.z, 0.16f)),
                     h * 0.5f);
    d->AddText(font, size, ImVec2(p.x + px, p.y + (h - ts.y) * 0.5f - py * 0.0f), ImGui::GetColorU32(colour), text);
    ImGui::Dummy(box);
}

// A list to pick from: Dear ImGui's combo with a small arrow of ours at
// its right end. As ImGui::BeginCombo: true while its list is open (then
// the items, then ImGui::EndCombo).
inline bool begin_combo(const char *id, const char *preview) {
    // Drawn first, under the frame, which lets it show through.
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float w = ImGui::CalcItemWidth(), h = ImGui::GetFrameHeight(), a = ImGui::GetFontSize() * 0.2f;
    const ImVec2 c(p.x + w - ImGui::GetStyle().FramePadding.x - a, p.y + h * 0.5f + a * 0.3f);
    ImDrawList *d = ImGui::GetWindowDrawList();
    const ImU32 ink = ImGui::GetColorU32(kTextDim);
    const float t = std::max(1.5f, ImGui::GetFontSize() * 0.09f);
    d->AddLine(ImVec2(c.x - a, c.y - a), ImVec2(c.x, c.y), ink, t);
    d->AddLine(ImVec2(c.x, c.y), ImVec2(c.x + a, c.y - a), ink, t);
    return ImGui::BeginCombo(id, preview, ImGuiComboFlags_NoArrowButton | ImGuiComboFlags_HeightLarge);
}

// A line that shows or hides what few people change: a small arrow and a
// label. Returns *open.
inline bool disclosure(const char *label, bool *open) {
    const ImGuiStyle &s = ImGui::GetStyle();
    const float h = ImGui::GetFrameHeight(), w = ImGui::GetContentRegionAvail().x;
    const ImVec2 p = ImGui::GetCursorScreenPos();
    if (ImGui::InvisibleButton(label, ImVec2(w, h), ImGuiButtonFlags_EnableNav)) *open = !*open;
    const bool hovered = ImGui::IsItemHovered();
    ImDrawList *d = ImGui::GetWindowDrawList();
    const ImU32 ink = ImGui::GetColorU32(hovered ? kText : kTextDim);
    const float size = ImGui::GetFontSize(), a = size * 0.22f;
    const ImVec2 c(p.x + size * 0.35f, p.y + h * 0.5f);
    if (*open)
        d->AddTriangleFilled(ImVec2(c.x - a, c.y - a * 0.6f), ImVec2(c.x + a, c.y - a * 0.6f), ImVec2(c.x, c.y + a * 0.8f), ink);
    else
        d->AddTriangleFilled(ImVec2(c.x - a * 0.6f, c.y - a), ImVec2(c.x - a * 0.6f, c.y + a), ImVec2(c.x + a * 0.8f, c.y), ink);
    d->AddText(ImVec2(p.x + size * 0.95f, p.y + s.FramePadding.y), ink, label);
    return *open;
}

}  // namespace glasir::ui
