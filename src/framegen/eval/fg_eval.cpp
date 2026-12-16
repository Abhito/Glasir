// SPDX-License-Identifier: MPL-2.0
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
// Copyright (c) 2026 Abhito
// fg_eval - scores the add-on's in-between frames against the true ones.
//
// Reads the clips make_sequences.sh writes (seq/<clip>/f01.png ... f09.png,
// odd = real frames, even = true in-between frames) - or a folder the add-on's
// capture key saved (f01.png ... f05.png, five real frames in a row: the frame
// made between f01 and f03 is scored against f02) - makes each in-between
// frame on the GPU with fg::Interpolator - the same code the add-on runs - and
// compares it with the true one (PSNR over RGB; higher is better, identical
// is "inf"). "repeat" (show the earlier real frame again) is the baseline any
// method has to beat. GPU time is measured with timestamp queries.
//
//   fg_eval.exe [--clip NAME] [--out DIR] [--methods repeat,blend,motion] SEQ_DIR
//
// Method "vfg" is NVIDIA's Video Frame Generation through fg_vfg.h, as the
// add-on runs it: --vfg-runtime DIR (or GLASIR_VFG_RUNTIME) is the folder with
// its DLLs, --vfg-mode low|medium|high its model, --vfg-no-auto-cut turns its
// own cut detection off. 16-bit clips go to it as 10-bit, the others as 8-bit.
// NVIDIA's licence forbids giving its results (scores, timings) to others
// without NVIDIA's permission: keep them out of the repository and its issues.
//
// Methods "dlssg" and "anr" are DLSS Frame Generation and Apex's ANR FG
// through fg_ngx_fg.h, on a Direct3D 12 device on the same GPU: each pair's
// frames go up from memory and the frame in between comes back.
// "dlssg" is the one the driver's NGX has (it says which on stderr);
// --anr-dll PATH (or GLASIR_ANR_DLL) is ANR's nvngx_dlssg.dll. --global-mv (a
// test) gives them each pair's one global motion in place of zeros; --our-mv
// (a test) the interpolator's own motion, its field from b back to a made
// per-pixel motion vectors (--our-mv-sign S scales them; 1 is right). NGX
// writes its logs to %TEMP%\fg_eval_ngx.
// 8-bit clips go to them as RGBA8 (SDR), 16-bit ones as 10-bit HDR10.
//
// --multiplier M (3 or 4): every Mth file is a real frame and the M - 1
// between two of them are the true frames for the M - 1 made between that
// pair, a third or a quarter of the way apart (clips made with
// `STEPS=M make_sequences.sh`; of a capture's five frames, 4 uses the first
// and the last).
//
// --picture X0 Y0 X1 Y1: the picture's place in frames with black bars (the
// add-on's PictureOnly): the generator works on that part alone. --adjacent
// and --set NAME VALUE: below.
//
// With --out, the first in-between frame of each clip and method is saved as
// <clip>_<method>.png for looking at.

#include <windows.h>
#include <d3d11.h>
#include <d3d12.h>
#include <dxgi.h>
#include <wincodec.h>
#include <psapi.h>
#include <wrl/client.h>
#include <DirectXPackedVector.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "fg_interp.h"
#include "fg_ngx_fg.h"
#include "fg_vfg.h"

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")

using Microsoft::WRL::ComPtr;
namespace fs = std::filesystem;

namespace {

// 16 bits a channel whatever the file had, so 10-bit captures keep theirs.
struct Image {
    UINT w = 0, h = 0;
    UINT bits = 8;  // a channel in the file
    std::vector<UINT16> rgba;
};

bool load_png(IWICImagingFactory *wic, const fs::path &path, Image &img) {
    ComPtr<IWICBitmapDecoder> decoder;
    ComPtr<IWICBitmapFrameDecode> frame;
    ComPtr<IWICFormatConverter> converter;
    if (FAILED(wic->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnLoad,
                                              &decoder)) ||
        FAILED(decoder->GetFrame(0, &frame)) || FAILED(wic->CreateFormatConverter(&converter)) ||
        FAILED(converter->Initialize(frame.Get(), GUID_WICPixelFormat64bppRGBA, WICBitmapDitherTypeNone, nullptr, 0,
                                     WICBitmapPaletteTypeCustom)) ||
        FAILED(converter->GetSize(&img.w, &img.h)))
        return false;
    WICPixelFormatGUID stored{};
    if (SUCCEEDED(frame->GetPixelFormat(&stored)) &&
        (IsEqualGUID(stored, GUID_WICPixelFormat48bppRGB) || IsEqualGUID(stored, GUID_WICPixelFormat64bppRGBA) ||
         IsEqualGUID(stored, GUID_WICPixelFormat48bppBGR) || IsEqualGUID(stored, GUID_WICPixelFormat64bppBGRA) ||
         IsEqualGUID(stored, GUID_WICPixelFormat16bppGray)))
        img.bits = 16;
    img.rgba.resize(size_t(img.w) * img.h * 4);
    return SUCCEEDED(converter->CopyPixels(nullptr, img.w * 8, static_cast<UINT>(img.rgba.size() * 2),
                                           reinterpret_cast<BYTE *>(img.rgba.data())));
}

// An 8-bit preview, as BGRA (the order WIC's PNG encoder takes).
bool save_png(IWICImagingFactory *wic, const fs::path &path, const Image &img) {
    std::vector<BYTE> bgra(img.rgba.size());
    for (size_t i = 0; i < bgra.size(); i += 4) {
        bgra[i] = BYTE(img.rgba[i + 2] >> 8);
        bgra[i + 1] = BYTE(img.rgba[i + 1] >> 8);
        bgra[i + 2] = BYTE(img.rgba[i] >> 8);
        bgra[i + 3] = BYTE(img.rgba[i + 3] >> 8);
    }
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapEncoder> encoder;
    ComPtr<IWICBitmapFrameEncode> frame;
    WICPixelFormatGUID format = GUID_WICPixelFormat32bppBGRA;
    return SUCCEEDED(wic->CreateStream(&stream)) &&
           SUCCEEDED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) &&
           SUCCEEDED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)) &&
           SUCCEEDED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache)) &&
           SUCCEEDED(encoder->CreateNewFrame(&frame, nullptr)) && SUCCEEDED(frame->Initialize(nullptr)) &&
           SUCCEEDED(frame->SetSize(img.w, img.h)) && SUCCEEDED(frame->SetPixelFormat(&format)) &&
           IsEqualGUID(format, GUID_WICPixelFormat32bppBGRA) &&
           SUCCEEDED(frame->WritePixels(img.h, img.w * 4, static_cast<UINT>(bgra.size()), bgra.data())) &&
           SUCCEEDED(frame->Commit()) && SUCCEEDED(encoder->Commit());
}

double psnr(const Image &a, const Image &b) {
    double sum = 0;
    const size_t n = size_t(a.w) * a.h;
    for (size_t i = 0; i < n; ++i)
        for (int c = 0; c < 3; ++c) {
            const double d = double(a.rgba[i * 4 + c]) - double(b.rgba[i * 4 + c]);
            sum += d * d;
        }
    const double mse = sum / (double(n) * 3.0);
    return mse <= 0 ? INFINITY : 10.0 * std::log10(65535.0 * 65535.0 / mse);
}

struct Gpu {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<ID3D11Query> disjoint, start, end;
};

bool make_texture(Gpu &gpu, const Image &img, ComPtr<ID3D11Texture2D> &tex, ComPtr<ID3D11ShaderResourceView> &srv) {
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = img.w;
    desc.Height = img.h;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R16G16B16A16_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA data{img.rgba.data(), img.w * 8, 0};
    return SUCCEEDED(gpu.device->CreateTexture2D(&desc, &data, &tex)) &&
           SUCCEEDED(gpu.device->CreateShaderResourceView(tex.Get(), nullptr, &srv));
}

// Times one draw on the GPU, in milliseconds.
double timed(Gpu &gpu, const std::function<void()> &work) {
    gpu.ctx->Begin(gpu.disjoint.Get());
    gpu.ctx->End(gpu.start.Get());
    work();
    gpu.ctx->End(gpu.end.Get());
    gpu.ctx->End(gpu.disjoint.Get());
    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{};
    while (gpu.ctx->GetData(gpu.disjoint.Get(), &dj, sizeof(dj), 0) == S_FALSE) YieldProcessor();
    UINT64 t0 = 0, t1 = 0;
    while (gpu.ctx->GetData(gpu.start.Get(), &t0, sizeof(t0), 0) == S_FALSE) YieldProcessor();
    while (gpu.ctx->GetData(gpu.end.Get(), &t1, sizeof(t1), 0) == S_FALSE) YieldProcessor();
    return dj.Disjoint || dj.Frequency == 0 ? -1.0 : double(t1 - t0) * 1000.0 / double(dj.Frequency);
}

// Methods "dlssg" and "anr": a Direct3D 12 device on the evaluator's GPU,
// two picture textures (the generator keeps the earlier one), an output, and
// the frames' way up and back through memory.
class NgxEval {
public:
    bool start(ID3D11Device *d11, fg::NgxFgKind kind, const std::wstring &where, std::string &error) {
        ComPtr<IDXGIDevice> dxgi;
        ComPtr<IDXGIAdapter> adapter;
        if (FAILED(d11->QueryInterface(IID_PPV_ARGS(&dxgi))) || FAILED(dxgi->GetAdapter(&adapter)) ||
            FAILED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev_))))
            return error = "no Direct3D 12 device", false;
        D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
        if (FAILED(dev_->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue_))) ||
            FAILED(dev_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc_))) ||
            FAILED(dev_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc_.Get(), nullptr, IID_PPV_ARGS(&list_))) ||
            FAILED(dev_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc2_))) ||
            FAILED(dev_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc2_.Get(), nullptr, IID_PPV_ARGS(&list2_))) ||
            FAILED(dev_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_))))
            return error = "no Direct3D 12 queue", false;
        D3D12_QUERY_HEAP_DESC hd{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 2};
        stamp_back_ = buffer(D3D12_HEAP_TYPE_READBACK, 16, D3D12_RESOURCE_STATE_COPY_DEST);
        if (FAILED(dev_->CreateQueryHeap(&hd, IID_PPV_ARGS(&stamps_))) || !stamp_back_)
            return error = "no timestamp queries", false;
        queue_->GetTimestampFrequency(&frequency_);
        wchar_t temp[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, temp);
        kind_ = kind, where_ = where, data_ = std::wstring(temp) + L"fg_eval_ngx";
        return gen_.start(dev_.Get(), kind, where, data_, error) && run(error);
    }
    int max_count() const { return gen_.max_count(); }

    // The frame in between number index of count, between the picture given
    // before (reset: none) and img, into out; ms: the generator's GPU time.
    // mv: one motion vector for the whole picture (pixels to the picture
    // before); field: one for each pixel (x, y pairs); neither: zeros.
    bool generate(const Image &img, bool reset, int count, int index, bool give, const float *mv,
                  const std::vector<float> *field, Image &out, double &ms, std::string &error) {
        const bool ten = img.bits > 8;
        const DXGI_FORMAT format = ten ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
        if (!gen_.ready() || gen_.width() != img.w || gen_.height() != img.h || gen_.format() != format) {
            // ANR FG makes no feature of another format after its first: started anew for one.
            if (gen_.ready() && gen_.format() != format && kind_ == fg::NgxFgKind::Provider) {
                gen_.stop();
                if (!gen_.start(dev_.Get(), kind_, where_, data_, error)) return false;
            }
            pictures_[0] = texture(img.w, img.h, format, false);
            pictures_[1] = texture(img.w, img.h, format, false);
            out_ = texture(img.w, img.h, format, true);
            pitch_ = (img.w * 4 + 255) & ~255u;
            const UINT64 bytes = UINT64(pitch_) * img.h;
            up_ = buffer(D3D12_HEAP_TYPE_UPLOAD, bytes, D3D12_RESOURCE_STATE_GENERIC_READ);
            mv_up_.Reset();
            back_ = buffer(D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_STATE_COPY_DEST);
            if (!pictures_[0] || !pictures_[1] || !out_ || !up_ || !back_) return error = "no textures", false;
            if (!gen_.create(list_.Get(), img.w, img.h, format, error) || !run(error)) return false;
            if (!said_) {  // which frame generation DLL is loaded (NGX's cache's folders are by version)
                said_ = true;
                HMODULE mods[512];
                DWORD size = 0;
                EnumProcessModules(GetCurrentProcess(), mods, sizeof(mods), &size);
                for (DWORD k = 0; k < size / sizeof(HMODULE) && k < 512; ++k) {
                    wchar_t path[MAX_PATH] = {};
                    GetModuleFileNameW(mods[k], path, MAX_PATH);
                    std::wstring lower = path;
                    for (auto &c : lower) c = towlower(c);
                    if (lower.find(L"dlssg") != std::wstring::npos) fwprintf(stderr, L"[%s]\n", path);
                }
            }
        }
        // A new picture goes into the texture the generator is not keeping.
        if (give) {
            current_ ^= 1;
            ten_shift_ = ten && shifted(img);
            BYTE *base = nullptr;
            if (FAILED(up_->Map(0, nullptr, reinterpret_cast<void **>(&base))))
                return error = "the upload buffer did not map", false;
            for (size_t i = 0, n = size_t(img.w) * img.h; i < n; ++i) {
                UINT &p = reinterpret_cast<UINT *>(base + (i / img.w) * pitch_)[i % img.w];
                const UINT16 *s = &img.rgba[i * 4];
                if (ten)
                    p = pack10(s[0]) | pack10(s[1]) << 10 | pack10(s[2]) << 20 | 3u << 30;
                else
                    p = UINT(s[0] >> 8) | UINT(s[1] >> 8) << 8 | UINT(s[2] >> 8) << 16 | 0xFFu << 24;
            }
            up_->Unmap(0, nullptr);
            ID3D12Resource *pic = pictures_[current_].Get();
            barrier(pic, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
            copy_up(pic, img.w, img.h, format);
            barrier(pic, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            if (mv || field) {
                if (!mv_up_) mv_up_ = buffer(D3D12_HEAP_TYPE_UPLOAD, UINT64(pitch_) * img.h, D3D12_RESOURCE_STATE_GENERIC_READ);
                BYTE *m = nullptr;
                if (!mv_up_ || FAILED(mv_up_->Map(0, nullptr, reinterpret_cast<void **>(&m))))
                    return error = "no buffer for the motion vectors", false;
                using DirectX::PackedVector::XMConvertFloatToHalf;
                auto half2 = [](float x, float y) {
                    return UINT(XMConvertFloatToHalf(x)) | UINT(XMConvertFloatToHalf(y)) << 16;
                };
                for (UINT y = 0; y < img.h; ++y) {
                    UINT *row = reinterpret_cast<UINT *>(m + size_t(y) * pitch_);
                    if (field)
                        for (UINT x = 0; x < img.w; ++x) {
                            const float *f = &(*field)[(size_t(y) * img.w + x) * 2];
                            row[x] = half2(f[0], f[1]);
                        }
                    else
                        std::fill_n(row, img.w, half2(mv[0], mv[1]));
                }
                mv_up_->Unmap(0, nullptr);
                D3D12_TEXTURE_COPY_LOCATION s{mv_up_.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
                D3D12_TEXTURE_COPY_LOCATION d{gen_.motion(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
                s.PlacedFootprint.Footprint = {DXGI_FORMAT_R16G16_FLOAT, img.w, img.h, 1, pitch_};
                barrier(gen_.motion(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
                list_->CopyTextureRegion(&d, 0, 0, 0, &s, nullptr);
                barrier(gen_.motion(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            }
        }
        // The output is read in a list of its own, submitted after the
        // evaluate's: ANR FG does its work on a Vulkan device of its own,
        // between the two submissions (it hooks the queue). Its time is from
        // before the evaluate to the start of the second list.
        list_->EndQuery(stamps_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
        if (!gen_.evaluate(list_.Get(), pictures_[current_].Get(), out_.Get(), count, index, reset, ten, error)) return false;
        list2_->EndQuery(stamps_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 1);
        list2_->ResolveQueryData(stamps_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, stamp_back_.Get(), 0);
        barrier(out_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE, list2_.Get());
        copy_back(out_.Get(), img.w, img.h, format);
        barrier(out_.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, list2_.Get());
        if (!run(error, list2_.Get())) return false;
        UINT64 *t = nullptr;
        if (FAILED(stamp_back_->Map(0, nullptr, reinterpret_cast<void **>(&t))))
            return error = "the timestamps did not map", false;
        ms = frequency_ ? double(t[1] - t[0]) * 1000.0 / double(frequency_) : -1.0;
        stamp_back_->Unmap(0, nullptr);
        out.w = img.w, out.h = img.h, out.bits = img.bits;
        out.rgba.resize(size_t(img.w) * img.h * 4);
        const BYTE *base = nullptr;
        if (FAILED(back_->Map(0, nullptr, (void **)&base))) return error = "the readback buffer did not map", false;
        for (size_t i = 0, n = size_t(img.w) * img.h; i < n; ++i) {
            const UINT v = reinterpret_cast<const UINT *>(base + (i / img.w) * pitch_)[i % img.w];
            UINT16 *d = &out.rgba[i * 4];
            if (ten) {
                for (int c = 0; c < 3; ++c) d[c] = unpack10((v >> (10 * c)) & 1023);
            } else {
                for (int c = 0; c < 3; ++c) d[c] = UINT16(((v >> (8 * c)) & 255) * 257);
            }
            d[3] = 65535;
        }
        back_->Unmap(0, nullptr);
        return true;
    }

    ~NgxEval() {
        // Wait for everything submitted, also after run() gave up after 30 s,
        // before the feature goes (a null event makes the call wait).
        if (queue_ && fence_ && SUCCEEDED(queue_->Signal(fence_.Get(), ++value_)))
            fence_->SetEventOnCompletion(value_, nullptr);
        gen_.stop();
    }

private:
    // 16-bit values that are 10-bit ones shifted up (all multiples of 64) go
    // back the same way, others scaled.
    static bool shifted(const Image &img) {
        for (size_t px = 0; px < img.rgba.size() / 4; px += 97)  // red, green, blue (alpha is 65535)
            for (size_t c = 0; c < 3; ++c)
                if (img.rgba[px * 4 + c] & 63) return false;
        return true;
    }
    UINT pack10(UINT16 v) const { return ten_shift_ ? UINT(v >> 6) : UINT((v * 1023u + 32767u) / 65535u); }
    UINT16 unpack10(UINT v) const { return ten_shift_ ? UINT16(v << 6) : UINT16((v * 65535u + 511u) / 1023u); }

    ComPtr<ID3D12Resource> texture(UINT w, UINT h, DXGI_FORMAT f, bool uav) {
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = w, d.Height = h, d.DepthOrArraySize = 1, d.MipLevels = 1, d.Format = f, d.SampleDesc.Count = 1;
        d.Flags = uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
        ComPtr<ID3D12Resource> r;
        dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d,
                                      uav ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS
                                          : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                      nullptr, IID_PPV_ARGS(&r));
        return r;
    }
    ComPtr<ID3D12Resource> buffer(D3D12_HEAP_TYPE type, UINT64 bytes, D3D12_RESOURCE_STATES state) {
        D3D12_HEAP_PROPERTIES hp{type};
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        d.Width = bytes, d.Height = 1, d.DepthOrArraySize = 1, d.MipLevels = 1, d.SampleDesc.Count = 1;
        d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> r;
        dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(&r));
        return r;
    }
    void barrier(ID3D12Resource *r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b,
                 ID3D12GraphicsCommandList *list = nullptr) {
        D3D12_RESOURCE_BARRIER br{};
        br.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, a, b};
        (list ? list : list_.Get())->ResourceBarrier(1, &br);
    }
    // Rows pitch_ bytes apart (D3D12 wants a multiple of 256).
    void copy_up(ID3D12Resource *dst, UINT w, UINT h, DXGI_FORMAT f) {
        D3D12_TEXTURE_COPY_LOCATION s{up_.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        D3D12_TEXTURE_COPY_LOCATION d{dst, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        s.PlacedFootprint.Footprint = {f, w, h, 1, pitch_};
        list_->CopyTextureRegion(&d, 0, 0, 0, &s, nullptr);
    }
    void copy_back(ID3D12Resource *src, UINT w, UINT h, DXGI_FORMAT f) {
        D3D12_TEXTURE_COPY_LOCATION d{back_.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        D3D12_TEXTURE_COPY_LOCATION s{src, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        d.PlacedFootprint.Footprint = {f, w, h, 1, pitch_};
        list2_->CopyTextureRegion(&d, 0, 0, 0, &s, nullptr);
    }
    // Runs list_ (then, in a submission of its own, second) and waits.
    bool run(std::string &error, ID3D12GraphicsCommandList *second = nullptr) {
        if (!list_ || !list2_ || !fence_) return true;  // start() failed before the queue was whole
        if (FAILED(list_->Close())) return error = "the command list did not close", false;
        ID3D12CommandList *lists[] = {list_.Get()};
        queue_->ExecuteCommandLists(1, lists);
        if (second) {
            if (FAILED(second->Close())) return error = "the command list did not close", false;
            ID3D12CommandList *more[] = {second};
            queue_->ExecuteCommandLists(1, more);
        }
        queue_->Signal(fence_.Get(), ++value_);
        if (fence_->GetCompletedValue() < value_) {
            HANDLE e = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (!e) {
                fence_->SetEventOnCompletion(value_, nullptr);  // no event: waits without a limit
            } else {
                fence_->SetEventOnCompletion(value_, e);
                const DWORD waited = WaitForSingleObject(e, 30000);
                CloseHandle(e);
                if (waited != WAIT_OBJECT_0) return error = "the GPU did not finish in 30 s", false;
            }
        }
        if (dev_->GetDeviceRemovedReason() != S_OK) return error = "the GPU device was removed", false;
        alloc_->Reset();
        list_->Reset(alloc_.Get(), nullptr);
        if (second) {
            alloc2_->Reset();
            second->Reset(alloc2_.Get(), nullptr);
        }
        return true;
    }

    ComPtr<ID3D12Device> dev_;
    ComPtr<ID3D12CommandQueue> queue_;
    ComPtr<ID3D12CommandAllocator> alloc_;
    ComPtr<ID3D12CommandAllocator> alloc2_;
    ComPtr<ID3D12GraphicsCommandList> list_, list2_;
    ComPtr<ID3D12Fence> fence_;
    ComPtr<ID3D12QueryHeap> stamps_;
    ComPtr<ID3D12Resource> stamp_back_, pictures_[2], out_, up_, back_, mv_up_;
    UINT64 value_ = 0, frequency_ = 0;
    UINT pitch_ = 0;
    int current_ = 0;
    bool ten_shift_ = false, said_ = false;
    fg::NgxFgKind kind_ = fg::NgxFgKind::Nvidia;
    std::wstring where_, data_;
    fg::NgxFrameGen gen_;
};

// --global-mv (a test): the one shift that best takes a to b, found on
// luma (a quarter-size search, then the full size around it). Returns the
// motion vector a game would give for b: pixels from b back to a.
void global_motion(const Image &a, const Image &b, float mv[2]) {
    auto luma = [](const Image &img, int scale, std::vector<float> &out, int &w, int &h) {
        w = int(img.w) / scale, h = int(img.h) / scale;
        out.assign(size_t(w) * h, 0.0f);
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                float sum = 0;
                for (int j = 0; j < scale; ++j)
                    for (int i = 0; i < scale; ++i) {
                        const UINT16 *p = &img.rgba[(size_t(y * scale + j) * img.w + size_t(x * scale + i)) * 4];
                        sum += 0.25f * p[0] + 0.5f * p[1] + 0.25f * p[2];
                    }
                out[size_t(y) * w + x] = sum / float(scale * scale * 65535);
            }
    };
    auto cost = [](const std::vector<float> &la, const std::vector<float> &lb, int w, int h, int dx, int dy, int step) {
        double sum = 0;
        size_t n = 0;
        for (int y = std::max(0, dy); y < std::min(h, h + dy); y += step)
            for (int x = std::max(0, dx); x < std::min(w, w + dx); x += step) {
                sum += std::abs(lb[size_t(y) * w + x] - la[size_t(y - dy) * w + (x - dx)]);
                ++n;
            }
        return n ? sum / double(n) : 1e9;
    };
    std::vector<float> la, lb;
    int w, h, bx = 0, by = 0;
    luma(a, 4, la, w, h);
    luma(b, 4, lb, w, h);
    double best = 1e9;
    for (int dy = -24; dy <= 24; ++dy)
        for (int dx = -24; dx <= 24; ++dx) {
            const double c = cost(la, lb, w, h, dx, dy, 2);
            if (c < best) best = c, bx = dx, by = dy;
        }
    luma(a, 1, la, w, h);
    luma(b, 1, lb, w, h);
    int fx = bx * 4, fy = by * 4;
    best = 1e9;
    for (int dy = by * 4 - 4; dy <= by * 4 + 4; ++dy)
        for (int dx = bx * 4 - 4; dx <= bx * 4 + 4; ++dx) {
            const double c = cost(la, lb, w, h, dx, dy, 3);
            if (c < best) best = c, fx = dx, fy = dy;
        }
    mv[0] = -float(fx);
    mv[1] = -float(fy);
}

// --our-mv (a test): the interpolator's last field from b back to a, made a
// game's motion vectors: one per pixel of the frame (bilinear between the
// cells' centres), in pixels, zero outside the picture.
void our_field(Gpu &gpu, const fg::Interpolator &interp, UINT w, UINT h, std::vector<float> &field) {
    field.assign(size_t(w) * h * 2, 0.0f);
    ID3D11Texture2D *src = interp.backward_field();
    if (!src) return;
    D3D11_TEXTURE2D_DESC d{};
    src->GetDesc(&d);
    d.BindFlags = 0, d.MiscFlags = 0, d.Usage = D3D11_USAGE_STAGING, d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> st;
    if (FAILED(gpu.device->CreateTexture2D(&d, nullptr, &st))) return;
    gpu.ctx->CopyResource(st.Get(), src);
    D3D11_MAPPED_SUBRESOURCE map{};
    if (FAILED(gpu.ctx->Map(st.Get(), 0, D3D11_MAP_READ, 0, &map))) return;
    const int gw = int(d.Width), gh = int(d.Height);
    auto cell = [&](int cx, int cy) {
        cx = std::clamp(cx, 0, gw - 1), cy = std::clamp(cy, 0, gh - 1);
        return reinterpret_cast<const float *>(static_cast<const BYTE *>(map.pData) + size_t(cy) * map.RowPitch) + cx * 2;
    };
    const fg::Picture &pic = interp.picture();
    const bool whole = pic.x1 == 0 || pic.y1 == 0;
    const UINT x0 = whole ? 0 : pic.x0, y0 = whole ? 0 : pic.y0, x1 = whole ? w : pic.x1, y1 = whole ? h : pic.y1;
    for (UINT y = y0; y < y1; ++y)
        for (UINT x = x0; x < x1; ++x) {
            // A cell is 16 frame pixels; its value is at its centre.
            const float fx = (float(x - x0) + 0.5f) / 16.0f - 0.5f, fy = (float(y - y0) + 0.5f) / 16.0f - 0.5f;
            const int cx = int(std::floor(fx)), cy = int(std::floor(fy));
            const float ax = fx - float(cx), ay = fy - float(cy);
            const float *c00 = cell(cx, cy), *c10 = cell(cx + 1, cy), *c01 = cell(cx, cy + 1), *c11 = cell(cx + 1, cy + 1);
            float *o = &field[(size_t(y) * w + x) * 2];
            for (int k = 0; k < 2; ++k)
                o[k] = 2.0f * ((c00[k] * (1 - ax) + c10[k] * ax) * (1 - ay) + (c01[k] * (1 - ax) + c11[k] * ax) * ay);
        }
    gpu.ctx->Unmap(st.Get(), 0);
}

struct Result {
    double psnr_sum = 0;
    int psnr_n = 0;
    bool any_inf = false;
    std::vector<double> ms;
};

}  // namespace

int wmain(int argc, wchar_t **argv) {
    std::wstring only_clip, out_dir, methods = L"repeat,blend,motion";
    bool profile = false, show_stats = false, show_layers = false, interp_profile_layers = false;
    // --adjacent: make the frame between each two frames in a row (f02 and f03
    // of a capture are what the add-on worked on) and only save it - there is
    // no true frame between them to score against.
    bool adjacent = false;
    // --picture X0 Y0 X1 Y1: where the picture is in frames with black bars (the add-on has it from mpv);
    // clips it does not fit in are made whole.
    fg::Picture picture;
    std::vector<std::pair<std::wstring, double>> tuning;  // --set NAME VALUE
    // Method "vfg" (fg_vfg.h).
    std::wstring vfg_runtime;
    fg::VfgMode vfg_mode = fg::VfgMode::medium;
    bool vfg_auto_cut = true;
    int multiplier = 2;  // --multiplier: real frames this many files apart
    std::wstring adapter_name;  // --adapter: a GPU by (part of) its name
    // Methods "dlssg" and "anr" (fg_ngx_fg.h).
    std::wstring anr_dll;
    bool ngx_global_mv = false;  // a test: give them the pair's one global motion
    bool our_mv = false;         // a test: give them the interpolator's motion
    float our_mv_sign = 1.0f;    // ... times this
    {
        wchar_t text[MAX_PATH];
        const DWORD len = GetEnvironmentVariableW(L"GLASIR_ANR_DLL", text, MAX_PATH);
        if (len > 0 && len < MAX_PATH) anr_dll = text;
    }
    {
        wchar_t text[MAX_PATH];
        const DWORD len = GetEnvironmentVariableW(L"GLASIR_VFG_RUNTIME", text, MAX_PATH);
        if (len > 0 && len < MAX_PATH) vfg_runtime = text;
    }
    fs::path seq_dir;
    for (int i = 1; i < argc; ++i) {
        std::wstring a = argv[i];
        if (a == L"--clip" && i + 1 < argc) only_clip = argv[++i];
        else if (a == L"--out" && i + 1 < argc) out_dir = argv[++i];
        else if (a == L"--methods" && i + 1 < argc) methods = argv[++i];
        else if (a == L"--profile") profile = true;
        else if (a == L"--adapter" && i + 1 < argc) adapter_name = argv[++i];
        else if (a == L"--profile-layers") profile = true, interp_profile_layers = true;
        else if (a == L"--stats") show_stats = true;
        else if (a == L"--layers") show_layers = true;
        else if (a == L"--adjacent") adjacent = true;
        else if (a == L"--vfg-runtime" && i + 1 < argc) vfg_runtime = argv[++i];
        else if (a == L"--vfg-no-auto-cut") vfg_auto_cut = false;
        else if (a == L"--anr-dll" && i + 1 < argc) anr_dll = argv[++i];
        else if (a == L"--global-mv") ngx_global_mv = true;
        else if (a == L"--our-mv") our_mv = true;
        else if (a == L"--our-mv-sign" && i + 1 < argc) our_mv_sign = float(_wtof(argv[++i]));
        else if (a == L"--multiplier" && i + 1 < argc) multiplier = std::clamp(_wtoi(argv[++i]), 2, 8);
        else if (a == L"--vfg-mode" && i + 1 < argc) {
            const std::wstring m = argv[++i];
            vfg_mode = m == L"low" ? fg::VfgMode::low : m == L"high" ? fg::VfgMode::high : fg::VfgMode::medium;
        }
        else if (a == L"--picture" && i + 4 < argc) {
            picture.x0 = UINT(_wtoi(argv[i + 1]));
            picture.y0 = UINT(_wtoi(argv[i + 2]));
            picture.x1 = UINT(_wtoi(argv[i + 3]));
            picture.y1 = UINT(_wtoi(argv[i + 4]));
            i += 4;
        }
        else if (a == L"--set" && i + 2 < argc) {
            tuning.emplace_back(argv[i + 1], _wtof(argv[i + 2]));
            i += 2;
        }
        else seq_dir = a;
    }
    if (seq_dir.empty()) {
        fwprintf(stderr, L"usage: fg_eval.exe [--clip NAME] [--out DIR] [--methods repeat,blend,motion] SEQ_DIR\n");
        return 2;
    }

    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ComPtr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))) {
        fwprintf(stderr, L"no WIC\n");
        return 1;
    }

    Gpu gpu;
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_12_1, D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    const UINT dev_flags = GetEnvironmentVariableW(L"FG_D3D_DEBUG", nullptr, 0) ? D3D11_CREATE_DEVICE_DEBUG : 0;
    // --adapter: the first GPU whose name has this in it (else the default one).
    ComPtr<IDXGIAdapter1> chosen;
    if (!adapter_name.empty()) {
        ComPtr<IDXGIFactory1> factory;
        CreateDXGIFactory1(IID_PPV_ARGS(&factory));
        ComPtr<IDXGIAdapter1> a;
        for (UINT n = 0; factory && !chosen && factory->EnumAdapters1(n, &a) == S_OK; ++n, a.Reset()) {
            DXGI_ADAPTER_DESC1 d{};
            a->GetDesc1(&d);
            if (!(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) && std::wstring(d.Description).find(adapter_name) != std::wstring::npos)
                chosen = a;
        }
        if (!chosen) {
            fwprintf(stderr, L"no GPU named like \"%s\"\n", adapter_name.c_str());
            return 1;
        }
    }
    if (FAILED(D3D11CreateDevice(chosen.Get(), chosen ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                 dev_flags, levels, 3, D3D11_SDK_VERSION, &gpu.device, nullptr, &gpu.ctx))) {
        fwprintf(stderr, L"no D3D11 device\n");
        return 1;
    }
    D3D11_QUERY_DESC qd{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
    gpu.device->CreateQuery(&qd, &gpu.disjoint);
    qd.Query = D3D11_QUERY_TIMESTAMP;
    gpu.device->CreateQuery(&qd, &gpu.start);
    gpu.device->CreateQuery(&qd, &gpu.end);
    {
        ComPtr<IDXGIDevice> dxgi;
        ComPtr<IDXGIAdapter> adapter;
        DXGI_ADAPTER_DESC ad{};
        if (SUCCEEDED(gpu.device.As(&dxgi)) && SUCCEEDED(dxgi->GetAdapter(&adapter)) && SUCCEEDED(adapter->GetDesc(&ad)))
            wprintf(L"GPU: %s\n", ad.Description);
    }

    std::vector<std::wstring> method_names;
    for (size_t p = 0; p <= methods.size();) {
        size_t q = methods.find(L',', p);
        if (q == std::wstring::npos) q = methods.size();
        if (q > p) method_names.push_back(methods.substr(p, q - p));
        p = q + 1;
    }
    if (!out_dir.empty()) fs::create_directories(out_dir);

    std::vector<fs::path> clips;
    for (auto &e : fs::directory_iterator(seq_dir))
        if (e.is_directory() && (only_clip.empty() || e.path().filename() == only_clip)) clips.push_back(e.path());
    std::sort(clips.begin(), clips.end());

    wprintf(L"\n%-12s", L"clip");
    for (auto &m : method_names) wprintf(L"  %10s dB %8s", m.c_str(), L"ms");
    wprintf(L"\n");

    fg::Interpolator interp;
    fg::Vfg vfg;
    bool vfg_ten_bit = false;
    std::unique_ptr<NgxEval> ngx_dlssg, ngx_anr;
    std::vector<float> field;  // --our-mv: the motion vectors of the pair being made
    interp.layer_profile = interp_profile_layers;
    for (auto &[name, value] : tuning) {
        if (name == L"radius_fine") interp.search_radius_fine = int(value);
        else if (name == L"radius_coarse") interp.search_radius_coarse = int(value);
        else if (name == L"search_lambda") interp.search_lambda = float(value);
        else if (name == L"mid_lambda") interp.mid_lambda = float(value);
        else if (name == L"occlusion_cost") interp.occlusion_cost = float(value);
        else if (name == L"flow_weight") interp.flow_weight = float(value);
        else if (name == L"bad_cost") interp.bad_cost = float(value);
        else if (name == L"cut_fraction") interp.cut_fraction = float(value);
        else if (name == L"cut_detailed") interp.cut_detailed = float(value);
        else if (name == L"layer_cost") interp.layer_cost = float(value);
        else if (name == L"slow_cost") interp.slow_cost = float(value);
        else if (name == L"static_eps") interp.static_eps = float(value);
        else if (name == L"gain_deadzone") interp.gain_deadzone = float(value);
        else if (name == L"gain_deadzone_matched") interp.gain_deadzone_matched = float(value);
        else if (name == L"soft_temp") interp.soft_temp = float(value);
        else if (name == L"soft_floor") interp.soft_floor = float(value);
        else if (name == L"soft_scale") interp.soft_scale = float(value);
        else if (name == L"debug_view") interp.debug_view = int(value);
        else if (name == L"still_check") interp.still_check = float(value);
        else if (name == L"reach_plateau") interp.reach_plateau = float(value);
        else if (name == L"soft_wide") interp.soft_wide = float(value);
        else if (name == L"guess_cost") interp.guess_cost = float(value);
        else if (name == L"guess_ratio") interp.guess_ratio = float(value);
        else if (name == L"hist_search") interp.hist_search = int(value);
        else if (name == L"hist_cost") interp.hist_cost = float(value);
        else if (name == L"hist_ratio") interp.hist_ratio = float(value);
        else if (name == L"edge_cost") interp.edge_cost = float(value);
        else if (name == L"edge_tol") interp.edge_tol = float(value);
        else if (name == L"edge_fit") interp.edge_fit = float(value);
        else if (name == L"edge_still") interp.edge_still = float(value);
        else if (name == L"edge_explains") interp.edge_explains = float(value);
        else if (name == L"edge_search") interp.edge_search = int(value);
        else if (name == L"hud_detail") interp.hud_detail = float(value);
        else if (name == L"hud_same") interp.hud_same = float(value);
        else if (name == L"hud_across") interp.hud_across = float(value);
        else if (name == L"hud_pixels") interp.hud_pixels = float(value);
        else if (name == L"hud_spread") interp.hud_spread = int(value);
        else if (name == L"hud_slack") interp.hud_slack = float(value);
        else if (name == L"persist_max") interp.persist_max = float(value);
        else if (name == L"warp_taps") interp.warp_taps = int(value);
        else if (name == L"warp_ring") interp.warp_ring = int(value);
        else if (name == L"layer_enable") interp.layer_enable = int(value);
        else if (name == L"layer_margin") interp.layer_margin = float(value);
        else if (name == L"layer_min_bin") interp.layer_min_bin = float(value);
        else if (name == L"layer_detail") interp.layer_detail = float(value);
        else if (name == L"layer_vdiff") interp.layer_vdiff = float(value);
        else if (name == L"layer_link") interp.layer_link = float(value);
        else if (name == L"layer_min_area") interp.layer_min_area = float(value);
        else if (name == L"layer_max_area") interp.layer_max_area = float(value);
        else if (name == L"layer_fill") interp.layer_fill = float(value);
        else if (name == L"layer_band") interp.layer_band = float(value);
        else if (name == L"layer_colour") interp.layer_colour = float(value);
        else if (name == L"layer_bgfail") interp.layer_bgfail = float(value);
        else if (name == L"layer_sup") interp.layer_sup = float(value);
        else if (name == L"layer_both") interp.layer_both = int(value);
        else if (name == L"layer_kill") interp.layer_kill = float(value);
        else if (name == L"layer_void") interp.layer_void = float(value);
        else if (name == L"layer_dark") interp.layer_dark = float(value);
        else if (name == L"layer_edge") interp.layer_edge = float(value);
        else if (name == L"layer_grow_iters") interp.layer_grow_iters = int(value);
        else if (name == L"layer_grow_passes") interp.layer_grow_passes = int(value);
        else if (name == L"layer_refine") interp.layer_refine = int(value);
        else if (name == L"layer_gate") interp.layer_gate = int(value);
        else if (name == L"layer_thin") interp.layer_thin = float(value);
        else if (name == L"layer_fit") interp.layer_fit = float(value);
        else if (name == L"layer_attach") interp.layer_attach = float(value);
        else if (name == L"layer_bgslack") interp.layer_bgslack = float(value);
        else if (name == L"layer_vmax") interp.layer_vmax = float(value);
        else if (name == L"cap_fit") interp.cap_fit = float(value);
        else if (name == L"cap_cell") interp.cap_cell = float(value);
        else if (name == L"layer_wmax") interp.layer_wmax = float(value);
        else if (name == L"layer_nbmotion") interp.layer_nbmotion = float(value);
        else if (name == L"layer_inner_colour") interp.layer_inner_colour = float(value);
        else if (name == L"layer_holes") interp.layer_holes = float(value);
        else if (name == L"layer_bgnear") interp.layer_bgnear = float(value);
        else if (name == L"layer_select_gates") interp.layer_select_gates = float(value);
        else if (name == L"layer_ghost") interp.layer_ghost = float(value);
        else if (name == L"layer_bg_flat") interp.layer_bg_flat = float(value);
        else if (name == L"layer_nb_own") interp.layer_nb_own = float(value);
        else if (name == L"layer_still") interp.layer_still = float(value);
        else if (name == L"layer_select_dom") interp.layer_select_dom = float(value);
        else if (name == L"layer_merge_core") interp.layer_merge_core = float(value);
        else if (name == L"layer_hcentre") interp.layer_hcentre = float(value);
        else if (name == L"layer_merge") interp.layer_merge = float(value);
        else if (name == L"layer_refine_edge") interp.layer_refine_edge = float(value);
        else if (name == L"layer_still_pow") interp.layer_still_pow = float(value);
        else if (name == L"layer_still_dx") interp.layer_still_dx = float(value);
        else {
            fwprintf(stderr, L"unknown setting %s\n", name.c_str());
            return 2;
        }
    }
    std::vector<double> totals(method_names.size(), 0.0);
    for (auto &clip : clips) {
        std::vector<Image> frames;
        for (int i = 1;; ++i) {
            wchar_t name[16];
            swprintf(name, 16, L"f%02d.png", i);
            Image img;
            if (!fs::exists(clip / name) || !load_png(wic.Get(), clip / name, img)) break;
            frames.push_back(std::move(img));
        }
        if (frames.size() < size_t(adjacent ? 2 : multiplier + 1)) continue;
        const UINT w = frames[0].w, h = frames[0].h;

        std::string error;
        const fg::Picture place = picture.x1 <= w && picture.y1 <= h ? picture : fg::Picture{};
        if ((interp.width() != w || interp.height() != h || !(interp.picture() == place)) &&
            !interp.create(gpu.device.Get(), w, h, error, place)) {
            fprintf(stderr, "interpolator: %s\n", error.c_str());
            return 1;
        }
        std::vector<ComPtr<ID3D11Texture2D>> tex(frames.size());
        std::vector<ComPtr<ID3D11ShaderResourceView>> srv(frames.size());
        for (size_t i = 0; i < frames.size(); ++i) make_texture(gpu, frames[i], tex[i], srv[i]);

        D3D11_TEXTURE2D_DESC td{};
        tex[0]->GetDesc(&td);
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        ComPtr<ID3D11Texture2D> target, staging;
        ComPtr<ID3D11RenderTargetView> rtv;
        gpu.device->CreateTexture2D(&td, nullptr, &target);
        gpu.device->CreateRenderTargetView(target.Get(), nullptr, &rtv);
        td.BindFlags = 0;
        td.Usage = D3D11_USAGE_STAGING;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        gpu.device->CreateTexture2D(&td, nullptr, &staging);

        wprintf(L"%-12s", clip.filename().c_str());
        for (size_t m = 0; m < method_names.size(); ++m) {
            const std::wstring &method = method_names[m];
            Result r;
            const size_t step = adjacent ? 1 : size_t(multiplier);
            const int between = adjacent ? 1 : multiplier - 1;  // frames made for each pair
            interp.forget_history();
            for (size_t i = 0; i + step < frames.size(); i += step)
              for (int nth = 1; nth <= between; ++nth) {
                const Image &truth = frames[i + (adjacent ? 0 : size_t(nth))];
                const size_t next = i + step;
                Image out;
                out.w = w;
                out.h = h;
                if (method == L"repeat") {
                    out.rgba = frames[i].rgba;
                } else if (method == L"dlssg" || method == L"anr") {
                    const bool nv = method == L"dlssg";
                    std::unique_ptr<NgxEval> &gen = nv ? ngx_dlssg : ngx_anr;
                    std::string ngx_error;
                    if (!gen) {
                        if (!nv && anr_dll.empty()) {
                            fprintf(stderr, "\nanr: give its nvngx_dlssg.dll with --anr-dll (or GLASIR_ANR_DLL)\n");
                            return 1;
                        }
                        gen = std::make_unique<NgxEval>();
                        if (!gen->start(gpu.device.Get(), nv ? fg::NgxFgKind::Nvidia : fg::NgxFgKind::Provider,
                                        nv ? std::wstring() : anr_dll, ngx_error)) {
                            fprintf(stderr, "\n%S: %s\n", method.c_str(), ngx_error.c_str());
                            return 1;
                        }
                    }
                    if (between > gen->max_count()) {
                        fprintf(stderr, "\n%S: makes at most %d frames in between\n", method.c_str(), gen->max_count());
                        return 1;
                    }
                    double ms = 0;
                    bool ok = true;
                    float mv[2] = {}, still[2] = {};
                    if (ngx_global_mv && nth == 1) global_motion(frames[i], frames[next], mv);
                    if (our_mv && nth == 1) {
                        // The interpolator's motion draw between the two, for its field.
                        fg::DrawOptions o;
                        o.method = fg::Method::motion;
                        o.follows = i > 0;
                        interp.draw(gpu.ctx.Get(), srv[i].Get(), srv[next].Get(), rtv.Get(), o);
                        interp.keep_history(gpu.ctx.Get());
                        our_field(gpu, interp, w, h, field);
                        for (float &v : field) v *= our_mv_sign;
                    }
                    const bool given = ngx_global_mv || our_mv;
                    // A clip's first picture starts a run: given once for each frame in between.
                    if (i == 0 && nth == 1)
                        for (int k = 1; k <= between && ok; ++k)
                            ok = gen->generate(frames[0], true, between, k, k == 1, given ? still : nullptr, nullptr, out,
                                               ms, ngx_error);
                    ok = ok && gen->generate(frames[next], false, between, nth, nth == 1, ngx_global_mv ? mv : nullptr,
                                             our_mv ? &field : nullptr, out, ms, ngx_error);
                    if (!ok) {
                        fprintf(stderr, "\n%S: %s\n", method.c_str(), ngx_error.c_str());
                        return 1;
                    }
                    r.ms.push_back(ms);
                } else {
                    fg::DrawOptions o;
                    o.method = method == L"motion" ? fg::Method::motion : fg::Method::blend;
                    o.follows = i > 0;  // each pair starts on the frame the last one ended on
                    if (!adjacent) {
                        o.multiplier = multiplier;
                        o.index = nth;
                        o.t = float(nth) / float(multiplier);
                        o.same_pair = nth > 1;
                    }
                    if (method == L"vfg") {
                        std::string vfg_error;
                        const bool ten_bit = frames[i].bits > 8;
                        if ((!vfg.ready() || vfg.width() != w || vfg.height() != h || !(vfg.picture() == place) ||
                             vfg_ten_bit != ten_bit) &&
                            !vfg.create(gpu.device.Get(), w, h, ten_bit, vfg_runtime, vfg_mode, vfg_auto_cut, vfg_error, place)) {
                            fprintf(stderr, "\nvfg: %s\n", vfg_error.c_str());
                            return 1;
                        }
                        vfg_ten_bit = ten_bit;
                        bool ok = vfg.draw(gpu.ctx.Get(), srv[i].Get(), srv[next].Get(), rtv.Get(), o, vfg_error);
                        r.ms.push_back(timed(gpu, [&] {
                            ok = ok && vfg.draw(gpu.ctx.Get(), srv[i].Get(), srv[next].Get(), rtv.Get(), o, vfg_error);
                        }));
                        if (!ok) {
                            fprintf(stderr, "\nvfg: %s\n", vfg_error.c_str());
                            return 1;
                        }
                    } else {
                        // A few untimed runs first, then the timed one.
                        for (int warm = 0; warm < 3; ++warm)
                            interp.draw(gpu.ctx.Get(), srv[i].Get(), srv[next].Get(), rtv.Get(), o);
                        r.ms.push_back(timed(gpu, [&] {
                            interp.draw(gpu.ctx.Get(), srv[i].Get(), srv[next].Get(), rtv.Get(), o);
                        }));
                    }
                    if (o.method == fg::Method::motion && nth == between) interp.keep_history(gpu.ctx.Get());
                    if (show_stats && o.method == fg::Method::motion && interp.stats_texture()) {
                        D3D11_TEXTURE2D_DESC sd{};
                        interp.stats_texture()->GetDesc(&sd);
                        sd.BindFlags = 0;
                        sd.Usage = D3D11_USAGE_STAGING;
                        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                        ComPtr<ID3D11Texture2D> st;
                        gpu.device->CreateTexture2D(&sd, nullptr, &st);
                        gpu.ctx->CopyResource(st.Get(), interp.stats_texture());
                        D3D11_MAPPED_SUBRESOURCE sm{};
                        gpu.ctx->Map(st.Get(), 0, D3D11_MAP_READ, 0, &sm);
                        const float *v = static_cast<const float *>(sm.pData);
                        wprintf(L" [pair %zu: gain %.3f, unmatched %.3f, of detailed %.3f, detailed %.3f]", i / 2 + 1, v[0], v[1],
                                v[2], v[3]);
                        gpu.ctx->Unmap(st.Get(), 0);
                    }
                    if (show_layers && o.method == fg::Method::motion && interp.layer_texture()) {
                        D3D11_TEXTURE2D_DESC sd{};
                        interp.layer_texture()->GetDesc(&sd);
                        sd.BindFlags = 0;
                        sd.Usage = D3D11_USAGE_STAGING;
                        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                        ComPtr<ID3D11Texture2D> st;
                        gpu.device->CreateTexture2D(&sd, nullptr, &st);
                        gpu.ctx->CopyResource(st.Get(), interp.layer_texture());
                        D3D11_MAPPED_SUBRESOURCE sm{};
                        gpu.ctx->Map(st.Get(), 0, D3D11_MAP_READ, 0, &sm);
                        const float *v = static_cast<const float *>(sm.pData);
                        wprintf(L"\n  [layer %zu: active %.0f dom (%.1f,%.1f) peak2 %.0f other %.0f | root %.0f v (%.1f,%.1f) "
                                L"cells %.0f..%.0f x %.0f..%.0f area %.0f fill %.2f margin %.3f luma %.2f bg (%.1f,%.1f) | alive %.0f f %.3f e %.3f px %.0f | %.0f %.0f %.0f %.0f %.0f %.0f | cells k0 %.0f k1 %.0f bg %.0f fgpx %.0f bgpx %.0f | seedA %.0f candA %.0f seedB %.0f candB %.0f | vcost %.3f at v0 %.3f v0 (%.1f,%.1f) | cands %.0f members %.0f]",
                                i + 1, v[0], v[1], v[2], v[3], v[14], v[4], v[5], v[6], v[7], v[9], v[8], v[10], v[11], v[12],
                                v[13], v[23], v[24], v[25], v[15], v[20], v[21], v[22], v[26], v[27], v[28], v[29], v[30], v[31], v[32], v[33], v[34], v[35], v[36], v[37], v[38], v[39], v[40], v[41], v[42], v[43], v[44], v[46], v[45]);
                        gpu.ctx->Unmap(st.Get(), 0);
                        if (getenv("FG_LAYER_COMPS")) {
                            // Every component in the running (area >= 12): area, box, black cells, mean margin, motion.
                            D3D11_BUFFER_DESC bd{};
                            interp.layer_counters()->GetDesc(&bd);
                            bd.BindFlags = 0;
                            bd.MiscFlags = 0;
                            bd.Usage = D3D11_USAGE_STAGING;
                            bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                            ComPtr<ID3D11Buffer> sb;
                            gpu.device->CreateBuffer(&bd, nullptr, &sb);
                            gpu.ctx->CopyResource(sb.Get(), interp.layer_counters());
                            D3D11_MAPPED_SUBRESOURCE cm{};
                            gpu.ctx->Map(sb.Get(), 0, D3D11_MAP_READ, 0, &cm);
                            const UINT *u = static_cast<const UINT *>(cm.pData);
                            const UINT cells = interp.grid_w() * interp.grid_h();
                            const UINT min_area = std::max(1, atoi(getenv("FG_LAYER_COMPS")));
                            for (UINT c = 0; c < cells; ++c) {
                                const UINT *a = u + size_t(c) * 9;
                                if (a[0] < (min_area > 1 ? min_area : 12u)) continue;
                                const int x0 = int(0xffff - a[1]), y0 = int(0xffff - a[2]), x1 = int(a[3]), y1 = int(a[4]);
                                const float vx = float(int(a[7])) / (16.0f * a[0]) * 2.0f, vy = float(int(a[8])) / (16.0f * a[0]) * 2.0f;
                                const float fill = float(a[0]) / float((x1 - x0 + 1) * (y1 - y0 + 1));
                                wprintf(L"\n    comp %u: area %u cells %d..%d x %d..%d fill %.2f black %u margin %.3f v (%.1f,%.1f)", c, a[0], x0, x1,
                                        y0, y1, fill, a[5], a[6] / 1000.0f / a[0], vx, vy);
                            }
                            gpu.ctx->Unmap(sb.Get(), 0);
                        }
                        if (getenv("FG_LAYER_VCOST")) {
                            // L_REFINE's cost per offset around the cells' mean (every second row and column).
                            D3D11_TEXTURE2D_DESC vd{};
                            interp.layer_vcost()->GetDesc(&vd);
                            vd.BindFlags = 0;
                            vd.Usage = D3D11_USAGE_STAGING;
                            vd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                            ComPtr<ID3D11Texture2D> vt;
                            gpu.device->CreateTexture2D(&vd, nullptr, &vt);
                            gpu.ctx->CopyResource(vt.Get(), interp.layer_vcost());
                            D3D11_MAPPED_SUBRESOURCE vm{};
                            gpu.ctx->Map(vt.Get(), 0, D3D11_MAP_READ, 0, &vm);
                            for (UINT y = 0; y < vd.Height; y += 2) {
                                wprintf(L"\n    vc %+3d:", int(y) - 16);
                                const float *row = reinterpret_cast<const float *>(static_cast<BYTE *>(vm.pData) + y * vm.RowPitch);
                                for (UINT x = 0; x < vd.Width; x += 2) wprintf(L" %3.0f", row[x] * 1000.0f);
                            }
                            gpu.ctx->Unmap(vt.Get(), 0);
                        }
                        if (getenv("FG_LAYER_ARGS")) {
                            D3D11_BUFFER_DESC bd{};
                            interp.layer_args2()->GetDesc(&bd);
                            bd.BindFlags = 0;
                            bd.MiscFlags = 0;
                            bd.Usage = D3D11_USAGE_STAGING;
                            bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                            ComPtr<ID3D11Buffer> sb;
                            gpu.device->CreateBuffer(&bd, nullptr, &sb);
                            gpu.ctx->CopyResource(sb.Get(), interp.layer_args2());
                            gpu.ctx->Map(sb.Get(), 0, D3D11_MAP_READ, 0, &sm);
                            const UINT *u = static_cast<const UINT *>(sm.pData);
                            wprintf(L" args");
                            for (int k = 0; k < 12; ++k) wprintf(L" %u", u[k]);
                            gpu.ctx->Unmap(sb.Get(), 0);
                        }
                    }
                    gpu.ctx->CopyResource(staging.Get(), target.Get());
                    D3D11_MAPPED_SUBRESOURCE map{};
                    gpu.ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &map);
                    out.rgba.resize(size_t(w) * h * 4);
                    for (UINT y = 0; y < h; ++y)
                        memcpy(out.rgba.data() + size_t(y) * w * 4, static_cast<BYTE *>(map.pData) + size_t(y) * map.RowPitch,
                               size_t(w) * 8);
                    gpu.ctx->Unmap(staging.Get(), 0);
                }
                const double p = psnr(out, truth);
                if (std::isinf(p))
                    r.any_inf = true;
                else
                    r.psnr_sum += p, ++r.psnr_n;
                if (!out_dir.empty()) {
                    // The first pair as <clip>_<method>.png, the others with their number.
                    std::wstring name = clip.filename().wstring() + L"_" + method;
                    if (adjacent)
                        name += L"_adj" + std::to_wstring(i + 1) + std::to_wstring(i + 2);
                    else if (i > 0)
                        name += L"_" + std::to_wstring(i / step + 1);
                    if (between > 1) name += L"_" + std::to_wstring(nth) + L"of" + std::to_wstring(multiplier);
                    save_png(wic.Get(), fs::path(out_dir) / (name + L".png"), out);
                }
              }
            const double avg = r.psnr_n ? r.psnr_sum / r.psnr_n : INFINITY;
            totals[m] += std::isinf(avg) ? 99.0 : avg;
            std::sort(r.ms.begin(), r.ms.end());
            const double ms = r.ms.empty() ? 0.0 : r.ms[r.ms.size() / 2];
            wprintf(L"  %10.2f dB %8.3f", avg, ms);
        }
        wprintf(L"\n");
        if (profile) {
            // Each stage of one motion draw, from a timestamp after each.
            std::vector<ComPtr<ID3D11Query>> marks;
            std::vector<std::string> names;
            D3D11_QUERY_DESC tq{D3D11_QUERY_TIMESTAMP, 0};
            interp.on_stage = [&](const char *name) {
                ComPtr<ID3D11Query> q;
                gpu.device->CreateQuery(&tq, &q);
                gpu.ctx->End(q.Get());
                marks.push_back(q);
                names.push_back(name);
            };
            fg::DrawOptions o;
            gpu.ctx->Begin(gpu.disjoint.Get());
            gpu.ctx->End(gpu.start.Get());
            interp.draw(gpu.ctx.Get(), srv[0].Get(), srv[2].Get(), rtv.Get(), o);
            gpu.ctx->End(gpu.disjoint.Get());
            interp.on_stage = nullptr;
            D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{};
            while (gpu.ctx->GetData(gpu.disjoint.Get(), &dj, sizeof(dj), 0) == S_FALSE) YieldProcessor();
            UINT64 prev = 0;
            while (gpu.ctx->GetData(gpu.start.Get(), &prev, sizeof(prev), 0) == S_FALSE) YieldProcessor();
            wprintf(L"%-12s", L"");
            for (size_t i = 0; i < marks.size(); ++i) {
                UINT64 stamp = 0;
                while (gpu.ctx->GetData(marks[i].Get(), &stamp, sizeof(stamp), 0) == S_FALSE) YieldProcessor();
                wprintf(L"  %S %.3f", names[i].c_str(), double(stamp - prev) * 1000.0 / double(dj.Frequency));
                prev = stamp;
            }
            wprintf(L"\n");
        }
    }
    {
        ComPtr<ID3D11InfoQueue> iq;
        if (dev_flags && SUCCEEDED(gpu.device.As(&iq))) {
            const UINT64 nm = iq->GetNumStoredMessages();
            for (UINT64 k = 0; k < nm && k < 20; ++k) {
                SIZE_T len = 0;
                iq->GetMessage(k, nullptr, &len);
                std::vector<char> buf(len);
                auto *m = reinterpret_cast<D3D11_MESSAGE *>(buf.data());
                if (SUCCEEDED(iq->GetMessage(k, m, &len))) printf("D3D: %.*s\n", int(m->DescriptionByteLength), m->pDescription);
            }
        }
    }
    wprintf(L"%-12s", L"mean");
    for (size_t m = 0; m < method_names.size(); ++m) wprintf(L"  %10.2f dB %8s", totals[m] / std::max<size_t>(1, clips.size()), L"");
    wprintf(L"\n");
    return 0;
}
