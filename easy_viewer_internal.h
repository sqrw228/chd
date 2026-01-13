// easy_viewer_internal.h
#pragma once

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN

#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <d3d11.h>
#include <d3d11_1.h>
#include <dxgi1_2.h>
#include <windows.h>
#include <wrl/client.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/avutil.h>
#include <libavutil/error.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d11va.h>
#include <libavutil/pixfmt.h>
#include <libswscale/swscale.h>
}

namespace easy_viewer_internal {

    using Microsoft::WRL::ComPtr;

    using Clock = std::chrono::steady_clock;

    inline std::uint64_t NsFrom(Clock::duration d) {
        return static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(d).count());
    }

    // -----------------------------------------------------------------------------
    // Logging (минимальная инфраструктура, чтобы EV_LOG* работали без внешних зависимостей).
    // -----------------------------------------------------------------------------
    inline void LogImpl(const char* level, const char* file, int line, const char* fmt, ...) {
        char msg[2048] = { 0 };
        va_list ap;
        va_start(ap, fmt);
        std::vsnprintf(msg, sizeof(msg), fmt, ap);
        va_end(ap);

        char out[2300] = { 0 };
        std::snprintf(out, sizeof(out), "[%s] %s:%d %s\n", level, file, line, msg);

        ::OutputDebugStringA(out);
        std::fputs(out, stderr);
    }

#define EV_LOGI(...) ::easy_viewer_internal::LogImpl("I", __FILE__, __LINE__, __VA_ARGS__)
#define EV_LOGW(...) ::easy_viewer_internal::LogImpl("W", __FILE__, __LINE__, __VA_ARGS__)
#define EV_LOGE(...) ::easy_viewer_internal::LogImpl("E", __FILE__, __LINE__, __VA_ARGS__)

    // -----------------------------------------------------------------------------
    // Perf aggregation / geometry shared with GUI.
    // -----------------------------------------------------------------------------
    struct FrameGeom final {
        std::mutex mutex;
        int width = 0;
        int height = 0;
        RECT draw_rect = { 0, 0, 0, 0 };  // куда ImGui рисует видео (клиентские координаты)
    };

    struct UvRect {
        std::mutex mutex;
        float u0 = 0.0f;
        float v0 = 0.0f;
        float u1 = 1.0f;
        float v1 = 1.0f;
    };

    struct PerfAgg {
        std::atomic<std::uint64_t> ns_qwait{ 0 }, cnt_qwait{ 0 };
        std::atomic<std::uint64_t> ns_qlat{ 0 }, cnt_qlat{ 0 };
        std::atomic<std::uint64_t> ns_send{ 0 }, cnt_send{ 0 };
        std::atomic<std::uint64_t> ns_recv{ 0 }, cnt_recv{ 0 };
        std::atomic<std::uint64_t> ns_vp{ 0 }, cnt_vp{ 0 };
        std::atomic<std::uint64_t> ns_present{ 0 }, cnt_present{ 0 };

        std::atomic<std::uint64_t> q_len{ 0 }, q_max{ 0 };
    };

    // -----------------------------------------------------------------------------
    // Media codec id (внутренний).
    // -----------------------------------------------------------------------------
    enum class CodecId : std::uint8_t {
        kUnknown = 0,
        kH264 = 1,
        kHevc = 2,
        kVp9 = 3,
    };

    // -----------------------------------------------------------------------------
    // Render target: MEDIA device produces frames into shared textures.
    // GUI reads them via SRV on GUI device (shared handle + keyed mutex).
    //
    // Threading model:
    // - PresentD3D11Frame / PresentSW_BGRA: decoder/media thread
    // - GetLatestSRV: GUI thread
    //
    // Safety:
    // - No GetSRV UAF: SRV objects live inside SharedSet and kept alive by shared_ptr.
    // - No write/read race: cross-device keyed mutex per-buffer.
    // - Non-blocking: writer drops frames if all buffers busy; reader keeps last frame.
    // -----------------------------------------------------------------------------
    class D3D11ImGuiRenderTarget final {
    public:
        D3D11ImGuiRenderTarget(FrameGeom* frame_geom,
            PerfAgg* perf,
            std::atomic<std::uint64_t>* frames_presented);
        ~D3D11ImGuiRenderTarget();

        D3D11ImGuiRenderTarget(const D3D11ImGuiRenderTarget&) = delete;
        D3D11ImGuiRenderTarget& operator=(const D3D11ImGuiRenderTarget&) = delete;

        bool Init(ID3D11Device* gui_dev, ID3D11DeviceContext* gui_ctx);
        void Shutdown();

        // Device/context used by decoder (MEDIA device).
        ID3D11Device* Device() const;
        ID3D11DeviceContext* Context() const;

        void PresentD3D11Frame(ID3D11Texture2D* tex, UINT array_slice, int src_w, int src_h);
        void PresentSW_BGRA(const std::uint8_t* bgra, int w, int h);

        ID3D11ShaderResourceView* GetLatestSRV(int* out_w, int* out_h);
        void EndGuiFrame();

    private:
        struct SharedBuffer;
        struct SharedSet;

        class CallGuard final {
        public:
            explicit CallGuard(D3D11ImGuiRenderTarget* self) : self_(self) {
                if (!self_) return;
                if (self_->shutting_down_.load(std::memory_order_acquire)) return;

                self_->in_flight_.fetch_add(1, std::memory_order_acq_rel);
                if (self_->shutting_down_.load(std::memory_order_acquire)) {
                    self_->in_flight_.fetch_sub(1, std::memory_order_acq_rel);
                    return;
                }
                ok_ = true;
            }

            ~CallGuard() {
                if (ok_ && self_) {
                    self_->in_flight_.fetch_sub(1, std::memory_order_acq_rel);
                }
            }

            CallGuard(const CallGuard&) = delete;
            CallGuard& operator=(const CallGuard&) = delete;

            bool ok() const { return ok_; }

        private:
            D3D11ImGuiRenderTarget* self_ = nullptr;
            bool ok_ = false;
        };

        bool EnsureSharedSet(int w, int h);
        bool CreateSharedSetInternal(int w, int h, bool use_nt_handle,
            std::shared_ptr<SharedSet>* out_set);

        void EnsureVideoProcessor(int src_w, int src_h, int out_w, int out_h); 

        void ClearInputViewCache();
        bool EnsureInputViewCache(ID3D11Texture2D * tex, UINT array_size);

        // Shutdown barrier.
        void WaitForInFlight();

        FrameGeom* frame_geom_ = nullptr;
        PerfAgg* perf_ = nullptr;
        std::atomic<std::uint64_t>* frames_presented_ = nullptr;

        // Shutdown safety.
        std::atomic<bool> shutting_down_{ false };
        std::atomic<int> in_flight_{ 0 };

        // GUI device (consumer).
        ComPtr<ID3D11Device> gui_device_;
        ComPtr<ID3D11Device1> gui_device1_;
        ComPtr<ID3D11DeviceContext> gui_context_;

        // MEDIA device (producer).
        ComPtr<ID3D11Device> media_device_;
        ComPtr<ID3D11DeviceContext> media_context_;

        // Video processor on MEDIA device.
        ComPtr<ID3D11VideoDevice> video_device_;
        ComPtr<ID3D11VideoContext> video_context_;
        ComPtr<ID3D11VideoProcessorEnumerator> vp_enum_;
        ComPtr<ID3D11VideoProcessor> vp_;
        UINT vp_in_w_ = 0;
        UINT vp_in_h_ = 0;
        UINT vp_out_w_ = 0;
        UINT vp_out_h_ = 0;

        // Shared frame sets (atomic access via atomic_load/store on shared_ptr).
        std::shared_ptr<SharedSet> shared_set_;

        // GUI side "sticky" lock: prevents tearing and SRV UAF.
        std::shared_ptr<SharedSet> locked_set_;
        int locked_index_ = -1;
        ComPtr<IDXGIKeyedMutex> locked_gui_km_;

        ComPtr<ID3D11Texture2D> cached_in_tex_;
        ComPtr<ID3D11VideoProcessorEnumerator> cached_in_enum_;
        UINT cached_in_array_size_ = 0;
        std::vector<ComPtr<ID3D11VideoProcessorInputView>> cached_in_views_;
    };

    // -----------------------------------------------------------------------------
    // FFmpeg video decoder (HW D3D11VA or SW -> BGRA upload).
    // -----------------------------------------------------------------------------
    class FFVideoDecoder final {
    public:
        FFVideoDecoder(std::uint64_t instance_id,
            D3D11ImGuiRenderTarget* render_target,
            PerfAgg* perf,
            CodecId codec);
        ~FFVideoDecoder();

        FFVideoDecoder(const FFVideoDecoder&) = delete;
        FFVideoDecoder& operator=(const FFVideoDecoder&) = delete;

        bool EnsureInit(ID3D11Device* d3d_dev, ID3D11DeviceContext* d3d_ctx);
        bool DecodePacketAndPresent(const std::uint8_t* data, std::size_t len, std::uint64_t pts_us);
        void Close();

    private:
        std::uint64_t instance_id_ = 0;
        D3D11ImGuiRenderTarget* render_target_ = nullptr;
        PerfAgg* perf_ = nullptr;
        CodecId codec_ = CodecId::kUnknown;

        std::mutex mutex_;
        bool inited_ = false;

        AVCodecContext* ctx_ = nullptr;
        AVFrame* frame_ = nullptr;
        AVBufferRef* hw_device_ctx_ = nullptr;

        bool hw_rejected_ = false;
        bool hw_selected_ = false;
        bool sw_forced_ = false;
        bool path_announced_ = false;
        int fmt_call_count_ = 0;

        std::string last_hw_err_where_;
        std::string last_hw_err_text_;

        // SW convert to BGRA.
        SwsContext* sws_ = nullptr;
        std::vector<std::uint8_t> sw_buf_;
        int sw_stride_ = 0;
        int sw_w_ = 0;
        int sw_h_ = 0;
        int sw_src_fmt_ = -1;
    };

}  // namespace easy_viewer_internal
