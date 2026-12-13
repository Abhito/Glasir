// SPDX-License-Identifier: MIT
// The WASAPI stream of audio_engine.h.
//
// Based on native-audio/msc_audio.cpp of the WASAPI audio plugin by z-er
// (Josh S) for MPV-SW-Capture, https://github.com/z-er/MPV-SW-Capture,
// MIT licence, Copyright (c) 2026 TyRaS-SW. Modified for Glasir.
#include "audio_engine.h"

#include <audioclient.h>
#include <audiopolicy.h>
#include <mmdeviceapi.h>
#include <initguid.h>
#include <functiondiscoverykeys_devpkey.h>
#include <ksmedia.h>
#include <avrt.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <format>
#include <stdexcept>

#include "audio_core.h"

namespace glasir::audio {
namespace {

std::string narrow(const wchar_t *w) {
    if (!w) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    std::string s(size_t(n > 0 ? n - 1 : 0), '\0');
    if (n > 1) WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
    return s;
}

std::wstring widen(const std::string &s) {
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    std::wstring w(size_t(n > 0 ? n - 1 : 0), L'\0');
    if (n > 1) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, w.data(), n);
    return w;
}

template <class T>
struct Com {
    T *p = nullptr;
    Com() = default;
    Com(const Com &) = delete;
    Com &operator=(const Com &) = delete;
    ~Com() {
        if (p) p->Release();
    }
    T *operator->() const { return p; }
    T **out() {
        if (p) p->Release();
        p = nullptr;
        return &p;
    }
    void **out_void() { return reinterpret_cast<void **>(out()); }
};

struct Event {
    HANDLE h;
    explicit Event(bool manual = false) : h(CreateEventW(nullptr, manual, FALSE, nullptr)) {
        if (!h) throw std::runtime_error("CreateEvent failed");
    }
    ~Event() { CloseHandle(h); }
};

void check(HRESULT hr, const char *what) {
    if (FAILED(hr)) throw std::runtime_error(std::format("{} (0x{:08X})", what, static_cast<unsigned long>(hr)));
}

struct Format {
    WAVEFORMATEX *p = nullptr;
    bool floating = false;
    ~Format() { CoTaskMemFree(p); }
    void validate() {
        WORD tag = p->wFormatTag;
        if (tag == WAVE_FORMAT_EXTENSIBLE && p->cbSize >= 22) {
            auto ext = reinterpret_cast<WAVEFORMATEXTENSIBLE *>(p);
            if (IsEqualGUID(ext->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT))
                tag = WAVE_FORMAT_IEEE_FLOAT;
            else if (IsEqualGUID(ext->SubFormat, KSDATAFORMAT_SUBTYPE_PCM))
                tag = WAVE_FORMAT_PCM;
        }
        floating = tag == WAVE_FORMAT_IEEE_FLOAT;
        if ((!floating && tag != WAVE_FORMAT_PCM) || (floating && p->wBitsPerSample != 32) ||
            (!floating && p->wBitsPerSample != 16 && p->wBitsPerSample != 24 && p->wBitsPerSample != 32) ||
            !p->nChannels || p->nSamplesPerSec < 8000 || p->nSamplesPerSec > 768000 ||
            p->nBlockAlign != p->nChannels * (p->wBitsPerSample / 8))
            throw std::runtime_error(std::format("unsupported audio format: tag {} bits {} channels {} rate {}",
                                                 p->wFormatTag, p->wBitsPerSample, p->nChannels,
                                                 p->nSamplesPerSec));
    }
};

// Returns the period in frames.
UINT32 initialize(Com<IAudioClient> &client, IMMDevice *endpoint, Format &fmt, HANDLE event, bool minimum_period) {
    check(endpoint->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, client.out_void()), "Activate endpoint");
    check(client->GetMixFormat(&fmt.p), "GetMixFormat");
    fmt.validate();
    UINT32 period = 0;
    HRESULT hr = E_FAIL;
    if (minimum_period) {
        // The shortest period the engine allows (often ~3 ms instead of 10).
        Com<IAudioClient3> modern;
        hr = client->QueryInterface(__uuidof(IAudioClient3), modern.out_void());
        if (SUCCEEDED(hr)) {
            UINT32 def = 0, fundamental = 0, minimum = 0, maximum = 0;
            hr = modern->GetSharedModeEnginePeriod(fmt.p, &def, &fundamental, &minimum, &maximum);
            if (SUCCEEDED(hr)) {
                period = minimum;
                hr = modern->InitializeSharedAudioStream(AUDCLNT_STREAMFLAGS_EVENTCALLBACK, period, fmt.p, nullptr);
            }
        }
        if (FAILED(hr))  // a fresh client: a half-initialized one cannot be retried
            check(endpoint->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, client.out_void()),
                  "Reactivate endpoint");
    }
    if (FAILED(hr)) {
        check(client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, 0, 0, fmt.p, nullptr),
              "Initialize shared audio");
        REFERENCE_TIME def = 0;
        check(client->GetDevicePeriod(&def, nullptr), "GetDevicePeriod");
        period = UINT32(def * fmt.p->nSamplesPerSec / 10000000);
    }
    check(client->SetEventHandle(event), "SetEventHandle");
    return period;
}

}  // namespace

Engine::Engine(std::function<void(const std::string &)> log)
    : log_(std::move(log)), stop_(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {}

Engine::~Engine() {
    halt();
    if (stop_) CloseHandle(stop_);
}

void Engine::log(const std::string &text) {
    if (log_) log_(text);
}

void Engine::start(const std::string &device, bool minimum_period) {
    halt();
    ResetEvent(stop_);
    underruns = 0;
    dropped = 0;
    set_status("starting");
    thread_ = std::thread([this, device, minimum_period] {
        const HRESULT init = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (FAILED(init)) {
            set_status("error: COM could not start");
            return;
        }
        DWORD task = 0;
        HANDLE priority = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task);
        try {
            run(device, minimum_period);
        } catch (const std::exception &e) {
            set_status(std::string("error: ") + e.what());
        }
        if (priority) AvRevertMmThreadCharacteristics(priority);
        CoUninitialize();
    });
}

void Engine::halt() {
    if (stop_) SetEvent(stop_);
    if (thread_.joinable()) thread_.join();
}

std::string Engine::status() {
    std::lock_guard<std::mutex> lock(mutex_);
    return status_;
}

void Engine::set_status(std::string s) {
    log(s);
    std::lock_guard<std::mutex> lock(mutex_);
    status_ = std::move(s);
}

void Engine::run(const std::string &name, bool minimum_period) {
    Com<IMMDeviceEnumerator> enumerator;
    check(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                           enumerator.out_void()),
          "Create device enumerator");
    Com<IMMDeviceCollection> devices;
    check(enumerator->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, devices.out()), "List capture devices");
    UINT count = 0;
    check(devices->GetCount(&count), "Count capture devices");
    Com<IMMDevice> input, output;
    const std::wstring requested = widen(name);
    std::string input_name;
    for (UINT i = 0; i < count && !input.p; ++i) {
        Com<IMMDevice> candidate;
        check(devices->Item(i, candidate.out()), "Read capture device");
        Com<IPropertyStore> properties;
        std::wstring friendly;
        if (SUCCEEDED(candidate->OpenPropertyStore(STGM_READ, properties.out()))) {
            PROPVARIANT value;
            PropVariantInit(&value);
            if (SUCCEEDED(properties->GetValue(PKEY_Device_FriendlyName, &value)) && value.vt == VT_LPWSTR)
                friendly = value.pwszVal;
            PropVariantClear(&value);
        }
        LPWSTR id = nullptr;
        bool match = !friendly.empty() && friendly == requested;
        if (SUCCEEDED(candidate->GetId(&id))) {
            match = match || requested == id;
            CoTaskMemFree(id);
        }
        if (match) {
            input.p = candidate.p;
            input.p->AddRef();
            input_name = narrow(friendly.c_str());
        }
    }
    if (!input.p) throw std::runtime_error("the card's audio device is not connected (" + name + ")");
    check(enumerator->GetDefaultAudioEndpoint(eRender, eMultimedia, output.out()), "Get default output");

    Event capture_event, render_event;
    Com<IAudioClient> capture_client, render_client;
    Format in, out;
    const UINT32 capture_period = initialize(capture_client, input.p, in, capture_event.h, minimum_period);
    const UINT32 render_period = initialize(render_client, output.p, out, render_event.h, minimum_period);
    Com<IAudioCaptureClient> capture;
    Com<IAudioRenderClient> render;
    check(capture_client->GetService(__uuidof(IAudioCaptureClient), capture.out_void()), "Get capture service");
    check(render_client->GetService(__uuidof(IAudioRenderClient), render.out_void()), "Get render service");
    Com<IAudioSessionControl> session;
    if (SUCCEEDED(render_client->GetService(__uuidof(IAudioSessionControl), session.out_void())))
        session->SetDisplayName(L"Glasir", nullptr);

    UINT32 buffer_frames = 0;
    check(render_client->GetBufferSize(&buffer_frames), "Get output buffer size");
    const double input_rate = in.p->nSamplesPerSec, output_rate = out.p->nSamplesPerSec;
    const double nominal_step = input_rate / output_rate;
    // About one output period queued, not the endpoint's whole buffer.
    const UINT32 output_target = std::min(buffer_frames, render_period + UINT32(output_rate * .002));
    const size_t base = size_t(std::max(input_rate * .012, capture_period + render_period * nominal_step));
    Ring ring(size_t(input_rate * (0.2 + kMaxDelayMs / 1000.0)));
    log(std::format("audio: \"{}\" {} Hz {} ch -> default output {} Hz {} ch; periods {:.2f} / {:.2f} ms "
                    "({}), queue {:.2f} ms + delay",
                    input_name, in.p->nSamplesPerSec, in.p->nChannels, out.p->nSamplesPerSec, out.p->nChannels,
                    capture_period * 1000 / input_rate, render_period * 1000 / output_rate,
                    minimum_period ? "minimum" : "default", base * 1000 / input_rate));

    BYTE *initial = nullptr;
    check(render->GetBuffer(output_target, &initial), "Prime output buffer");
    check(render->ReleaseBuffer(output_target, AUDCLNT_BUFFERFLAGS_SILENT), "Release primed buffer");
    check(capture_client->Start(), "Start capture");
    struct StopClient {
        IAudioClient *p;
        ~StopClient() { p->Stop(); }
    } stop_capture{capture_client.p};
    check(render_client->Start(), "Start output");
    StopClient stop_render{render_client.p};
    set_status("running");

    bool primed = false;
    double current_gain = 0;
    AutoDelaySlew slew;
    slew.reset(double(auto_delay_ms.load()));
    int last_manual_delay = delay_ms.load();
    HANDLE events[] = {stop_, capture_event.h, render_event.h};
    ULONGLONG last_capture = GetTickCount64();
    ULONGLONG last_slew = last_capture;
    for (;;) {
        const DWORD wait = WaitForMultipleObjects(3, events, FALSE, 1000);
        if (wait == WAIT_OBJECT_0) break;
        if (wait == WAIT_FAILED) throw std::runtime_error("audio event wait failed");
        UINT32 packet = 0;
        check(capture->GetNextPacketSize(&packet), "Get capture packet size");
        while (packet) {
            BYTE *data = nullptr;
            UINT32 frames = 0;
            DWORD flags = 0;
            check(capture->GetBuffer(&data, &frames, &flags, nullptr, nullptr), "Read capture packet");
            const unsigned bytes = in.p->wBitsPerSample / 8;
            for (UINT32 f = 0; f < frames; ++f) {
                Stereo sample;
                if (!(flags & AUDCLNT_BUFFERFLAGS_SILENT)) {
                    const BYTE *frame = data + f * in.p->nBlockAlign;
                    sample.left = decode(frame, in.p->wBitsPerSample, in.floating);
                    sample.right =
                        in.p->nChannels > 1 ? decode(frame + bytes, in.p->wBitsPerSample, in.floating) : sample.left;
                }
                ring.push(sample);
            }
            check(capture->ReleaseBuffer(frames), "Release capture packet");
            last_capture = GetTickCount64();
            check(capture->GetNextPacketSize(&packet), "Get capture packet size");
        }
        if (GetTickCount64() - last_capture > 5000) throw std::runtime_error("the card stopped sending sound");

        // The queue holds what the devices need plus the delay. Raising
        // the manual delay waits (silence) until the queue has filled to
        // it; lowering it, or a stall, drops the oldest sound. The
        // automatic frame-generation offset slews gently so toggling frame
        // generation never un-primes or trims the ring.
        const ULONGLONG now_tick = GetTickCount64();
        const double slew_dt = double(now_tick - last_slew) / 1000.0;
        last_slew = now_tick;
        const int manual_delay = delay_ms.load();
        const bool manual_changed = manual_delay != last_manual_delay;
        last_manual_delay = manual_delay;
        const auto step_out = slew.update(slew_dt, manual_delay, manual_changed, double(auto_delay_ms.load()),
                                          double(kMaxDelayMs), double(input_rate), base, ring.size(), ring.capacity());
        const size_t target = std::min(
            base + size_t(std::lround(double(input_rate) * step_out.effective_delay_ms / 1000.0)), ring.capacity() - 1);
        const size_t trim_margin = size_t(input_rate * (step_out.slewing ? .080 : .030));
        if (ring.size() > target + trim_margin) ring.trim(target);
        if (!step_out.slewing && primed && ring.size() + size_t(input_rate * .020) < target) primed = false;
        if (!primed && ring.size() >= target) primed = true;

        UINT32 padding = 0;
        check(render_client->GetCurrentPadding(&padding), "Get output padding");
        const UINT32 frames = padding < output_target ? output_target - padding : 0;
        if (frames) {
            BYTE *data = nullptr;
            check(render->GetBuffer(frames, &data), "Get output buffer");
            memset(data, 0, frames * out.p->nBlockAlign);
            const double step = nominal_step * (1 + step_out.rate_correction);
            const double requested_gain = gain.load();
            const double gain_step = (requested_gain - current_gain) / std::max(1.0, output_rate * .005);
            for (UINT32 f = 0; f < frames; ++f) {
                Stereo sample;
                if (primed && !ring.read(step, sample)) {
                    primed = false;
                    ++underruns;
                }
                if (std::abs(requested_gain - current_gain) <= std::abs(gain_step))
                    current_gain = requested_gain;
                else
                    current_gain += gain_step;
                BYTE *frame = data + f * out.p->nBlockAlign;
                if (out.p->nChannels == 1) {
                    encode(frame, float((sample.left + sample.right) * .5 * current_gain), out.p->wBitsPerSample,
                           out.floating);
                } else {
                    encode(frame, float(sample.left * current_gain), out.p->wBitsPerSample, out.floating);
                    encode(frame + out.p->wBitsPerSample / 8, float(sample.right * current_gain),
                           out.p->wBitsPerSample, out.floating);
                }
            }
            check(render->ReleaseBuffer(frames, 0), "Release output buffer");
        }
        queue_ms = ring.size() * 1000 / input_rate;
        dropped = ring.dropped;
    }
    set_status("stopped");
}

}  // namespace glasir::audio
