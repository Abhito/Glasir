// SPDX-License-Identifier: MIT
#include "setup_ui.h"

#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>

#include <atomic>
#include <format>
#include <thread>

#include "log.h"

namespace glasir {
namespace {

constexpr int kDownload = 100;

HRESULT CALLBACK links(HWND, UINT note, WPARAM, LPARAM lparam, LONG_PTR) {
    if (note == TDN_HYPERLINK_CLICKED)
        ShellExecuteW(nullptr, L"open", reinterpret_cast<const wchar_t *>(lparam), nullptr, nullptr, SW_SHOWNORMAL);
    return S_OK;
}

std::wstring megabytes(uint64_t bytes) { return std::format(L"{:.0f} MB", bytes / 1048576.0); }

struct Run {
    ProgressJob job;
    SetupProgress progress;
    std::atomic<bool> cancel{false};
    std::atomic<bool> done{false};
    bool ok = false;
    std::wstring error;
    std::thread worker;
    std::wstring shown_step;
    bool marquee = false;
};

void work(Run &run) {
    run.ok = run.job(run.progress, run.cancel, run.error);
    run.done = true;
}

HRESULT CALLBACK progress_events(HWND hwnd, UINT note, WPARAM wparam, LPARAM, LONG_PTR data) {
    Run &run = *reinterpret_cast<Run *>(data);
    switch (note) {
    case TDN_CREATED:
        SendMessageW(hwnd, TDM_SET_PROGRESS_BAR_RANGE, 0, MAKELPARAM(0, 1000));
        run.worker = std::thread(work, std::ref(run));
        break;
    case TDN_TIMER: {
        if (run.done) {
            SendMessageW(hwnd, TDM_CLICK_BUTTON, IDCANCEL, 0);
            break;
        }
        if (run.cancel) break;
        const SetupProgress::State s = run.progress.get();
        if (s.step != run.shown_step) {
            run.shown_step = s.step;
            SendMessageW(hwnd, TDM_SET_ELEMENT_TEXT, TDE_MAIN_INSTRUCTION, reinterpret_cast<LPARAM>(s.step.c_str()));
        }
        std::wstring text = s.count > 1 ? std::format(L"Part {} of {}", s.index, s.count) : L"";
        if (s.done) text += (text.empty() ? L"" : L": ") + megabytes(s.done) + (s.total ? L" of " + megabytes(s.total) : L"");
        SendMessageW(hwnd, TDM_UPDATE_ELEMENT_TEXT, TDE_CONTENT, reinterpret_cast<LPARAM>(text.c_str()));
        const bool marquee = s.total == 0;
        if (marquee != run.marquee) {
            run.marquee = marquee;
            SendMessageW(hwnd, TDM_SET_MARQUEE_PROGRESS_BAR, marquee, 0);
            SendMessageW(hwnd, TDM_SET_PROGRESS_BAR_MARQUEE, marquee, 30);
        }
        if (!marquee)
            SendMessageW(hwnd, TDM_SET_PROGRESS_BAR_POS, WPARAM(std::min<uint64_t>(1000, s.done * 1000 / s.total)), 0);
        break;
    }
    case TDN_BUTTON_CLICKED:
        if (wparam == IDCANCEL && !run.done) {
            // Ends at the next piece of the download; the window closes then.
            run.cancel = true;
            SendMessageW(hwnd, TDM_SET_ELEMENT_TEXT, TDE_MAIN_INSTRUCTION, reinterpret_cast<LPARAM>(L"Cancelling"));
            SendMessageW(hwnd, TDM_ENABLE_BUTTON, IDCANCEL, FALSE);
            return S_FALSE;
        }
        break;
    }
    return S_OK;
}

}  // namespace

namespace {

// The native engine shows the picture itself: DLSS 5's runtime is all it downloads.
std::optional<std::vector<Component>> ask_native_setup(const SetupChoice &choice, const std::wstring &notices) {
    const std::wstring content =
        L"Glasir shows the picture with its own engine. For DLSS 5 on an NVIDIA RTX 30, 40 or 50 series GPU it "
        L"downloads NVIDIA's DLSS neural rendering (from RHI's mirror, github.com/RankFTW/rhi-repo) and NVIDIA DLSS "
        L"(github.com/NVIDIA/DLSS), about 250 MB, in the versions this Glasir was tested with. Each keeps its own "
        L"licence (" + notices + L").";
    const wchar_t *footer =
        L"The classic engine (Engine on the System page) plays through mpv with ReShade's add-ons: ArtCNN and "
        L"Anime4K scaling, and capture cards offered through DirectShow only.";
    const TASKDIALOG_BUTTON buttons[] = {{kDownload, L"Download"}};
    TASKDIALOGCONFIG c{};
    c.cbSize = sizeof(c);
    c.dwFlags = TDF_ENABLE_HYPERLINKS | TDF_ALLOW_DIALOG_CANCELLATION | TDF_SIZE_TO_CONTENT;
    c.pszWindowTitle = L"Glasir setup";
    c.pszMainIcon = TD_INFORMATION_ICON;
    c.pszMainInstruction = choice.first_run ? L"Download DLSS 5?" : L"Download Glasir's components";
    c.pszContent = content.c_str();
    c.pButtons = buttons;
    c.cButtons = 1;
    c.nDefaultButton = kDownload;
    c.dwCommonButtons = TDCBF_CANCEL_BUTTON;
    c.pszVerificationText = L"Also download the classic engine: mpv, ReShade and DLSS 5's add-ons (about 45 MB more)";
    c.pszFooter = footer;
    c.pfCallback = links;
    int button = 0;
    BOOL classic = FALSE;
    if (FAILED(TaskDialogIndirect(&c, &button, nullptr, &classic)) || button != kDownload) return std::nullopt;
    // DLSS 5 (the classic engine's) brings the runtime with it.
    if (classic) return std::vector<Component>{Component::Mpv, Component::ReShade, Component::Dlss5};
    return std::vector<Component>{Component::Dlss5Runtime};
}

}  // namespace

std::optional<std::vector<Component>> ask_setup(const SetupChoice &choice) {
    const std::wstring notices = L"<a href=\"" + choice.notices_file + L"\">THIRD-PARTY-NOTICES.md</a>";
    if (choice.native) return ask_native_setup(choice, notices);
    const std::wstring content =
        L"Glasir runs on programs made by others. They are downloaded from where their authors publish them, in "
        L"the versions this Glasir was tested with, and each keeps its own licence (" + notices + L"):\n\n"
        L"\x2022 mpv, the video player: github.com/zhongfly/mpv-winbuild (about 35 MB)\n"
        L"\x2022 ReShade with add-on support, for frame generation: reshade.me (about 5 MB)";
    const std::wstring footer =
        L"DLSS 5 is DLSS5-Feeder, RenoDX-DLSS5 and NVIDIA's DLSS neural rendering (from RHI's mirror, "
        L"github.com/RankFTW/rhi-repo) and NVIDIA DLSS (github.com/NVIDIA/DLSS).";
    const TASKDIALOG_BUTTON buttons[] = {{kDownload, L"Download"}};

    TASKDIALOGCONFIG c{};
    c.cbSize = sizeof(c);
    c.dwFlags = TDF_ENABLE_HYPERLINKS | TDF_ALLOW_DIALOG_CANCELLATION | TDF_SIZE_TO_CONTENT |
                (choice.dlss5_checked ? TDF_VERIFICATION_FLAG_CHECKED : 0);
    c.pszWindowTitle = L"Glasir setup";
    c.pszMainIcon = TD_INFORMATION_ICON;
    c.pszMainInstruction = choice.first_run ? L"Glasir needs to download a few programs" : L"Download Glasir's components";
    c.pszContent = content.c_str();
    c.pButtons = buttons;
    c.cButtons = 1;
    c.nDefaultButton = kDownload;
    c.dwCommonButtons = TDCBF_CANCEL_BUTTON;
    if (choice.offer_dlss5) {
        c.pszVerificationText = L"Also download DLSS 5 (NVIDIA RTX 30, 40 or 50 series, about 250 MB)";
        c.pszFooter = footer.c_str();
    }
    c.pfCallback = links;

    int button = 0;
    BOOL dlss5 = FALSE;
    if (FAILED(TaskDialogIndirect(&c, &button, nullptr, &dlss5)) || button != kDownload) return std::nullopt;
    std::vector<Component> which = {Component::Mpv, Component::ReShade};
    if (choice.offer_dlss5 && dlss5) which.push_back(Component::Dlss5);
    return which;
}

bool ask_vfg_licence() {
    const std::wstring content =
        L"NVIDIA Video Frame Generation and NVIDIA's Video Super Resolution are NVIDIA's software, not a part of "
        L"Glasir. They come in one package, downloaded from NVIDIA (pypi.nvidia.com, about 440 MB), and stay under "
        L"NVIDIA's licences:\n\n"
        L"\x2022 <a href=\"https://www.nvidia.com/en-us/agreements/enterprise-software/nvidia-software-license-agreement/\">"
        L"NVIDIA Software License Agreement</a>\n"
        L"\x2022 <a href=\"https://www.nvidia.com/en-us/agreements/enterprise-software/product-specific-terms-for-ai-products/\">"
        L"Product-Specific Terms for NVIDIA AI Products</a>\n"
        L"\x2022 <a href=\"https://www.nvidia.com/en-us/agreements/enterprise-software/nvidia-open-model-license/\">"
        L"NVIDIA Open Model License</a>\n\n"
        L"Frame generation needs an NVIDIA RTX 40 or 50 series GPU, super resolution an RTX 20 series or later. By "
        L"downloading them you accept these licences.";
    const wchar_t *footer = L"One of their terms: results of testing NVIDIA's software (its speed, its quality, "
                            L"comparisons) may not be published without NVIDIA's permission.";
    const TASKDIALOG_BUTTON buttons[] = {{kDownload, L"Accept and download"}};
    TASKDIALOGCONFIG c{};
    c.cbSize = sizeof(c);
    c.dwFlags = TDF_ENABLE_HYPERLINKS | TDF_ALLOW_DIALOG_CANCELLATION | TDF_SIZE_TO_CONTENT;
    c.pszWindowTitle = L"Glasir setup";
    c.pszMainIcon = TD_INFORMATION_ICON;
    c.pszMainInstruction = L"Download NVIDIA's frame generation and super resolution";
    c.pszContent = content.c_str();
    c.pszFooter = footer;
    c.pButtons = buttons;
    c.cButtons = 1;
    c.nDefaultButton = IDCANCEL;
    c.dwCommonButtons = TDCBF_CANCEL_BUTTON;
    c.pfCallback = links;
    int button = 0;
    return SUCCEEDED(TaskDialogIndirect(&c, &button, nullptr, nullptr)) && button == kDownload;
}

bool run_with_progress(const wchar_t *title, const ProgressJob &job, bool dialogs, std::wstring &error) {
    Run run;
    run.job = job;
    if (!dialogs) {
        work(run);
    } else {
        TASKDIALOGCONFIG c{};
        c.cbSize = sizeof(c);
        c.dwFlags = TDF_SHOW_PROGRESS_BAR | TDF_CALLBACK_TIMER | TDF_SIZE_TO_CONTENT;
        c.pszWindowTitle = title;
        c.pszMainInstruction = L"Starting";
        // Room for "Part 3 of 3: 120 MB of 250 MB" without the window resizing.
        c.pszContent = L"                                                                        ";
        c.dwCommonButtons = TDCBF_CANCEL_BUTTON;
        c.pfCallback = progress_events;
        c.lpCallbackData = reinterpret_cast<LONG_PTR>(&run);
        c.cxWidth = 260;
        const HRESULT hr = TaskDialogIndirect(&c, nullptr, nullptr, nullptr);
        if (run.worker.joinable()) {
            run.worker.join();
        } else if (FAILED(hr)) {
            log(L"no progress window ({})", hresult_text(hr));
            work(run);
        }
    }
    error = run.error;
    return run.ok;
}

bool run_setup(const std::wstring &engine_dir, const std::vector<Component> &which, Versions versions, bool dialogs,
               std::wstring &error) {
    std::wstring names;
    for (Component c : which) names += (names.empty() ? L"" : L", ") + std::wstring(component_name(c));
    log(L"setup: downloading {}", names);
    const bool ok = run_with_progress(
        L"Glasir setup",
        [&](SetupProgress &progress, const std::atomic<bool> &cancel, std::wstring &e) {
            return install_components(engine_dir, which, versions, progress, cancel, e);
        },
        dialogs, error);
    if (ok)
        log(L"setup: done");
    else
        log(L"setup: stopped: {}", error);
    return ok;
}

}  // namespace glasir
