// SPDX-License-Identifier: MIT
// The native engine's rules that need no GPU (src/native/native_util.h):
// where the picture goes in the window, what each key does, the audio
// messages' "+N"/"-N"/"N"; and glasir.ini's engine.backend.
#include <windows.h>

#include <cstdio>
#include <string>

#include "native_util.h"
#include "settings.h"

using namespace glasir;
using namespace glasir::native;

namespace {

int g_failures = 0;

void expect(bool ok, const char *what) {
    std::printf("%-62s %s\n", what, ok ? "ok" : "FAIL");
    if (!ok) ++g_failures;
}

bool rect_is(const RECT &r, LONG l, LONG t, LONG rr, LONG b) {
    return r.left == l && r.top == t && r.right == rr && r.bottom == b;
}

}  // namespace

int main() {
    // 16:9 on an ultrawide: bars left and right (the owner's 3440x1440).
    expect(rect_is(fit_picture(3440, 1440, 2560, 1440), 440, 0, 3000, 1440), "2560x1440 on 3440x1440: x 440-3000");
    expect(rect_is(fit_picture(2560, 1440, 1920, 1080), 0, 0, 2560, 1440), "1920x1080 on 2560x1440 fills it");
    expect(rect_is(fit_picture(1920, 1200, 1920, 1080), 0, 60, 1920, 1140), "16:9 on 16:10: bars top and bottom");
    expect(rect_is(fit_picture(1280, 720, 3840, 2160), 0, 0, 1280, 720), "a larger capture is scaled down to fit");
    expect(rect_is(fit_picture(0, 0, 1280, 720), 0, 0, 0, 0), "no client area: an empty rectangle");

    expect(action_for_key('F', false) == Action::Fullscreen, "f: full screen");
    expect(action_for_key(VK_UP, false) == Action::VolumeUp, "Up: volume");
    expect(action_for_key(VK_UP, true) == Action::BoostUp, "Ctrl+Up: boost");
    expect(action_for_key(VK_DOWN, true) == Action::BoostDown, "Ctrl+Down: boost");
    expect(action_for_key('R', true) == Action::AudioRestart, "Ctrl+r: audio restart");
    expect(action_for_key('R', false) == Action::None, "r alone: nothing");
    expect(action_for_key(VK_OEM_4, false) == Action::DelayDown, "[: delay down");
    expect(action_for_key(VK_OEM_6, false) == Action::DelayUp, "]: delay up");
    expect(action_for_key(VK_ESCAPE, false) == Action::Quit, "Esc: quit (the menu closes first)");
    expect(action_for_key(VK_TAB, false) == Action::Menu, "Tab: menu");
    expect(action_for_key(VK_F7, false) == Action::Hud, "F7: HUD");
    expect(action_for_name("Ctrl+UP") == Action::BoostUp, "IPC keypress Ctrl+UP");
    expect(action_for_name("TAB") == Action::Menu, "IPC keypress TAB");
    expect(action_for_name("s") == Action::Screenshot, "IPC keypress s");
    expect(action_for_name("nonsense") == Action::None, "IPC keypress of an unknown key");

    expect(adjust(100, "+25") == 125, "adjust +25");
    expect(adjust(100, "-25") == 75, "adjust -25");
    expect(adjust(100, "40") == 40, "adjust 40");
    expect(adjust(100, "") == 100, "adjust nothing");
    expect(adjust(100, "x") == 100, "adjust garbage");

    Settings s;
    std::wstring error;
    expect(s.engine == Settings::Engine::Classic, "engine.backend defaults to classic");
    expect(apply_override(s, L"engine.backend=native", error) && s.engine == Settings::Engine::Native,
           "engine.backend=native");
    expect(apply_override(s, L"engine.backend=classic", error) && s.engine == Settings::Engine::Classic,
           "engine.backend=classic");
    expect(!apply_override(s, L"engine.backend=vulkan", error), "engine.backend=vulkan is refused");
    expect(std::wstring(engine_name(Settings::Engine::Native)) == L"native", "engine_name(native)");

    std::printf("%s\n", g_failures ? "FAILED" : "all ok");
    return g_failures ? 1 : 0;
}
