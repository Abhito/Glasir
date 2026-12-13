// SPDX-License-Identifier: MIT
#include "fg_interp_stage.h"

#include <algorithm>

#include "d3d12_util.h"
#include "fg_interp.h"  // src/framegen (MPL-2.0), used as it is
#include "log.h"

namespace glasir::native {

FgInterpStage::FgInterpStage() : interp_(std::make_unique<fg::Interpolator>()) {}

FgInterpStage::~FgInterpStage() {
    release();
    island_.destroy();
}

bool FgInterpStage::init(ID3D12Device *device, std::string &why) {
    ok_ = island_.create(device, why);
    failure_ = ok_ ? std::string() : why;
    return ok_;
}

void FgInterpStage::release() {
    interp_->release();
    for (auto &v : views_) v.Reset();
    for (auto &t : targets_) t.Reset();
    for (auto &p : pictures_) p.reset();
    for (auto &o : outputs_) o.reset();
    out_state_[0] = out_state_[1] = D3D12_RESOURCE_STATE_COMMON;
    w_ = h_ = 0;
    failed_w_ = failed_h_ = 0;
    kept_ = 0;
    if (island_.context()) island_.context()->ClearState();
}

void FgInterpStage::set_fast(bool fast) {
    fast_ = fast;
    apply_quality();
}

void FgInterpStage::apply_quality() {
    // As the add-on (glasir_framegen.cpp): quality = fast compares the 2x2
    // cells around each pixel, on the pixel alone.
    interp_->warp_ring = fast_ ? 2 : 3;
    interp_->warp_taps = fast_ ? 1 : 5;
    interp_->soft_temp = fast_ ? 0.02f : 0.04f;
    // EdgeRules, StillHud on and HistorySearch off: fg_interp.h's own defaults.
}

bool FgInterpStage::make(UINT w, UINT h, DXGI_FORMAT format) {
    release();
    std::string error;
    bool ok = true;
    for (int i = 0; ok && i < 2; ++i) {
        ok = island_.share(w, h, format, pictures_[i], error) && island_.share(w, h, format, outputs_[i], error);
        if (ok) ok = SUCCEEDED(island_.device()->CreateShaderResourceView(pictures_[i].t11.Get(), nullptr, &views_[i]));
        if (ok) ok = SUCCEEDED(island_.device()->CreateRenderTargetView(outputs_[i].t11.Get(), nullptr, &targets_[i]));
    }
    if (ok) ok = interp_->create(island_.device(), w, h, error);
    if (!ok) {
        log(L"native: frame generation could not start at {}x{} ({}); frames are shown as they come", w, h,
            widen(error));
        release();
        failed_w_ = w;
        failed_h_ = h;
        return false;
    }
    apply_quality();
    w_ = w;
    h_ = h;
    format_ = format;
    log(L"native: frame generation (fg_interp on the Direct3D 11 island) at {}x{}", w, h);
    return true;
}

FrameDesc FgInterpStage::record(const StageFrame &f) {
    if (!active() || !f.input) return f.input;
    if (f.input.width != w_ || f.input.height != h_ || f.input.format != format_) {
        if (f.input.width == failed_w_ && f.input.height == failed_h_) return f.input;
        f.gpu->submit();
        // The textures it replaces may be in use: everything before is let finish.
        const UINT64 v = f.gpu->next_fence_value() - 1;
        if (f.gpu->fence()->GetCompletedValue() < v) {
            HANDLE e = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            f.gpu->fence()->SetEventOnCompletion(v, e);
            WaitForSingleObject(e, 2000);
            CloseHandle(e);
        }
        if (!make(f.input.width, f.input.height, f.input.format)) return f.input;
    }
    encoding_ = f.input.encoding;
    ID3D12GraphicsCommandList *l = f.gpu->list();
    const int slot = kept_ == 0 ? newest_ : newest_ ^ 1;
    ID3D12Resource *dst = pictures_[slot].r12.Get();
    d3d12::barrier(l, f.input.resource, kReadState, D3D12_RESOURCE_STATE_COPY_SOURCE);
    d3d12::barrier(l, dst, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
    l->CopyResource(dst, f.input.resource);
    d3d12::barrier(l, dst, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
    d3d12::barrier(l, f.input.resource, D3D12_RESOURCE_STATE_COPY_SOURCE, kReadState);
    newest_ = slot;
    kept_ = std::min(kept_ + 1, 2);
    return f.input;
}

bool FgInterpStage::generate(Gpu &gpu, float t, int index, int multiplier, FrameDesc &out) {
    if (!ready()) return false;
    const int k = out_next_;
    out_next_ ^= 1;
    ID3D12Resource *target = outputs_[k].r12.Get();
    if (out_state_[k] != D3D12_RESOURCE_STATE_COMMON) {
        d3d12::barrier(gpu.list(), target, out_state_[k], D3D12_RESOURCE_STATE_COMMON);
        out_state_[k] = D3D12_RESOURCE_STATE_COMMON;
    }
    gpu.submit();  // everything the island reads or overwrites is in the queue before the hand-over
    const UINT64 go = island_.hand_over(gpu.direct_queue());
    island_.island_wait(go);
    fg::DrawOptions o;
    o.method = fg::Method::motion;
    o.t = t;
    o.index = index;
    o.multiplier = multiplier;
    o.same_pair = index > 1;
    island_.time_begin();
    interp_->draw(island_.context(), views_[newest_ ^ 1].Get(), views_[newest_].Get(), targets_[k].Get(), o);
    island_.time_end();
    const UINT64 done = island_.island_done();
    gpu.wait(island_.from_fence(), done);
    d3d12::barrier(gpu.list(), target, D3D12_RESOURCE_STATE_COMMON, kReadState);
    out_state_[k] = kReadState;
    out.resource = target;
    out.width = w_;
    out.height = h_;
    out.format = format_;
    out.encoding = encoding_;
    out.shared = outputs_[k].handle;
    return true;
}

}  // namespace glasir::native
