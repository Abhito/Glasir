// SPDX-License-Identifier: MIT
// The setup windows: which components to download, and the download itself.
#pragma once
#include <atomic>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "components.h"

namespace glasir {

struct SetupChoice {
    bool first_run = false;      // something Glasir needs is missing
    // The native engine: DLSS 5's runtime is what is downloaded, and the box
    // offers the classic engine's programs (mpv, ReShade, DLSS 5's add-ons).
    bool native = false;
    bool offer_dlss5 = true;     // classic: show the "also DLSS 5" box
    bool dlss5_checked = false;  // classic: ticked to start with
    std::wstring notices_file;   // THIRD-PARTY-NOTICES.md, linked from the text
};

// Asks what to download. nullopt if the user said no.
std::optional<std::vector<Component>> ask_setup(const SetupChoice &choice);

// NVIDIA's licences for its Video Frame Generation and Video Super Resolution,
// which are downloaded (one package) only once the user has accepted them
// here. False: not accepted.
bool ask_vfg_licence();

// A job with a progress window (dialogs; Cancel sets cancel) or without.
// False with error set if it failed or was cancelled ("cancelled").
using ProgressJob = std::function<bool(SetupProgress &, const std::atomic<bool> &, std::wstring &)>;
bool run_with_progress(const wchar_t *title, const ProgressJob &job, bool dialogs, std::wstring &error);

// Downloads and installs with a progress window (dialogs) or only the log.
// False with error set if it failed or was cancelled ("cancelled").
bool run_setup(const std::wstring &engine_dir, const std::vector<Component> &which, Versions versions, bool dialogs,
               std::wstring &error);

}  // namespace glasir
