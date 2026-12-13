// SPDX-License-Identifier: MIT
// Spike B: a Direct3D 12 presenter of Glasir's own ("P").
//
//   spike_presenter.exe [--format p010|nv12] [--seconds N] [--fps F]
//                       [--load-ms X] [--vsync] [--sdr] [--adapter NAME]
//   spike_presenter.exe --bench-queues [--load-ms X] [--load-chunks N]
//                       [--runs N] [--adapter NAME]
//
// Present mode: a borderless window over the whole primary monitor, a
// flip-model swap chain (FLIP_DISCARD, frame latency waitable object with
// SetMaximumFrameLatency(1), ALLOW_TEARING, R10G10B10A2 in HDR10 /
// BT.2020 PQ when Windows HDR is on). A 2560x1440 YUV source (P010 PQ or
// NV12 BT.709), uploaded from system memory each frame at --fps, is
// converted in HLSL and drawn into the centred 16:9 rectangle; the rest is
// black. Each second it prints what NVIDIA's driver says of the device
// (NvAPI_D3D_GetSleepStatus: G-SYNC, independent flip) and whether the
// window is in front. tools/presentmon_run.py runs it under PresentMon.
// Esc, a click or the time ends it.
//
// --bench-queues: no window. The presenter's frame (upload + convert into a
// 3440x1440 target) every 8.33 ms while a stand-in for DLSS 5 (--load-ms of
// compute in --load-chunks dispatches) runs elsewhere: on another queue of
// the same device (compute, or a second direct queue, at normal or high
// priority for the presenter's), or on a second device on the same GPU. It
// measures the presenter frame's submit-to-done time and what the load got
// done meanwhile (the method of src/framegen/eval/gpu_bench.cpp, section 4).
#include "spike_gpu.h"
#include "spike_present12.h"

#include "nv_low_latency.h"

#include <atomic>
#include <thread>

using namespace spike;

namespace {

struct Options {
    Yuv format = Yuv::P010;
    double seconds = 12, fps = 60, load_ms = 0;
    UINT load_chunks = 16;
    int runs = 240;
    bool vsync = false, sdr = false;
    std::wstring adapter = L"5070";
};

// ---------------------------------------------------------------------------------------------
int present(const Options &o) {
    std::wstring gpu;
    ComPtr<IDXGIAdapter1> adapter = find_adapter(o.adapter, &gpu);
    Dx12 dx;
    dx.open(adapter.Get());
    MonitorWindow win;
    win.create(adapter.Get(), L"Glasir spike presenter");
    Presenter12 pr;
    pr.create(dx, win, !o.sdr);

    YuvSource src;
    src.create(dx, o.format, 2560, 1440, 8);
    Converter conv;
    conv.create(dx.device.Get(), pr.format);
    Load load;
    if (o.load_ms > 0) {
        load.create(dx);
        load.calibrate(dx, o.load_ms / o.load_chunks, o.load_chunks);
    }
    dx.submit_wait_reset();
    dx.list->Close();  // the per-buffer allocators record from here

    glasir::NvLowLatency nv;
    const bool nv_ok = nv.load();
    const RECT &rect = win.picture;
    printf("GPU %s, monitor %ux%u, Windows HDR %s, swap chain %s, tearing %s, picture %ldx%ld at (%ld,%ld), source %s at %.0f fps%s%s\n",
           narrow(gpu).c_str(), win.w, win.h, win.windows_hdr ? "on" : "off", pr.hdr ? "HDR10 (G2084/P2020)" : "SDR (G22/P709)",
           pr.tearing ? "allowed" : "NOT supported", rect.right - rect.left, rect.bottom - rect.top, rect.left, rect.top,
           o.format == Yuv::P010 ? "P010" : "NV12", o.fps, o.vsync ? ", vsync" : ", sync interval 0",
           o.load_ms > 0 ? ", with a simulated DLSS 5 load" : "");
    printf("pid %lu, window in front at start: %s\n", GetCurrentProcessId(), win.front ? "yes" : "NO");
    fflush(stdout);

    Times present_gap, present_call;
    int frames = 0, vrr_yes = 0, vrr_no = 0, iflip_yes = 0, front_yes = 0, front_no = 0;
    const double start = now_ms();
    double next = start, last_present = 0, last_report = start;
    while (!g_quit && now_ms() - start < o.seconds * 1000) {
        pump_messages();
        pr.begin(dx);
        wait_until(next);  // the source's next frame "arrives"
        next += 1000.0 / o.fps;
        if (next < now_ms()) next = now_ms();
        src.record_upload(dx.list.Get(), UINT(frames), frames == 0);
        if (o.load_ms > 0) load.record(dx.list.Get(), o.load_chunks, UINT(frames));
        pr.to_target(dx);
        conv.record(dx.list.Get(), src, pr.rtv[pr.index], win.full, rect, pr.hdr);
        const double t = now_ms();
        const HRESULT hr = pr.end(dx, o.vsync);
        present_call.add(now_ms() - t);
        if (FAILED(hr)) {
            printf("Present failed 0x%08lX\n", static_cast<unsigned long>(hr));
            break;
        }
        if (last_present > 0) present_gap.add(t - last_present);
        last_present = t;
        ++frames;

        if (now_ms() - last_report >= 1000) {
            last_report = now_ms();
            glasir::NvLowLatency::Status s;
            const bool known = nv_ok && nv.status(dx.device.Get(), s);
            const bool in_front = win.in_front();
            (in_front ? front_yes : front_no)++;
            if (known) {
                (s.vrr ? vrr_yes : vrr_no)++;
                iflip_yes += s.direct_flip ? 1 : 0;
            }
            printf("  t=%4.1fs frames %4d  in front %s  driver: %s\n", (now_ms() - start) / 1000, frames, in_front ? "yes" : "NO",
                   known ? (std::string("G-SYNC ") + (s.vrr ? "on" : "off") + ", independent flip " + (s.direct_flip ? "yes" : "no")).c_str()
                         : "(no NVAPI status for this device)");
            fflush(stdout);
        }
    }
    dx.flush();
    const double secs = (now_ms() - start) / 1000;
    printf("frames %d in %.1f s (%.1f fps)\n", frames, secs, frames / secs);
    present_gap.print("CPU: present to present");
    present_call.print("CPU: time in Present()");
    printf("seconds in front %d / %d; driver said G-SYNC on %d / %d, independent flip %d\n", front_yes, front_yes + front_no,
           vrr_yes, vrr_yes + vrr_no, iflip_yes);
    if (g_quit) printf("stopped early: %s\n", g_quit_reason);
    DestroyWindow(win.hwnd);
    return 0;
}

// ---------------------------------------------------------------------------------------------
// --bench-queues

struct BenchResult {
    Times latency, gpu;
    double load_frame_ms = 0;
};

// The presenter's frame on `p` every `period_ms` while `load_ctx` (if any) runs the load without a break
// (or paced: `load_period_ms` > 0 gives it that period).
BenchResult bench(Dx12 &p, YuvSource &src, Converter &conv, ID3D12Resource *target, D3D12_CPU_DESCRIPTOR_HANDLE rtv,
                  Dx12 *load_ctx, Load *load, UINT chunks, int runs, double period_ms, double load_period_ms) {
    BenchResult r;
    std::atomic<bool> stop{false};
    std::atomic<long> batches{0};
    std::thread worker;
    if (load_ctx) {
        worker = std::thread([&] {
            double next = now_ms();
            while (!stop) {
                load->record(load_ctx->list.Get(), chunks);
                load_ctx->submit_wait_reset();
                ++batches;
                if (load_period_ms > 0) {
                    next += load_period_ms;
                    if (next > now_ms()) wait_until(next);
                    else next = now_ms();
                }
            }
        });
        Sleep(200);
    }
    const RECT full{0, 0, 3440, 1440}, rect{440, 0, 3000, 1440};
    const long before = batches;
    const double began = now_ms();
    double next = now_ms();
    for (int i = 0; i < runs; ++i) {
        wait_until(next);
        next += period_ms;
        p.stamp(0);
        src.record_upload(p.list.Get(), UINT(i), false);
        p.barrier(target, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
        conv.record(p.list.Get(), src, rtv, full, rect, true);
        p.barrier(target, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
        p.stamp(1);
        p.resolve(2);
        const double t = now_ms();
        p.submit_wait_reset();
        r.latency.add(now_ms() - t);
        r.gpu.add(p.between(0, 1));
    }
    const double elapsed = now_ms() - began;
    stop = true;
    if (worker.joinable()) worker.join();
    if (load_ctx) r.load_frame_ms = elapsed / double(std::max(1L, batches - before));
    return r;
}

int bench_queues(const Options &o) {
    std::wstring gpu;
    ComPtr<IDXGIAdapter1> adapter = find_adapter(o.adapter, &gpu);
    printf("GPU %s; presenter frame: P010 2560x1440 upload + convert into 3440x1440 every 8.33 ms, %d frames;\n"
           "load: %.1f ms of compute in %u dispatches (stand-in for DLSS 5)\n\n",
           narrow(gpu).c_str(), o.runs, o.load_ms, o.load_chunks);

    // Device 1: the presenter, normal and high priority queues.
    auto make_presenter = [&](Dx12 &p, YuvSource &src, Converter &conv, ComPtr<ID3D12Resource> &target,
                              ComPtr<ID3D12DescriptorHeap> &heap, D3D12_CPU_DESCRIPTOR_HANDLE &rtv) {
        src.create(p, Yuv::P010, 2560, 1440, 8);
        src.record_upload(p.list.Get(), 0, true);
        conv.create(p.device.Get(), DXGI_FORMAT_R10G10B10A2_UNORM);
        target = p.texture(3440, 1440, DXGI_FORMAT_R10G10B10A2_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                           D3D12_RESOURCE_STATE_PRESENT);
        D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        SPIKE_CHECK(p.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap)));
        rtv = heap->GetCPUDescriptorHandleForHeapStart();
        p.device->CreateRenderTargetView(target.Get(), nullptr, rtv);
        p.submit_wait_reset();
        for (int i = 0; i < 10; ++i) {  // warm up
            src.record_upload(p.list.Get(), UINT(i), false);
            p.barrier(target.Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
            conv.record(p.list.Get(), src, rtv, RECT{0, 0, 3440, 1440}, RECT{440, 0, 3000, 1440}, true);
            p.barrier(target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
            p.submit_wait_reset();
        }
    };
    Dx12 p;
    p.open(adapter.Get());
    YuvSource src;
    Converter conv;
    ComPtr<ID3D12Resource> target;
    ComPtr<ID3D12DescriptorHeap> rtv_heap;
    D3D12_CPU_DESCRIPTOR_HANDLE rtv{};
    make_presenter(p, src, conv, target, rtv_heap, rtv);

    // A high-priority direct queue on the same device for the presenter (shares p's resources).
    Dx12 p_high;
    {
        p_high.device = p.device;
        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        qd.Priority = D3D12_COMMAND_QUEUE_PRIORITY_HIGH;
        SPIKE_CHECK(p.device->CreateCommandQueue(&qd, IID_PPV_ARGS(&p_high.queue)));
        SPIKE_CHECK(p.device->CreateCommandAllocator(qd.Type, IID_PPV_ARGS(&p_high.alloc)));
        SPIKE_CHECK(p.device->CreateCommandList(0, qd.Type, p_high.alloc.Get(), nullptr, IID_PPV_ARGS(&p_high.list)));
        SPIKE_CHECK(p.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&p_high.fence)));
        p_high.event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        D3D12_QUERY_HEAP_DESC qh{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, Dx12::kTimestamps, 0};
        SPIKE_CHECK(p.device->CreateQueryHeap(&qh, IID_PPV_ARGS(&p_high.timestamps)));
        p_high.timestamp_readback = p.buffer(Dx12::kTimestamps * 8, D3D12_HEAP_TYPE_READBACK);
        p_high.queue->GetTimestampFrequency(&p_high.ts_freq);
    }

    // Load contexts: same device compute queue, same device second direct queue, a second device.
    Dx12 same_compute, same_direct, other;
    same_compute.open(adapter.Get(), D3D12_COMMAND_LIST_TYPE_COMPUTE, p.device.Get());
    same_direct.open(adapter.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT, p.device.Get());
    other.open(adapter.Get());
    Load load_same, load_other;
    load_same.create(same_direct);
    load_same.calibrate(same_direct, o.load_ms / o.load_chunks, o.load_chunks);
    load_other.create(other);
    load_other.iterations = load_same.iterations;

    // The load alone, for reference.
    Times alone;
    for (int i = 0; i < 20; ++i) {
        const double t = now_ms();
        load_same.record(same_direct.list.Get(), o.load_chunks);
        same_direct.submit_wait_reset();
        alone.add(now_ms() - t);
    }

    const double period = 1000.0 / 120;
    auto row = [&](const char *what, const BenchResult &r) {
        printf("  %-58s %6.3f %6.3f %6.3f   %6.3f", what, r.latency.median(), r.latency.at(0.9), r.latency.at(0.99),
               r.gpu.median());
        if (r.load_frame_ms > 0) printf("   %6.2f", r.load_frame_ms);
        printf("\n");
    };
    printf("load alone (one batch of %u dispatches, submit to done): median %.2f ms\n\n", o.load_chunks, alone.median());
    printf("  %-58s %6s %6s %6s   %6s   %6s\n", "presenter frame (ms): submit-to-done median, p90, p99", "med", "p90", "p99",
           "GPU", "load/batch");
    row("no load", bench(p, src, conv, target.Get(), rtv, nullptr, nullptr, 0, o.runs, period, 0));
    for (int paced = 0; paced < 2; ++paced) {
        const double lp = paced ? 1000.0 / 60 : 0;
        printf(paced ? "load paced at 60 Hz (one batch per 16.7 ms, as DLSS 5 at 60 fps):\n"
                     : "load back to back, no break (worst case):\n");
        row("one device, load on a COMPUTE queue", bench(p, src, conv, target.Get(), rtv, &same_compute, &load_same,
                                                          o.load_chunks, o.runs, period, lp));
        row("one device, load on a 2nd DIRECT queue", bench(p, src, conv, target.Get(), rtv, &same_direct, &load_same,
                                                             o.load_chunks, o.runs, period, lp));
        row("one device, 2nd DIRECT load, presenter queue HIGH priority", bench(p_high, src, conv, target.Get(), rtv,
                                                                              &same_direct, &load_same, o.load_chunks,
                                                                              o.runs, period, lp));
        row("one device, COMPUTE load, presenter queue HIGH priority", bench(p_high, src, conv, target.Get(), rtv,
                                                                           &same_compute, &load_same, o.load_chunks,
                                                                           o.runs, period, lp));
        row("two devices on the GPU, load on the second", bench(p, src, conv, target.Get(), rtv, &other, &load_other,
                                                                o.load_chunks, o.runs, period, lp));
        row("two devices, presenter queue HIGH priority", bench(p_high, src, conv, target.Get(), rtv, &other, &load_other,
                                                               o.load_chunks, o.runs, period, lp));
    }
    return 0;
}

}  // namespace

int wmain(int argc, wchar_t **argv) {
    Options o;
    bool bench_mode = false;
    for (int i = 1; i < argc; ++i) {
        const std::wstring a = argv[i];
        if (a == L"--format" && i + 1 < argc) o.format = std::wstring(argv[++i]) == L"nv12" ? Yuv::Nv12 : Yuv::P010;
        else if (a == L"--seconds" && i + 1 < argc) o.seconds = _wtof(argv[++i]);
        else if (a == L"--fps" && i + 1 < argc) o.fps = _wtof(argv[++i]);
        else if (a == L"--load-ms" && i + 1 < argc) o.load_ms = _wtof(argv[++i]);
        else if (a == L"--load-chunks" && i + 1 < argc) o.load_chunks = std::max(1, _wtoi(argv[++i]));
        else if (a == L"--runs" && i + 1 < argc) o.runs = std::max(20, _wtoi(argv[++i]));
        else if (a == L"--adapter" && i + 1 < argc) o.adapter = argv[++i];
        else if (a == L"--vsync") o.vsync = true;
        else if (a == L"--sdr") o.sdr = true;
        else if (a == L"--bench-queues") bench_mode = true;
        else {
            fwprintf(stderr, L"usage: spike_presenter.exe [--format p010|nv12] [--seconds N] [--fps F] [--load-ms X] [--vsync] "
                             L"[--sdr] [--adapter NAME]\n       spike_presenter.exe --bench-queues [--load-ms X] "
                             L"[--load-chunks N] [--runs N]\n");
            return 2;
        }
    }
    if (bench_mode) {
        if (o.load_ms <= 0) o.load_ms = 9;
        return bench_queues(o);
    }
    return present(o);
}
