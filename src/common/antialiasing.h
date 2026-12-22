// SPDX-License-Identifier: MIT
#pragma once

#include <initializer_list>
#include <string_view>
#include <type_traits>

namespace glasir {
// The order in both menus, glasir.ini and the native engine's IPC.
enum class AntiAliasing { Off, Fxaa, Smaa };

template <typename Char>
constexpr std::basic_string_view<Char> aa_name(AntiAliasing mode) {
    if constexpr (std::is_same_v<Char, char>)
        return mode == AntiAliasing::Fxaa ? "fxaa" : mode == AntiAliasing::Smaa ? "smaa" : "off";
    else
        return mode == AntiAliasing::Fxaa ? L"fxaa" : mode == AntiAliasing::Smaa ? L"smaa" : L"off";
}

template <typename Char>
constexpr bool parse_aa(std::basic_string_view<Char> value, AntiAliasing &mode) {
    for (auto candidate : {AntiAliasing::Off, AntiAliasing::Fxaa, AntiAliasing::Smaa}) {
        if (value == aa_name<Char>(candidate)) {
            mode = candidate;
            return true;
        }
    }
    return false;
}
}  // namespace glasir
