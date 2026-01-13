// easy_viewer_media.cpp
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN

#include "easy_viewer_internal.h"

#include <d3d11_1.h>
#include <d3d11_4.h>
#include <dxgi1_6.h>

#include <algorithm>
#include <array>
#include <cassert>
#include <cstring>
#include <memory>
#include <utility>

#include "easy_viewer.h"

#pragma comment(lib, "User32.lib")
#pragma comment(lib, "Gdi32.lib")
#pragma comment(lib, "Shcore.lib")
#pragma comment(lib, "Ws2_32.lib")

#pragma comment(lib, "avcodec.lib")
#pragma comment(lib, "avdevice.lib")
#pragma comment(lib, "avfilter.lib")
#pragma comment(lib, "avformat.lib")
#pragma comment(lib, "avutil.lib")
#pragma comment(lib, "swresample.lib")
#pragma comment(lib, "swscale.lib")

#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "evr.lib")
#pragma comment(lib, "mf.lib")
#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "propsys.lib")
#pragma comment(lib, "wmcodecdspuuid.lib")
#pragma comment(lib, "strmiids.lib")

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "dxva2.lib")

namespace easy_viewer_internal {

    namespace {

        // Single-key keyed mutex:
        // both producer and consumer acquire/release with the same key.
        // "Frame ready" is signaled via seq/latest_index atomics.
        constexpr UINT64 kKeyMutex = 0;

        constexpr int kBufferCount = 6;  // ring size (latency vs contention)

        inline bool IsAcquireTimeout(HRESULT hr) {
            return hr == WAIT_TIMEOUT || hr == DXGI_ERROR_WAIT_TIMEOUT;
        }

        inline bool IsAcquireAbandoned(HRESULT hr) {
            return hr == WAIT_ABANDONED;
        }

        inline bool IsAcquireOk(HRESULT hr) {
            return hr == S_OK;
        }

        inline void FlushGuiDevice(ID3D11Device* gui_device) {
            if (!gui_device) return;
            ComPtr<ID3D11DeviceContext> ctx;
            gui_device->GetImmediateContext(ctx.GetAddressOf());
            if (ctx) ctx->Flush();
        }

        std::string FfErrToString(int err) {
            char buf[AV_ERROR_MAX_STRING_SIZE] = { 0 };
            av_strerror(err, buf, sizeof(buf));
            return std::string(buf);
        }

        AVCodecID ToAvCodecId(CodecId id) {
            switch (id) {
            case CodecId::kH264: return AV_CODEC_ID_H264;
            case CodecId::kHevc: return AV_CODEC_ID_HEVC;
            case CodecId::kVp9:  return AV_CODEC_ID_VP9;
            default:             return AV_CODEC_ID_NONE;
            }
        }

        // RAII for writer-side keyed mutex (single-key):
        // acquire(0) -> release(0)
        class ScopedWriterKeyedMutex final {
        public:
            ScopedWriterKeyedMutex() = default;
            ScopedWriterKeyedMutex(const ScopedWriterKeyedMutex&) = delete;
            ScopedWriterKeyedMutex& operator=(const ScopedWriterKeyedMutex&) = delete;
            ~ScopedWriterKeyedMutex() { Release(); }

            bool TryAcquire(IDXGIKeyedMutex* mtx) {
                Release();
                if (!mtx) return false;

                HRESULT hr = mtx->AcquireSync(kKeyMutex, 0);
                if (IsAcquireOk(hr)) {
                    mutex_ = mtx;
                    acquired_ = true;
                    return true;
                }
                if (IsAcquireTimeout(hr)) return false;

                if (IsAcquireAbandoned(hr)) {
                    // По докам: abandoned => желательно пересоздать shared resource/mutex.
                    return false;
                }
                return false;
            }

            void Release() {
                if (!acquired_ || !mutex_) return;
                mutex_->ReleaseSync(kKeyMutex);
                mutex_.Reset();
                acquired_ = false;
            }

        private:
            ComPtr<IDXGIKeyedMutex> mutex_;
            bool acquired_ = false;
        };

    }  // namespace

    // ============================================================================
    // D3D11ImGuiRenderTarget (MEDIA device + shared handles to GUI device)
    // ============================================================================

    struct D3D11ImGuiRenderTarget::SharedBuffer final {
        SharedBuffer() = default;
        SharedBuffer(const SharedBuffer&) = delete;
        SharedBuffer& operator=(const SharedBuffer&) = delete;

        ~SharedBuffer() {
            if (close_handle && shared_handle) {
                ::CloseHandle(shared_handle);
                shared_handle = nullptr;
            }
        }

        // VP output view on SHARED texture (MEDIA device)
        ComPtr<ID3D11VideoProcessorOutputView> vp_out_view;

        // SHARED texture (MEDIA device) — shared + keyed mutex
        ComPtr<ID3D11Texture2D> media_shared_tex;
        ComPtr<IDXGIKeyedMutex> media_km;

        // Shared handle (only close if created via CreateSharedHandle)
        HANDLE shared_handle = nullptr;
        bool close_handle = false;

        // Consumer (GUI device)
        ComPtr<ID3D11Texture2D> gui_tex;
        ComPtr<IDXGIKeyedMutex> gui_km;
        ComPtr<ID3D11ShaderResourceView> gui_srv;
    };

    struct D3D11ImGuiRenderTarget::SharedSet final {
        int width = 0;
        int height = 0;

        std::array<SharedBuffer, kBufferCount> buffers;

        // Monotonic frame sequence per buffer.
        // Producer sets AFTER releasing keyed mutex.
        std::array<std::atomic<std::uint64_t>, kBufferCount> seq{};

        // Producer hints.
        std::atomic<int> latest_index{ -1 };
        std::atomic<std::uint64_t> latest_seq{ 0 };

        // Producer-only
        std::uint64_t next_seq = 1;
        int write_index = 0;
    };

    D3D11ImGuiRenderTarget::D3D11ImGuiRenderTarget(FrameGeom* frame_geom,
        PerfAgg* perf,
        std::atomic<std::uint64_t>* frames_presented)
        : frame_geom_(frame_geom),
        perf_(perf),
        frames_presented_(frames_presented) {}

    D3D11ImGuiRenderTarget::~D3D11ImGuiRenderTarget() {
        Shutdown();
    }

    bool D3D11ImGuiRenderTarget::Init(ID3D11Device* gui_dev, ID3D11DeviceContext* gui_ctx) {
        if (!gui_dev) return false;
        if (!frame_geom_ || !perf_ || !frames_presented_) return false;

        Shutdown();
        shutting_down_.store(false, std::memory_order_release);

        gui_device_ = gui_dev;
        gui_device_.As(&gui_device1_);

        // Cache GUI context (for Flush before releasing keyed mutex).
        gui_context_.Reset();
        if (gui_ctx) {
            gui_context_ = gui_ctx; // AddRef
        }
        else {
            gui_device_->GetImmediateContext(gui_context_.GetAddressOf());
        }

        // Create MEDIA device on the same adapter as GUI device.
        ComPtr<IDXGIDevice> dxgi_dev;
        HRESULT hr = gui_device_.As(&dxgi_dev);
        if (FAILED(hr) || !dxgi_dev) {
            EV_LOGE("GUI device has no IDXGIDevice");
            Shutdown();
            return false;
        }

        ComPtr<IDXGIAdapter> adapter;
        hr = dxgi_dev->GetAdapter(adapter.GetAddressOf());
        if (FAILED(hr) || !adapter) {
            EV_LOGE("Failed to get adapter from GUI device");
            Shutdown();
            return false;
        }

        UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;

        static const D3D_FEATURE_LEVEL kLevels1[] = {
            D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
            D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0,
        };
        static const D3D_FEATURE_LEVEL kLevels2[] = {
            D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0,
        };

        D3D_FEATURE_LEVEL out_level = D3D_FEATURE_LEVEL_11_0;

        hr = D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags,
            kLevels1, static_cast<UINT>(std::size(kLevels1)),
            D3D11_SDK_VERSION, media_device_.GetAddressOf(), &out_level,
            media_context_.GetAddressOf());
        if (hr == E_INVALIDARG) {
            hr = D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags,
                kLevels2, static_cast<UINT>(std::size(kLevels2)),
                D3D11_SDK_VERSION, media_device_.GetAddressOf(), &out_level,
                media_context_.GetAddressOf());
        }

        if (FAILED(hr) || !media_device_ || !media_context_) {
            EV_LOGE("Failed to create MEDIA D3D11 device/context hr=0x%08X", (unsigned)hr);
            Shutdown();
            return false;
        }

        // Enable internal multithread protection for safety with decoder/hwcontext usage.
        ComPtr<ID3D11Multithread> mt;
        if (SUCCEEDED(media_context_.As(&mt)) && mt) {
            mt->SetMultithreadProtected(TRUE);
        }

        media_device_.As(&video_device_);
        media_context_.As(&video_context_);
        if (!video_device_ || !video_context_) {
            EV_LOGE("ID3D11Video{Device,Context} unavailable on MEDIA device");
            Shutdown();
            return false;
        }

        return true;
    }

    void D3D11ImGuiRenderTarget::WaitForInFlight() {
        for (;;) {
            const int n = in_flight_.load(std::memory_order_acquire);
            if (n <= 0) break;
            std::this_thread::yield();
        }
    }

    void D3D11ImGuiRenderTarget::Shutdown() {
        if (shutting_down_.exchange(true, std::memory_order_acq_rel)) {
            // Already shutting down.
        }

        WaitForInFlight();

        // Release GUI lock if held.
        if (locked_gui_km_) {
            if (gui_context_) gui_context_->Flush();
            else FlushGuiDevice(gui_device_.Get());
            locked_gui_km_->ReleaseSync(kKeyMutex);
            locked_gui_km_.Reset();
        }
        locked_set_.reset();
        locked_index_ = -1;

        ClearInputViewCache();

        // Drop shared set.
        std::atomic_store(&shared_set_, std::shared_ptr<SharedSet>{});

        vp_enum_.Reset();
        vp_.Reset();
        video_device_.Reset();
        video_context_.Reset();

        media_context_.Reset();
        media_device_.Reset();

        gui_context_.Reset();
        gui_device1_.Reset();
        gui_device_.Reset();

        vp_in_w_ = vp_in_h_ = vp_out_w_ = vp_out_h_ = 0;
    }

    ID3D11Device* D3D11ImGuiRenderTarget::Device() const {
        return media_device_.Get();  // decoder uses MEDIA device
    }

    ID3D11DeviceContext* D3D11ImGuiRenderTarget::Context() const {
        return media_context_.Get();  // decoder uses MEDIA context
    }

    bool D3D11ImGuiRenderTarget::CreateSharedSetInternal(int w, int h, bool use_nt_handle,
        std::shared_ptr<SharedSet>* out_set) {
        if (!out_set) return false;
        out_set->reset();

        if (!gui_device_ || !media_device_) return false;
        if (w <= 0 || h <= 0) return false;

        auto set = std::make_shared<SharedSet>();
        set->width = w;
        set->height = h;
        set->latest_index.store(-1, std::memory_order_relaxed);
        set->latest_seq.store(0, std::memory_order_relaxed);
        set->next_seq = 1;
        set->write_index = 0;
        for (auto& a : set->seq) a.store(0, std::memory_order_relaxed);

        if (use_nt_handle && !gui_device1_) {
            use_nt_handle = false;
        }

        // Shared texture (keyed mutex), also used as VP output.
        D3D11_TEXTURE2D_DESC td_sh{};
        td_sh.Width = static_cast<UINT>(w);
        td_sh.Height = static_cast<UINT>(h);
        td_sh.MipLevels = 1;
        td_sh.ArraySize = 1;
        td_sh.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td_sh.SampleDesc.Count = 1;
        td_sh.SampleDesc.Quality = 0;
        td_sh.Usage = D3D11_USAGE_DEFAULT;
        td_sh.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        td_sh.CPUAccessFlags = 0;
        td_sh.MiscFlags = use_nt_handle
            ? (D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX)
            : (D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX);

        for (int i = 0; i < kBufferCount; ++i) {
            SharedBuffer& b = set->buffers[i];

            HRESULT hr = media_device_->CreateTexture2D(&td_sh, nullptr, b.media_shared_tex.GetAddressOf());
            if (FAILED(hr) || !b.media_shared_tex) {
                EV_LOGE("CreateTexture2D(media_shared_tex) failed hr=0x%08X", (unsigned)hr);
                return false;
            }

            b.media_shared_tex.As(&b.media_km);
            if (!b.media_km) {
                EV_LOGE("IDXGIKeyedMutex missing on media_shared_tex");
                return false;
            }

            // Create/open shared handle -> GUI texture
            if (use_nt_handle) {
                ComPtr<IDXGIResource1> res1;
                b.media_shared_tex.As(&res1);
                if (!res1) {
                    EV_LOGE("IDXGIResource1 missing for NTHANDLE path");
                    return false;
                }

                hr = res1->CreateSharedHandle(nullptr,
                    DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
                    nullptr, &b.shared_handle);
                if (FAILED(hr) || !b.shared_handle) {
                    EV_LOGE("CreateSharedHandle failed hr=0x%08X", (unsigned)hr);
                    return false;
                }
                b.close_handle = true;

                hr = gui_device1_->OpenSharedResource1(b.shared_handle, IID_PPV_ARGS(b.gui_tex.GetAddressOf()));
                if (FAILED(hr) || !b.gui_tex) {
                    EV_LOGE("OpenSharedResource1 failed hr=0x%08X", (unsigned)hr);
                    return false;
                }
            }
            else {
                ComPtr<IDXGIResource> res;
                b.media_shared_tex.As(&res);
                if (!res) {
                    EV_LOGE("IDXGIResource missing for legacy shared handle path");
                    return false;
                }

                HANDLE hnd = nullptr;
                hr = res->GetSharedHandle(&hnd);
                if (FAILED(hr) || !hnd) {
                    EV_LOGE("GetSharedHandle failed hr=0x%08X", (unsigned)hr);
                    return false;
                }

                b.shared_handle = hnd;
                b.close_handle = false; // legacy handle ownership is not guaranteed -> do NOT CloseHandle

                hr = gui_device_->OpenSharedResource(b.shared_handle, IID_PPV_ARGS(b.gui_tex.GetAddressOf()));
                if (FAILED(hr) || !b.gui_tex) {
                    EV_LOGE("OpenSharedResource failed hr=0x%08X", (unsigned)hr);
                    return false;
                }
            }

            b.gui_tex.As(&b.gui_km);
            if (!b.gui_km) {
                EV_LOGE("IDXGIKeyedMutex missing on GUI opened texture");
                return false;
            }

            D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
            sd.Format = td_sh.Format;
            sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            sd.Texture2D.MostDetailedMip = 0;
            sd.Texture2D.MipLevels = 1;

            hr = gui_device_->CreateShaderResourceView(b.gui_tex.Get(), &sd, b.gui_srv.GetAddressOf());
            if (FAILED(hr) || !b.gui_srv) {
                EV_LOGE("CreateShaderResourceView(gui) failed hr=0x%08X", (unsigned)hr);
                return false;
            }
        }

        *out_set = std::move(set);
        return true;
    }

    bool D3D11ImGuiRenderTarget::EnsureSharedSet(int w, int h) {
        if (w <= 0 || h <= 0) return false;
        if (!gui_device_ || !media_device_) return false;

        std::shared_ptr<SharedSet> cur = std::atomic_load(&shared_set_);
        if (cur && cur->width == w && cur->height == h && cur->buffers[0].gui_srv) {
            return true;
        }

        // Try NT-handle path first, fallback to legacy.
        std::shared_ptr<SharedSet> next;
        bool ok = CreateSharedSetInternal(w, h, /*use_nt_handle=*/true, &next);
        if (!ok) {
            EV_LOGW("NTHANDLE shared textures failed -> fallback to legacy shared handle");
            ok = CreateSharedSetInternal(w, h, /*use_nt_handle=*/false, &next);
        }
        if (!ok || !next) return false;

        std::atomic_store(&shared_set_, next);
        return true;
    }

    void D3D11ImGuiRenderTarget::EnsureVideoProcessor(int src_w, int src_h, int out_w, int out_h) {
        if (!video_device_ || !video_context_) return;

        const UINT o_w = static_cast<UINT>(out_w);
        const UINT o_h = static_cast<UINT>(out_h);

        if (vp_enum_ && vp_ &&
            vp_in_w_ == static_cast<UINT>(src_w) &&
            vp_in_h_ == static_cast<UINT>(src_h) &&
            vp_out_w_ == o_w &&
            vp_out_h_ == o_h) {
            return;
        }

        vp_enum_.Reset();
        vp_.Reset();

        D3D11_VIDEO_PROCESSOR_CONTENT_DESC desc{};
        desc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        desc.InputWidth = src_w;
        desc.InputHeight = src_h;
        desc.OutputWidth = o_w;
        desc.OutputHeight = o_h;
        desc.Usage = D3D11_VIDEO_USAGE_OPTIMAL_SPEED;

        if (FAILED(video_device_->CreateVideoProcessorEnumerator(&desc, vp_enum_.GetAddressOf()))) {
            EV_LOGW("CreateVideoProcessorEnumerator failed");
            return;
        }
        if (FAILED(video_device_->CreateVideoProcessor(vp_enum_.Get(), 0, vp_.GetAddressOf()))) {
            EV_LOGW("CreateVideoProcessor failed");
            vp_enum_.Reset();
            return;
        }

        // Output views depend on enumerator -> drop cache.
        std::shared_ptr<SharedSet> set = std::atomic_load(&shared_set_);
        if (set) {
            for (auto& b : set->buffers) {
                b.vp_out_view.Reset();
            }
        }

        // Input views depend on enumerator as well.
        ClearInputViewCache();

        vp_in_w_ = static_cast<UINT>(src_w);
        vp_in_h_ = static_cast<UINT>(src_h);
        vp_out_w_ = o_w;
        vp_out_h_ = o_h;
    }

    void D3D11ImGuiRenderTarget::ClearInputViewCache() {
        cached_in_tex_.Reset();
        cached_in_enum_.Reset();
        cached_in_views_.clear();
        cached_in_array_size_ = 0;
    }

    bool D3D11ImGuiRenderTarget::EnsureInputViewCache(ID3D11Texture2D* tex, UINT array_size) {
        if (!tex || array_size == 0) return false;
        if (!video_device_ || !vp_enum_) return false;

        if (cached_in_tex_.Get() == tex &&
            cached_in_enum_.Get() == vp_enum_.Get() &&
            cached_in_array_size_ == array_size &&
            cached_in_views_.size() == array_size) {
            return true;
        }

        ClearInputViewCache();
        cached_in_tex_ = tex;
        cached_in_enum_ = vp_enum_;
        cached_in_array_size_ = array_size;
        cached_in_views_.resize(array_size);

        for (UINT slice = 0; slice < array_size; ++slice) {
            D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd{};
            ivd.FourCC = 0;
            ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
            ivd.Texture2D.MipSlice = 0;
            ivd.Texture2D.ArraySlice = slice;

            HRESULT hr = video_device_->CreateVideoProcessorInputView(
                tex, vp_enum_.Get(), &ivd, cached_in_views_[slice].ReleaseAndGetAddressOf());
            if (FAILED(hr) || !cached_in_views_[slice]) {
                EV_LOGW("CreateVideoProcessorInputView(cache) failed hr=0x%08X slice=%u",
                    (unsigned)hr, (unsigned)slice);
                ClearInputViewCache();
                return false;
            }
        }

        return true;
    }

    void D3D11ImGuiRenderTarget::PresentD3D11Frame(ID3D11Texture2D* tex,
        UINT array_slice,
        int src_w,
        int src_h) {
        CallGuard guard(this);
        if (!guard.ok()) return;

        if (!tex || src_w <= 0 || src_h <= 0) return;

        D3D11_TEXTURE2D_DESC in_desc{};
        tex->GetDesc(&in_desc);

        if (in_desc.ArraySize == 0) return;
        if (array_slice >= in_desc.ArraySize) return;

        // Ensure shared output set (based on presented frame size).
        if (!EnsureSharedSet(src_w, src_h)) return;

        std::shared_ptr<SharedSet> set = std::atomic_load(&shared_set_);
        if (!set) return;

        // (BUGFIX) Ensure VP first (creates vp_enum_), THEN ensure cached input views.
        EnsureVideoProcessor((int)in_desc.Width, (int)in_desc.Height, set->width, set->height);
        if (!vp_enum_ || !vp_) return;

        if (!EnsureInputViewCache(tex, in_desc.ArraySize)) return;

        int chosen = -1;
        ScopedWriterKeyedMutex writer_lock;

        for (int attempt = 0; attempt < kBufferCount; ++attempt) {
            const int idx = (set->write_index + attempt) % kBufferCount;
            SharedBuffer& dst = set->buffers[idx];
            if (writer_lock.TryAcquire(dst.media_km.Get())) {
                chosen = idx;
                set->write_index = (idx + 1) % kBufferCount;
                break;
            }
        }

        if (chosen < 0) {
            // All buffers busy. Drop frame.
            return;
        }

        const auto tp0 = Clock::now();
        SharedBuffer& dst = set->buffers[chosen];

        if (!dst.vp_out_view) {
            D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd{};
            ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
            ovd.Texture2D.MipSlice = 0;

            HRESULT hr = video_device_->CreateVideoProcessorOutputView(
                dst.media_shared_tex.Get(), vp_enum_.Get(), &ovd, dst.vp_out_view.GetAddressOf());

            if (FAILED(hr) || !dst.vp_out_view) {
                EV_LOGW("CreateVideoProcessorOutputView(media_shared_tex) hr=0x%08X", (unsigned)hr);
                return;
            }
        }

        auto blt_once = [&](HRESULT* out_hr) -> bool {
            if (out_hr) *out_hr = E_FAIL;

            if (array_slice >= cached_in_views_.size()) {
                if (out_hr) *out_hr = E_INVALIDARG;
                return false;
            }

            ID3D11VideoProcessorInputView* in_view = cached_in_views_[array_slice].Get();
            if (!in_view) {
                if (out_hr) *out_hr = E_FAIL;
                return false;
            }

            const int src_rect_w = std::min<int>(src_w, (int)in_desc.Width);
            const int src_rect_h = std::min<int>(src_h, (int)in_desc.Height);

            RECT src_rect{ 0, 0, src_rect_w, src_rect_h };
            RECT dst_rect{ 0, 0, set->width, set->height };

            D3D11_VIDEO_PROCESSOR_STREAM stream{};
            stream.Enable = TRUE;
            stream.pInputSurface = in_view;

            video_context_->VideoProcessorSetStreamSourceRect(vp_.Get(), 0, TRUE, &src_rect);
            video_context_->VideoProcessorSetStreamDestRect(vp_.Get(), 0, TRUE, &dst_rect);
            video_context_->VideoProcessorSetOutputTargetRect(vp_.Get(), TRUE, &dst_rect);
            video_context_->VideoProcessorSetStreamFrameFormat(vp_.Get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);

            const auto t0 = Clock::now();
            HRESULT hr = video_context_->VideoProcessorBlt(vp_.Get(), dst.vp_out_view.Get(), 0, 1, &stream);
            const auto t1 = Clock::now();

            perf_->ns_vp.fetch_add(NsFrom(t1 - t0), std::memory_order_relaxed);
            perf_->cnt_vp.fetch_add(1, std::memory_order_relaxed);

            if (out_hr) *out_hr = hr;
            return SUCCEEDED(hr);
            };

        HRESULT hr_blt = S_OK;
        if (!blt_once(&hr_blt)) {
            if (hr_blt == E_INVALIDARG) {
                vp_enum_.Reset();
                vp_.Reset();
                ClearInputViewCache();

                // Drop cached output views too.
                std::shared_ptr<SharedSet> cur = std::atomic_load(&shared_set_);
                if (cur) {
                    for (auto& b : cur->buffers) b.vp_out_view.Reset();
                }
                dst.vp_out_view.Reset();

                EnsureVideoProcessor((int)in_desc.Width, (int)in_desc.Height, set->width, set->height);
                if (!vp_enum_ || !vp_) return;

                if (!EnsureInputViewCache(tex, in_desc.ArraySize)) return;

                {
                    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd{};
                    ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
                    ovd.Texture2D.MipSlice = 0;

                    HRESULT hr = video_device_->CreateVideoProcessorOutputView(
                        dst.media_shared_tex.Get(), vp_enum_.Get(), &ovd, dst.vp_out_view.GetAddressOf());
                    if (FAILED(hr) || !dst.vp_out_view) {
                        EV_LOGW("CreateVideoProcessorOutputView(retry) hr=0x%08X", (unsigned)hr);
                        return;
                    }
                }

                if (!blt_once(&hr_blt)) {
                    static std::uint64_t s_fail = 0;
                    ++s_fail;
                    if ((s_fail % 120) == 1) {
                        EV_LOGW("VideoProcessorBlt FAILED (retry too) hr=0x%08X in=%ux%u out=%dx%d slice=%u",
                            (unsigned)hr_blt, (unsigned)in_desc.Width, (unsigned)in_desc.Height,
                            set->width, set->height, (unsigned)array_slice);
                    }
                    return;
                }
            }
            else {
                static std::uint64_t s_fail = 0;
                ++s_fail;
                if ((s_fail % 120) == 1) {
                    EV_LOGW("VideoProcessorBlt FAILED hr=0x%08X", (unsigned)hr_blt);
                }
                return;
            }
        }

        // Ensure VP output is submitted before releasing mutex.
        media_context_->Flush();

        // Release mutex first, then publish seq/index.
        writer_lock.Release();

        const std::uint64_t seq = set->next_seq++;
        set->seq[chosen].store(seq, std::memory_order_release);
        set->latest_seq.store(seq, std::memory_order_release);
        set->latest_index.store(chosen, std::memory_order_release);

        {
            std::lock_guard<std::mutex> lk(frame_geom_->mutex);
            frame_geom_->width = src_w;
            frame_geom_->height = src_h;
        }

        const auto tp1 = Clock::now();
        perf_->ns_present.fetch_add(NsFrom(tp1 - tp0), std::memory_order_relaxed);
        perf_->cnt_present.fetch_add(1, std::memory_order_relaxed);

        frames_presented_->fetch_add(1, std::memory_order_relaxed);
    }

    void D3D11ImGuiRenderTarget::PresentSW_BGRA(const std::uint8_t* bgra, int w, int h) {
        CallGuard guard(this);
        if (!guard.ok()) return;

        if (!bgra || w <= 0 || h <= 0) return;
        if (!EnsureSharedSet(w, h)) return;

        std::shared_ptr<SharedSet> set = std::atomic_load(&shared_set_);
        if (!set) return;

        int chosen = -1;
        ScopedWriterKeyedMutex writer_lock;

        for (int attempt = 0; attempt < kBufferCount; ++attempt) {
            const int idx = (set->write_index + attempt) % kBufferCount;
            SharedBuffer& dst = set->buffers[idx];
            if (writer_lock.TryAcquire(dst.media_km.Get())) {
                chosen = idx;
                set->write_index = (idx + 1) % kBufferCount;
                break;
            }
        }
        if (chosen < 0) return;

        const auto tp0 = Clock::now();
        SharedBuffer& dst = set->buffers[chosen];

        const UINT row_pitch = static_cast<UINT>(w * 4);
        media_context_->UpdateSubresource(dst.media_shared_tex.Get(), 0, nullptr, bgra,
            row_pitch, row_pitch * static_cast<UINT>(h));
        media_context_->Flush();

        writer_lock.Release();

        const std::uint64_t seq = set->next_seq++;
        set->seq[chosen].store(seq, std::memory_order_release);
        set->latest_seq.store(seq, std::memory_order_release);
        set->latest_index.store(chosen, std::memory_order_release);

        {
            std::lock_guard<std::mutex> lk(frame_geom_->mutex);
            frame_geom_->width = w;
            frame_geom_->height = h;
        }

        const auto tp1 = Clock::now();
        perf_->ns_present.fetch_add(NsFrom(tp1 - tp0), std::memory_order_relaxed);
        perf_->cnt_present.fetch_add(1, std::memory_order_relaxed);

        frames_presented_->fetch_add(1, std::memory_order_relaxed);
    }

    ID3D11ShaderResourceView* D3D11ImGuiRenderTarget::GetLatestSRV(int* out_w, int* out_h) {
        CallGuard guard(this);
        if (!guard.ok()) return nullptr;

        if (out_w) *out_w = 0;
        if (out_h) *out_h = 0;

        // If already acquired for this GUI frame, return it.
        if (locked_gui_km_ && locked_set_ && locked_index_ >= 0 && locked_index_ < kBufferCount) {
            if (out_w) *out_w = locked_set_->width;
            if (out_h) *out_h = locked_set_->height;
            return locked_set_->buffers[locked_index_].gui_srv.Get();
        }

        std::shared_ptr<SharedSet> set = std::atomic_load(&shared_set_);
        if (!set) return nullptr;

        auto try_lock = [&](int idx, DWORD timeout_ms) -> bool {
            if (idx < 0 || idx >= kBufferCount) return false;
            SharedBuffer& b = set->buffers[idx];

            HRESULT hr = b.gui_km->AcquireSync(kKeyMutex, timeout_ms);
            if (!IsAcquireOk(hr)) return false;

            locked_set_ = set;
            locked_index_ = idx;
            locked_gui_km_ = b.gui_km;
            return true;
            };

        // Prefer producer hint.
        const int hint = set->latest_index.load(std::memory_order_acquire);
        const std::uint64_t hint_seq = set->latest_seq.load(std::memory_order_acquire);

        if (hint_seq > 0) {
            // First try no-wait, then tiny wait to reduce "always miss" races.
            if (try_lock(hint, 0) || try_lock(hint, 1)) {
                if (out_w) *out_w = locked_set_->width;
                if (out_h) *out_h = locked_set_->height;
                return locked_set_->buffers[locked_index_].gui_srv.Get();
            }
        }

        // Fallback: try buffers in descending seq order.
        struct Cand { std::uint64_t seq; int idx; };
        std::array<Cand, kBufferCount> cand{};
        for (int i = 0; i < kBufferCount; ++i) {
            cand[i] = { set->seq[i].load(std::memory_order_acquire), i };
        }
        std::sort(cand.begin(), cand.end(),
            [](const Cand& a, const Cand& b) { return a.seq > b.seq; });

        for (const auto& c : cand) {
            if (c.seq == 0) break;       // no frames produced yet
            if (c.idx == hint) continue; // already tried
            if (try_lock(c.idx, 0)) break;
        }

        if (locked_gui_km_ && locked_set_ && locked_index_ >= 0 && locked_index_ < kBufferCount) {
            if (out_w) *out_w = locked_set_->width;
            if (out_h) *out_h = locked_set_->height;
            return locked_set_->buffers[locked_index_].gui_srv.Get();
        }

        return nullptr;
    }

    void D3D11ImGuiRenderTarget::EndGuiFrame() {
        CallGuard guard(this);
        if (!guard.ok()) return;

        if (locked_gui_km_) {
            // Flush AFTER real DX11 draw that sampled the SRV, BEFORE releasing mutex.
            if (gui_context_) gui_context_->Flush();
            else FlushGuiDevice(gui_device_.Get());

            locked_gui_km_->ReleaseSync(kKeyMutex);
            locked_gui_km_.Reset();
        }

        locked_set_.reset();
        locked_index_ = -1;
    }

    // ============================================================================
    // FFVideoDecoder
    // ============================================================================

    FFVideoDecoder::FFVideoDecoder(std::uint64_t instance_id,
        D3D11ImGuiRenderTarget* render_target,
        PerfAgg* perf,
        CodecId codec)
        : instance_id_(instance_id),
        render_target_(render_target),
        perf_(perf),
        codec_(codec) {
#if LIBAVCODEC_VERSION_MAJOR < 58
        avcodec_register_all();
#endif
        frame_ = av_frame_alloc();
    }

    FFVideoDecoder::~FFVideoDecoder() {
        Close();
        if (frame_) {
            av_frame_free(&frame_);
        }
    }

    bool FFVideoDecoder::EnsureInit(ID3D11Device* d3d_dev, ID3D11DeviceContext* d3d_ctx) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (inited_) return true;

        EV_LOGI("[viewer %llu][ffvdec] ensure_init ...",
            static_cast<unsigned long long>(instance_id_));

        const AVCodecID av_id = ToAvCodecId(codec_);
        const AVCodec* codec = avcodec_find_decoder(av_id);
        if (!codec) {
            EV_LOGE("[viewer %llu][ffvdec] decoder not found (id=%d)",
                static_cast<unsigned long long>(instance_id_),
                static_cast<int>(av_id));
            return false;
        }

        auto open_context_locked = [&](ID3D11Device* dev, ID3D11DeviceContext* ctx,
            bool try_hw) -> bool {

                const char* cname = avcodec_get_name(av_id);
                EV_LOGI("[viewer %llu][ffvdec] open %s (try_hw=%s)",
                    static_cast<unsigned long long>(instance_id_),
                    cname ? cname : "codec",
                    try_hw ? "YES" : "NO");

                ctx_ = avcodec_alloc_context3(codec);
                if (!ctx_) {
                    EV_LOGE("[viewer %llu][ffvdec] avcodec_alloc_context3 failed",
                        static_cast<unsigned long long>(instance_id_));
                    return false;
                }

                ctx_->thread_count = 0;
                ctx_->thread_type = FF_THREAD_FRAME | FF_THREAD_SLICE;

                // IMPORTANT:
                // AV_CODEC_FLAG_LOW_DELAY часто даёт "псевдо-реверс"/дёрганье на потоках с reorder (B-frames).
                // Лучше убрать и дать декодеру правильно упорядочить по PTS.
                // ctx_->flags |= AV_CODEC_FLAG_LOW_DELAY;

                ctx_->flags |= AV_CODEC_FLAG_LOW_DELAY;
                ctx_->flags2 |= AV_CODEC_FLAG2_FAST;

                ctx_->pkt_timebase = AVRational{ 1, 1000000 };
                ctx_->time_base = AVRational{ 1, 1000000 };

                ctx_->opaque = this;
                ctx_->get_format = [](AVCodecContext* c, const enum AVPixelFormat* fmts) -> AVPixelFormat {
                    auto* self = reinterpret_cast<FFVideoDecoder*>(c->opaque);
                    if (!self) return fmts[0];

                    auto contains = [&](AVPixelFormat f) -> bool {
                        for (const AVPixelFormat* p = fmts; *p != AV_PIX_FMT_NONE; ++p) {
                            if (*p == f) return true;
                        }
                        return false;
                        };

                    self->fmt_call_count_++;
                    if (self->fmt_call_count_ > 1 && !self->hw_rejected_) {
                        self->hw_rejected_ = true;
                        self->last_hw_err_where_ = "get_format";
                        self->last_hw_err_text_ = "decoder asked get_format again (HW init rejected)";
                        EV_LOGW("[viewer %llu][ffvdec] get_format called again -> switching to SW.",
                            static_cast<unsigned long long>(self->instance_id_));
                    }

                    if (!self->hw_rejected_ && self->hw_device_ctx_ && contains(AV_PIX_FMT_D3D11)) {
                        self->hw_selected_ = true;
                        EV_LOGI("[viewer %llu][ffvdec] selecting pixel format: D3D11 (HW)",
                            static_cast<unsigned long long>(self->instance_id_));
                        return AV_PIX_FMT_D3D11;
                    }

                    static const AVPixelFormat pref[] = {
                        AV_PIX_FMT_NV12, AV_PIX_FMT_P010, AV_PIX_FMT_P016, AV_PIX_FMT_YUV420P,
                        AV_PIX_FMT_YUV444P, AV_PIX_FMT_BGRA, AV_PIX_FMT_ARGB, AV_PIX_FMT_RGB24,
                    };
                    for (const AVPixelFormat pf : pref) {
                        if (contains(pf)) return pf;
                    }
                    return fmts[0];
                    };

                hw_rejected_ = false;
                hw_selected_ = false;
                fmt_call_count_ = 0;
                last_hw_err_text_.clear();
                last_hw_err_where_.clear();

                if (try_hw && dev && ctx) {
                    ComPtr<ID3D11Multithread> mt;
                    if (SUCCEEDED(ctx->QueryInterface(IID_PPV_ARGS(mt.GetAddressOf()))) && mt) {
                        mt->SetMultithreadProtected(TRUE);
                    }

                    AVBufferRef* hw = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D11VA);
                    if (hw) {
                        AVHWDeviceContext* hwdev = reinterpret_cast<AVHWDeviceContext*>(hw->data);
                        if (hwdev && hwdev->hwctx) {
                            auto* d3d11 = reinterpret_cast<AVD3D11VADeviceContext*>(hwdev->hwctx);
                            d3d11->device = dev;
                            d3d11->device->AddRef();
                            d3d11->device_context = ctx;
                            d3d11->device_context->AddRef();

                            const int r = av_hwdevice_ctx_init(hw);
                            if (r == 0) {
                                hw_device_ctx_ = hw;
                                ctx_->hw_device_ctx = av_buffer_ref(hw_device_ctx_);
                                EV_LOGI("[viewer %llu][ffvdec] HWAccel context created: D3D11VA",
                                    static_cast<unsigned long long>(instance_id_));
                            }
                            else {
                                last_hw_err_where_ = "av_hwdevice_ctx_init";
                                last_hw_err_text_ = FfErrToString(r);
                                EV_LOGW("[viewer %llu][ffvdec] HW device init failed: %s (%d)",
                                    static_cast<unsigned long long>(instance_id_),
                                    last_hw_err_text_.c_str(), r);
                                av_buffer_unref(&hw);
                            }
                        }
                        else {
                            EV_LOGW("[viewer %llu][ffvdec] AVHWDeviceContext->hwctx missing",
                                static_cast<unsigned long long>(instance_id_));
                            av_buffer_unref(&hw);
                        }
                    }
                    else {
                        EV_LOGW("[viewer %llu][ffvdec] av_hwdevice_ctx_alloc returned NULL",
                            static_cast<unsigned long long>(instance_id_));
                    }
                }

                int r = avcodec_open2(ctx_, codec, nullptr);
                if (r == 0) {
                    sw_forced_ = (ctx_->hw_device_ctx == nullptr);
                    return true;
                }

                if (try_hw) {
                    last_hw_err_where_ = "avcodec_open2(HW)";
                    last_hw_err_text_ = FfErrToString(r);
                    EV_LOGW("[viewer %llu][ffvdec] avcodec_open2(HW) failed: %s (%d) — retry SW",
                        static_cast<unsigned long long>(instance_id_),
                        last_hw_err_text_.c_str(), r);
                }

                avcodec_free_context(&ctx_);
                ctx_ = nullptr;
                if (hw_device_ctx_) {
                    av_buffer_unref(&hw_device_ctx_);
                    hw_device_ctx_ = nullptr;
                }

                // SW-only retry.
                ctx_ = avcodec_alloc_context3(codec);
                if (!ctx_) {
                    EV_LOGE("[viewer %llu][ffvdec] avcodec_alloc_context3 (SW) failed",
                        static_cast<unsigned long long>(instance_id_));
                    return false;
                }

                ctx_->thread_count = 0;
                ctx_->thread_type = FF_THREAD_FRAME | FF_THREAD_SLICE;
                ctx_->flags |= AV_CODEC_FLAG_LOW_DELAY;
                ctx_->flags2 |= AV_CODEC_FLAG2_FAST;
                ctx_->pkt_timebase = AVRational{ 1, 1000000 };
                ctx_->time_base = AVRational{ 1, 1000000 };
                ctx_->opaque = this;

                ctx_->get_format = [](AVCodecContext*, const enum AVPixelFormat* fmts) -> AVPixelFormat {
                    static const AVPixelFormat pref[] = {
                        AV_PIX_FMT_NV12, AV_PIX_FMT_P010, AV_PIX_FMT_P016, AV_PIX_FMT_YUV420P,
                        AV_PIX_FMT_YUV444P, AV_PIX_FMT_BGRA, AV_PIX_FMT_ARGB, AV_PIX_FMT_RGB24,
                    };
                    auto contains = [&](AVPixelFormat f) -> bool {
                        for (const AVPixelFormat* p = fmts; *p != AV_PIX_FMT_NONE; ++p) {
                            if (*p == f) return true;
                        }
                        return false;
                        };
                    for (const AVPixelFormat pf : pref) {
                        if (contains(pf)) return pf;
                    }
                    return fmts[0];
                    };

                r = avcodec_open2(ctx_, codec, nullptr);
                if (r == 0) {
                    sw_forced_ = true;
                    return true;
                }

                EV_LOGE("[viewer %llu][ffvdec] avcodec_open2(SW) failed: %s (%d)",
                    static_cast<unsigned long long>(instance_id_),
                    FfErrToString(r).c_str(), r);

                avcodec_free_context(&ctx_);
                ctx_ = nullptr;
                return false;
            };

        if (!open_context_locked(d3d_dev, d3d_ctx, /*try_hw=*/true)) {
            EV_LOGW("[viewer %llu][ffvdec] HW+SW open failed on first attempt — trying SW only",
                static_cast<unsigned long long>(instance_id_));
            if (!open_context_locked(nullptr, nullptr, /*try_hw=*/false)) {
                EV_LOGE("[viewer %llu][ffvdec] failed to open decoder (both HW and SW)",
                    static_cast<unsigned long long>(instance_id_));
                return false;
            }
        }

        inited_ = true;
        return true;
    }

    bool FFVideoDecoder::DecodePacketAndPresent(const std::uint8_t* data, std::size_t len, std::uint64_t pts_us) {
        if (!data || len == 0) return false;

        auto present_sw_bgra_locked = [&](const AVFrame& fr) {
            if (!render_target_) return;
            if (fr.width <= 0 || fr.height <= 0) return;

            const auto src_fmt = static_cast<AVPixelFormat>(fr.format);
            if (!sws_ || sw_w_ != fr.width || sw_h_ != fr.height || sw_src_fmt_ != fr.format) {
                if (sws_) {
                    sws_freeContext(sws_);
                    sws_ = nullptr;
                }
                sw_w_ = fr.width;
                sw_h_ = fr.height;
                sw_src_fmt_ = fr.format;

                sws_ = sws_getContext(sw_w_, sw_h_, src_fmt, sw_w_, sw_h_, AV_PIX_FMT_BGRA,
                    SWS_BILINEAR, nullptr, nullptr, nullptr);
                if (!sws_) {
                    EV_LOGE("[viewer %llu][sw] sws_getContext failed (to BGRA)",
                        static_cast<unsigned long long>(instance_id_));
                    return;
                }

                sw_stride_ = sw_w_ * 4;
                sw_buf_.assign(static_cast<std::size_t>(sw_stride_) * sw_h_, 0);
            }

            std::uint8_t* dst_data[4] = { sw_buf_.data(), nullptr, nullptr, nullptr };
            int dst_lines[4] = { sw_stride_, 0, 0, 0 };
            sws_scale(sws_, fr.data, fr.linesize, 0, fr.height, dst_data, dst_lines);

            render_target_->PresentSW_BGRA(sw_buf_.data(), sw_w_, sw_h_);
            };

        auto reinit_sw_locked = [&]() {
            if (!ctx_) return;

            const AVCodecID av_id = ToAvCodecId(codec_);
            const AVCodec* codec = avcodec_find_decoder(av_id);

            avcodec_free_context(&ctx_);
            ctx_ = nullptr;

            if (hw_device_ctx_) {
                av_buffer_unref(&hw_device_ctx_);
                hw_device_ctx_ = nullptr;
            }

            ctx_ = avcodec_alloc_context3(codec);
            if (!ctx_) return;

            ctx_->thread_count = 0;
            ctx_->thread_type = FF_THREAD_FRAME | FF_THREAD_SLICE;
            ctx_->flags |= AV_CODEC_FLAG_LOW_DELAY;
            ctx_->flags2 |= AV_CODEC_FLAG2_FAST;
            ctx_->pkt_timebase = AVRational{ 1, 1000000 };
            ctx_->time_base = AVRational{ 1, 1000000 };
            ctx_->opaque = this;

            hw_rejected_ = true;
            sw_forced_ = true;

            ctx_->get_format = [](AVCodecContext*, const enum AVPixelFormat* fmts) -> AVPixelFormat {
                static const AVPixelFormat pref[] = {
                    AV_PIX_FMT_NV12, AV_PIX_FMT_P010, AV_PIX_FMT_P016, AV_PIX_FMT_YUV420P,
                    AV_PIX_FMT_YUV444P, AV_PIX_FMT_BGRA, AV_PIX_FMT_ARGB, AV_PIX_FMT_RGB24,
                };
                auto contains = [&](AVPixelFormat f) -> bool {
                    for (const AVPixelFormat* p = fmts; *p != AV_PIX_FMT_NONE; ++p) {
                        if (*p == f) return true;
                    }
                    return false;
                    };
                for (const AVPixelFormat pf : pref) {
                    if (contains(pf)) return pf;
                }
                return fmts[0];
                };

            if (avcodec_open2(ctx_, codec, nullptr) != 0) {
                EV_LOGW("[viewer %llu][ffvdec] SW reinit failed",
                    static_cast<unsigned long long>(instance_id_));
            }
            else {
                EV_LOGI("[viewer %llu][ffvdec] switched to software decode",
                    static_cast<unsigned long long>(instance_id_));
            }
            };

        for (int attempt = 0; attempt < 2; ++attempt) {
            std::unique_lock<std::mutex> lock(mutex_);
            if (!inited_ || !ctx_) return false;

            AVPacket* pkt = av_packet_alloc();
            if (!pkt) return false;

            if (len > static_cast<std::size_t>(INT_MAX)) {
                av_packet_free(&pkt);
                return false;
            }

            if (av_new_packet(pkt, static_cast<int>(len)) < 0) {
                av_packet_free(&pkt);
                return false;
            }
            
            std::memcpy(pkt->data, data, len);

            // Stamp packet time (helps with reorder streams).
            pkt->pts = static_cast<int64_t>(pts_us);
            pkt->dts = static_cast<int64_t>(pts_us);

            auto send_once = [&]() -> int {
                const auto t0 = Clock::now();
                const int r = avcodec_send_packet(ctx_, pkt);
                const auto t1 = Clock::now();
                if (perf_) {
                    perf_->ns_send.fetch_add(NsFrom(t1 - t0), std::memory_order_relaxed);
                    perf_->cnt_send.fetch_add(1, std::memory_order_relaxed);
                }
                return r;
                };

            auto drain_frames = [&]() -> bool {
                bool got_any = false;
                for (;;) {
                    const auto tr0 = Clock::now();
                    const int r = avcodec_receive_frame(ctx_, frame_);
                    const auto tr1 = Clock::now();

                    if (r == AVERROR(EAGAIN) || r == AVERROR_EOF) break;
                    if (r < 0) {
                        EV_LOGW("[viewer %llu][ffvdec] receive_frame ret=%d (%s)",
                            static_cast<unsigned long long>(instance_id_), r,
                            FfErrToString(r).c_str());
                        break;
                    }

                    if (perf_) {
                        perf_->ns_recv.fetch_add(NsFrom(tr1 - tr0), std::memory_order_relaxed);
                        perf_->cnt_recv.fetch_add(1, std::memory_order_relaxed);
                    }

                    if (!path_announced_) {
                        if (frame_->format == AV_PIX_FMT_D3D11) {
                            EV_LOGI("[viewer %llu][path ] ACTIVE = HARDWARE (D3D11VA -> shared tex -> ImGui)",
                                static_cast<unsigned long long>(instance_id_));
                        }
                        else {
                            EV_LOGI("[viewer %llu][path ] ACTIVE = SOFTWARE (SWSCALE+UpdateSubresource)",
                                static_cast<unsigned long long>(instance_id_));
                        }
                        path_announced_ = true;
                    }

                    if (frame_->format == AV_PIX_FMT_D3D11) {
                        ID3D11Texture2D* tex2d = reinterpret_cast<ID3D11Texture2D*>(frame_->data[0]);
                        const UINT array_slice =
                            static_cast<UINT>(reinterpret_cast<std::intptr_t>(frame_->data[1]));
                        if (render_target_) {
                            render_target_->PresentD3D11Frame(tex2d, array_slice, frame_->width, frame_->height);
                        }
                        got_any = true;
                    }
                    else {
                        present_sw_bgra_locked(*frame_);
                        got_any = true;
                    }

                    av_frame_unref(frame_);
                }
                return got_any;
                };

            bool got_any = false;
            int ret = send_once();
            while (ret == AVERROR(EAGAIN)) {
                got_any |= drain_frames();
                ret = send_once();
            }

            if (ret < 0) {
                const bool can_fallback = (hw_selected_ && !sw_forced_);
                if (can_fallback && attempt == 0) {
                    EV_LOGW("[viewer %llu][ffvdec] send_packet error; switching to software decode",
                        static_cast<unsigned long long>(instance_id_));
                    reinit_sw_locked();
                    av_packet_free(&pkt);
                    continue;
                }
                av_packet_free(&pkt);
                return false;
            }

            got_any |= drain_frames();
            av_packet_free(&pkt);
            return got_any;
        }

        return false;
    }

    void FFVideoDecoder::Close() {
        std::lock_guard<std::mutex> lock(mutex_);

        if (ctx_) {
            avcodec_free_context(&ctx_);
            ctx_ = nullptr;
        }
        if (hw_device_ctx_) {
            av_buffer_unref(&hw_device_ctx_);
            hw_device_ctx_ = nullptr;
        }
        if (sws_) {
            sws_freeContext(sws_);
            sws_ = nullptr;
        }

        sw_buf_.clear();
        sw_stride_ = 0;
        sw_w_ = 0;
        sw_h_ = 0;
        sw_src_fmt_ = -1;

        inited_ = false;
        hw_selected_ = false;
        sw_forced_ = false;
        path_announced_ = false;
    }

}  // namespace easy_viewer_internal
