// SPDX-License-Identifier: MIT
#include "frame_capture.h"

#include <wincodec.h>

#include <cstring>
#include <format>
#include <memory>

#include "log.h"

namespace glasir::native {

using Microsoft::WRL::ComPtr;

namespace {

UINT64 align_up(UINT64 v, UINT64 a) { return (v + a - 1) & ~(a - 1); }

// One frame as a PNG: R10G10B10A2 rows (pitch bytes apart) as 16-bit RGBA
// for HDR10 (PQ), else rounded to 8-bit BGRA (WIC's PNG encoder's order).
bool write_png(IWICImagingFactory *wic, const std::wstring &path, const BYTE *rows, UINT pitch, UINT w, UINT h,
               bool hdr) {
    const size_t stride = size_t(w) * (hdr ? 8 : 4);
    std::vector<BYTE> out(stride * h);
    for (UINT y = 0; y < h; ++y) {
        const BYTE *row = rows + size_t(y) * pitch;
        BYTE *o = out.data() + size_t(y) * stride;
        for (UINT x = 0; x < w; ++x) {
            UINT32 v;
            std::memcpy(&v, row + size_t(x) * 4, 4);
            const UINT32 c[3] = {v & 1023u, (v >> 10) & 1023u, (v >> 20) & 1023u};
            if (hdr) {
                const UINT16 px[4] = {UINT16((c[0] << 6) | (c[0] >> 4)), UINT16((c[1] << 6) | (c[1] >> 4)),
                                      UINT16((c[2] << 6) | (c[2] >> 4)), 0xFFFF};
                std::memcpy(o + size_t(x) * 8, px, 8);
            } else {
                BYTE *p = o + size_t(x) * 4;
                p[0] = BYTE((c[2] * 255u + 511u) / 1023u);
                p[1] = BYTE((c[1] * 255u + 511u) / 1023u);
                p[2] = BYTE((c[0] * 255u + 511u) / 1023u);
                p[3] = 255;
            }
        }
    }
    WICPixelFormatGUID format = hdr ? GUID_WICPixelFormat64bppRGBA : GUID_WICPixelFormat32bppBGRA;
    const WICPixelFormatGUID wanted = format;
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapEncoder> encoder;
    ComPtr<IWICBitmapFrameEncode> frame;
    return SUCCEEDED(wic->CreateStream(&stream)) && SUCCEEDED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) &&
           SUCCEEDED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)) &&
           SUCCEEDED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache)) &&
           SUCCEEDED(encoder->CreateNewFrame(&frame, nullptr)) && SUCCEEDED(frame->Initialize(nullptr)) &&
           SUCCEEDED(frame->SetSize(w, h)) && SUCCEEDED(frame->SetPixelFormat(&format)) && IsEqualGUID(format, wanted) &&
           SUCCEEDED(frame->WritePixels(h, UINT(stride), UINT(out.size()), out.data())) && SUCCEEDED(frame->Commit()) &&
           SUCCEEDED(encoder->Commit());
}

}  // namespace

// ---------------------------------------------------------------- render thread

bool FrameCapture::arm(const std::wstring &captures_dir, double now) {
    bool busy = active_;
    {
        std::lock_guard<std::mutex> lock(m_);
        busy = busy || writing_;
        if (busy) done_ = Result{L"", "still saving the last frames", 0, 0};
    }
    if (busy) return false;
    reap_deferred();
    if (writer_.joinable()) writer_.join();
    reset();
    // Named when it was asked for, as the add-on names its folders (bug_report.cpp checks the name).
    SYSTEMTIME t;
    GetLocalTime(&t);
    folder_ = captures_dir + std::format(L"\\{:04}{:02}{:02}-{:02}{:02}{:02}-{:03}", t.wYear, t.wMonth, t.wDay, t.wHour,
                                         t.wMinute, t.wSecond, t.wMilliseconds);
    active_ = true;
    armed_at_ = now;
    log(L"native: frame capture: saving the next {} frames", kReals);
    return true;
}

ID3D12Resource *FrameCapture::want(ID3D12Device *device, Role role, int index, int m, UINT w, UINT h, bool hdr,
                                   UINT &pitch) {
    pending_.reset();
    if (!active_ || !w || !h) return nullptr;
    if (role == Role::Still && !still_) return nullptr;
    if (role == Role::Between && reals_ == 0) return nullptr;  // before f01: not between two of them
    // A new pair's first frame in between: those of a pair whose real frame
    // never went out (a new frame came first) are between nothing.
    if (role == Role::Between && index == 1) {
        while (!shots_.empty() && shots_.back().name[0] != 'f') {
            if (shots_.back().buffer) retired_.push_back(std::move(shots_.back().buffer));
            shots_.pop_back();
            --betweens_;
        }
    }
    if (!shots_.empty() && (w != w_ || h != h_ || hdr != hdr_)) {
        cut(hdr != hdr_ ? "the picture switched between SDR and HDR" : "the picture's size changed");
        return nullptr;
    }
    Shot shot;
    if (role == Role::Between) {
        shot.name = m > 2 ? std::format("between_f{:02}_f{:02}_{}", reals_, reals_ + 1, index)
                          : std::format("between_f{:02}_f{:02}", reals_, reals_ + 1);
    } else {
        shot.name = std::format("f{:02}", reals_ + 1);
    }
    const UINT row = UINT(align_up(UINT64(w) * 4, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT));
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = UINT64(row) * h;
    d.Height = 1;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    const HRESULT hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST,
                                                       nullptr, IID_PPV_ARGS(&shot.buffer));
    if (FAILED(hr)) {
        log(L"native: frame capture: no memory for {} ({})", widen(shot.name), hresult_text(hr));
        cut("no memory for another frame");
        return nullptr;
    }
    w_ = w;
    h_ = h;
    hdr_ = hdr;
    pitch_ = pitch = row;
    pending_real_ = role != Role::Between;
    pending_ = std::move(shot);
    return pending_->buffer.Get();
}

void FrameCapture::drawn(bool ok, ID3D12Fence *fence, UINT64 value) {
    if (!pending_) return;
    Shot shot = std::move(*pending_);
    pending_.reset();
    if (!active_) return;
    if (!ok) {
        if (fence && value > 0 && fence->GetCompletedValue() < value && shot.buffer) {
            retired_.push_back(std::move(shot.buffer));
            if (fence_.Get() != fence || value > fence_value_) {
                fence_ = fence;
                fence_value_ = value;
            }
        }
        cut("a frame could not be drawn");
        return;
    }
    fence_ = fence;
    fence_value_ = value;
    shots_.push_back(std::move(shot));
    if (pending_real_) {
        ++reals_;
        if (still_) {
            finish(std::format("no new frame from the source for {:.0f} s: one frame", kStillAfter));
            return;
        }
        if (reals_ == kReals) finish("");
    } else {
        ++betweens_;
    }
}

bool FrameCapture::tick(double now) {
    reap_deferred();
    if (!active_) return false;
    const double waited = now - armed_at_;
    if (reals_ > 0 && waited >= kStillAfter) {
        finish(std::format("no new frame from the source for {:.0f} s", kStillAfter));
    } else if (reals_ == 0 && waited >= kGiveUpAfter) {
        fail("nothing was drawn to capture");
    } else if (reals_ == 0 && waited >= kStillAfter) {
        still_ = true;
    }
    return active_ && still_;
}

void FrameCapture::cut(const std::string &why) {
    if (!active_) return;
    if (reals_ == 0) fail(why);
    else finish(why);
}

void FrameCapture::fail(const std::string &why) {
    log(L"native: frame capture: none saved: {}", widen(why));
    reset();
    std::lock_guard<std::mutex> lock(m_);
    done_ = Result{L"", why, 0, 0};
}

void FrameCapture::finish(const std::string &why) {
    // Frames in between after the last real frame are between nothing.
    // Keep their readback buffers alive until fence_value_ passes their copy.
    while (!shots_.empty() && shots_.back().name[0] != 'f') {
        if (shots_.back().buffer) retired_.push_back(std::move(shots_.back().buffer));
        shots_.pop_back();
        --betweens_;
    }
    auto job = std::make_shared<Job>();
    job->shots = std::move(shots_);
    job->retired = std::move(retired_);
    job->width = w_;
    job->height = h_;
    job->pitch = pitch_;
    job->hdr = hdr_;
    job->fence = fence_;
    job->fence_value = fence_value_;
    job->folder = folder_;
    job->reals = reals_;
    job->betweens = betweens_;
    job->cut = why;
    reset();
    if (writer_.joinable()) writer_.join();  // arm() let only a finished one be
    {
        std::lock_guard<std::mutex> lock(m_);
        writing_ = true;
    }
    writer_ = std::thread([this, job] {
        SetThreadDescription(GetCurrentThread(), L"Glasir frame capture");
        // It may run while a game is being played.
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        Result r = write(*job);
        const bool gpu_done = !job->fence || job->fence->GetCompletedValue() >= job->fence_value;
        if (gpu_done) {
            job->shots.clear();  // the readback buffers go here, off the render thread
            job->retired.clear();
        }
        std::lock_guard<std::mutex> lock(m_);
        if (!gpu_done) {
            Deferred d;
            d.fence = job->fence;
            d.value = job->fence_value;
            for (Shot &s : job->shots) {
                if (s.buffer) d.buffers.push_back(std::move(s.buffer));
            }
            for (auto &b : job->retired) {
                if (b) d.buffers.push_back(std::move(b));
            }
            if (!d.buffers.empty()) {
                deferred_.push_back(std::move(d));
                has_deferred_.store(true, std::memory_order_release);
            }
        }
        done_ = std::move(r);
        writing_ = false;
    });
}

void FrameCapture::reset() {
    active_ = false;
    if (fence_ && fence_->GetCompletedValue() < fence_value_ && (!shots_.empty() || !retired_.empty())) {
        Deferred d;
        d.fence = fence_;
        d.value = fence_value_;
        for (Shot &s : shots_) {
            if (s.buffer) d.buffers.push_back(std::move(s.buffer));
        }
        for (auto &b : retired_) {
            if (b) d.buffers.push_back(std::move(b));
        }
        if (!d.buffers.empty()) {
            std::lock_guard<std::mutex> lock(m_);
            deferred_.push_back(std::move(d));
            has_deferred_.store(true, std::memory_order_release);
        }
    }
    shots_.clear();
    retired_.clear();
    pending_.reset();
    reals_ = betweens_ = 0;
    still_ = false;
    fence_.Reset();
    fence_value_ = 0;
}

void FrameCapture::reap_deferred() {
    if (!has_deferred_.load(std::memory_order_acquire)) return;
    std::vector<Deferred> done;
    {
        std::lock_guard<std::mutex> lock(m_);
        for (auto it = deferred_.begin(); it != deferred_.end();) {
            if (!it->fence || it->fence->GetCompletedValue() >= it->value) {
                done.push_back(std::move(*it));
                it = deferred_.erase(it);
            } else {
                ++it;
            }
        }
        has_deferred_.store(!deferred_.empty(), std::memory_order_release);
    }
}

void FrameCapture::shutdown() {
    if (active_) log(L"native: frame capture: dropped (closing)");
    reset();
    if (writer_.joinable()) writer_.join();
    std::vector<Deferred> left;
    {
        std::lock_guard<std::mutex> lock(m_);
        left = std::move(deferred_);
        has_deferred_.store(false, std::memory_order_release);
    }
    for (Deferred &d : left) {
        if (d.fence && d.fence->GetCompletedValue() < d.value) {
            HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (done && SUCCEEDED(d.fence->SetEventOnCompletion(d.value, done))) WaitForSingleObject(done, 10000);
            if (done) CloseHandle(done);
        }
    }
}

bool FrameCapture::take(Result &out) {
    std::lock_guard<std::mutex> lock(m_);
    if (!done_) return false;
    out = std::move(*done_);
    done_.reset();
    return true;
}

// ---------------------------------------------------------------- the writer

FrameCapture::Result FrameCapture::write(Job &job) {
    Result r;
    r.reals = job.reals;
    r.betweens = job.betweens;
    r.why = job.cut;
    auto failed = [&](const std::string &why) {
        log(L"native: frame capture: none saved: {}", widen(why));
        r.folder.clear();
        r.why = why;
        return r;
    };
    // The copies are done once the fence has passed the last of them.
    if (job.fence && job.fence->GetCompletedValue() < job.fence_value) {
        HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        const bool ok = done && SUCCEEDED(job.fence->SetEventOnCompletion(job.fence_value, done)) &&
                        WaitForSingleObject(done, 10000) == WAIT_OBJECT_0;
        if (done) CloseHandle(done);
        if (!ok) return failed("the GPU did not finish the copies");
    }

    // Its own folder, never one in use.
    const std::wstring parent = job.folder.substr(0, job.folder.find_last_of(L'\\'));
    CreateDirectoryW(parent.c_str(), nullptr);
    std::wstring folder = job.folder;
    for (int n = 2; !CreateDirectoryW(folder.c_str(), nullptr); ++n) {
        if (GetLastError() != ERROR_ALREADY_EXISTS || n > 99) return failed("its folder could not be made");
        folder = job.folder + L"-" + std::to_wstring(n);
    }

    const bool com = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
    bool ok;
    {
        ComPtr<IWICImagingFactory> wic;
        ok = SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)));
        for (Shot &shot : job.shots) {
            if (!ok) break;
            BYTE *p = nullptr;
            const D3D12_RANGE all{0, SIZE_T(job.pitch) * job.height};
            ok = SUCCEEDED(shot.buffer->Map(0, &all, reinterpret_cast<void **>(&p)));
            if (!ok) break;
            ok = write_png(wic.Get(), folder + L"\\" + widen(shot.name) + L".png", p, job.pitch, job.width, job.height,
                           job.hdr);
            const D3D12_RANGE none{0, 0};
            shot.buffer->Unmap(0, &none);
            shot.buffer.Reset();
        }
    }
    if (com) CoUninitialize();
    if (!ok) {
        // Half a capture would pass for a whole one: none.
        for (const Shot &shot : job.shots) DeleteFileW((folder + L"\\" + widen(shot.name) + L".png").c_str());
        RemoveDirectoryW(folder.c_str());
        return failed("the PNG files could not be written");
    }
    r.folder = folder;
    log(L"native: frame capture: {} real and {} in between saved in {} ({}x{}, {}){}{}", job.reals, job.betweens,
        folder, job.width, job.height, job.hdr ? L"16-bit HDR10 PQ" : L"8-bit SDR", job.cut.empty() ? L"" : L"; ",
        widen(job.cut));
    return r;
}

}  // namespace glasir::native
