// easy_viewer.cpp
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN

#include <winsock2.h>  // Must be included before <windows.h>.

#include "easy_viewer.h"

#include "easy_viewer_internal.h"

#include <windowsx.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "easy_packets.h"
#include "stream_viewer.h"

#include "byte_stream_queue.hpp"

#pragma comment(lib, "Ws2_32.lib")

namespace {

    namespace ev = easy_viewer_internal;

    using Clock = ev::Clock;

    // -----------------------------------------------------------------------------
    // FOURCC helpers.
    // -----------------------------------------------------------------------------
    constexpr std::uint32_t Make4CC(char a, char b, char c, char d) {
        return (static_cast<std::uint32_t>(static_cast<std::uint8_t>(a))) |
            (static_cast<std::uint32_t>(static_cast<std::uint8_t>(b)) << 8) |
            (static_cast<std::uint32_t>(static_cast<std::uint8_t>(c)) << 16) |
            (static_cast<std::uint32_t>(static_cast<std::uint8_t>(d)) << 24);
    }

    constexpr std::uint32_t FourccVp90() { return Make4CC('V', 'P', '9', '0'); }
    constexpr std::uint32_t FourccH264() { return Make4CC('H', '2', '6', '4'); }
    constexpr std::uint32_t FourccHevc() { return Make4CC('H', 'E', 'V', 'C'); }

    // -----------------------------------------------------------------------------
    // Instance id generator (helps to understand logs with multiple viewers).
    // -----------------------------------------------------------------------------
    std::atomic<std::uint64_t> g_next_instance_id{ 1 };

    // -----------------------------------------------------------------------------
    // Decoder queue (ByteStreamQueue, zero-allocate after ctor).
    // -----------------------------------------------------------------------------

    // Reserve 8 MB for compressed frames queue.
    constexpr std::size_t kDecoderQueueBytes = 8u * 1024u * 1024u;

    // How many "segment metadata slots" (packets + wrap paddings) the queue can hold.
    // 2048 is usually plenty for 8MB buffer (depends on avg packet size).
    constexpr std::size_t kDecoderQueueMaxPackets = 2048u;

    // Magic for sanity-check.
    constexpr std::uint32_t kFrameQueueMagic = Make4CC('E', 'V', 'F', '0');

    // Packet layout in ByteStreamQueue:
    // [FrameQueueHeader][payload bytes...]
    struct FrameQueueHeader {
        std::uint32_t magic = kFrameQueueMagic;
        std::uint32_t fourcc = 0;
        std::uint16_t w = 0;
        std::uint16_t h = 0;

        // PTS/DTS in microseconds (as previously used in decoder).
        std::uint64_t ts_us = 0;

        // Enqueue time (steady clock) in nanoseconds for q-latency stats.
        std::uint64_t enq_ns = 0;

        // Payload size (compressed frame bytes).
        std::uint32_t payload_size = 0;

        // Reserved (keeps header size stable / aligned).
        std::uint32_t reserved = 0;
    };

    // MSVC x64: expected 40 bytes (includes padding before ts_us).
    static_assert(sizeof(FrameQueueHeader) == 40, "FrameQueueHeader unexpected size");

    // -----------------------------------------------------------------------------
    // Network send tasks.
    // -----------------------------------------------------------------------------
    enum class SendTaskType {
        kMouse,
        kKeyboard,
        kWantFrame,
    };

    struct SendTask {
        SendTaskType type = SendTaskType::kMouse;

        // Mouse
        std::int32_t mouse_x = 0;
        std::int32_t mouse_y = 0;
        std::int32_t mouse_wheel = 0;
        std::uint32_t mouse_flags = 0;

        // Keyboard
        std::uint16_t key_vk = 0;
        std::uint16_t key_scan = 0;
        std::uint8_t key_is_down = 0;

        // WantFrame
        std::uint8_t want_frame_count = 0;
    };

    // Каждый N полученных кадров — запросить ещё N (через send-thread).
    class WantFrameBatchCounter {
    public:
        WantFrameBatchCounter() = default;
        WantFrameBatchCounter(const WantFrameBatchCounter&) = delete;
        WantFrameBatchCounter& operator=(const WantFrameBatchCounter&) = delete;

        void Reset() {
            std::lock_guard<std::mutex> lock(mutex_);
            request_cb_ = nullptr;
            primed_ = false;
            disconnected_ = false;
            frames_left_ = 0;
        }

        void SetRequestCallback(std::function<void(std::uint8_t)> cb) {
            std::lock_guard<std::mutex> lock(mutex_);
            request_cb_ = std::move(cb);
        }

        void Prime() {
            std::function<void(std::uint8_t)> cb;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (disconnected_ || primed_) return;
                primed_ = true;
                frames_left_ = kBatchSize;
                cb = request_cb_;
            }
            if (cb) cb(kBatchSize);
        }

        void NotifyGotFrame() {
            std::function<void(std::uint8_t)> cb;
            bool need_request = false;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (disconnected_) return;
                if (frames_left_ > 0) --frames_left_;

                if (frames_left_ == 1) {
                    need_request = true;
                    cb = request_cb_;
                }

                if (frames_left_ == 0) {
                    frames_left_ = kBatchSize;
                }
            }
            if (need_request && cb) cb(kBatchSize);
        }

        void NotifyDisconnect() {
            std::lock_guard<std::mutex> lock(mutex_);
            disconnected_ = true;
            request_cb_ = nullptr;
        }

    private:
        static constexpr std::uint8_t kBatchSize = 16;

        std::mutex mutex_;
        std::function<void(std::uint8_t)> request_cb_;
        bool primed_ = false;
        bool disconnected_ = false;
        int frames_left_ = 0;
    };

}  // namespace

// ============================================================================
// EasyViewerImpl (Pimpl).
// ============================================================================
class EasyViewerImpl {
public:
    EasyViewerImpl()
        : instance_id_(g_next_instance_id.fetch_add(1, std::memory_order_relaxed)),
        render_target_(&frame_geom_, &perf_, &frames_presented_),
        ff_h264_(instance_id_, &render_target_, &perf_, ev::CodecId::kH264),
        ff_hevc_(instance_id_, &render_target_, &perf_, ev::CodecId::kHevc),
        ff_vp9_(instance_id_, &render_target_, &perf_, ev::CodecId::kVp9) {}

    ~EasyViewerImpl() { Shutdown(); }

    bool Init(ID3D11Device* device,
        ID3D11DeviceContext* context,
        HWND hwnd,
        const char* ip,
        std::uint16_t port,
        const char* password) {

        if (running_.load(std::memory_order_acquire)) {
            EV_LOGW("[viewer %llu] Init() called while already running",
                static_cast<unsigned long long>(instance_id_));
            return false;
        }

        if (device == nullptr || context == nullptr || hwnd == nullptr) {
            EV_LOGE("[viewer %llu] Init(): invalid args (device/context/hwnd)",
                static_cast<unsigned long long>(instance_id_));
            return false;
        }

        ResetPerfAndStats();

        if (!render_target_.Init(device, context)) {
            EV_LOGE("[viewer %llu] D3D11ImGuiRenderTarget init failed",
                static_cast<unsigned long long>(instance_id_));
            return false;
        }

        // Winsock (per-instance, system has internal refcount).
        if (!winsock_started_) {
            WSADATA wsa_data;
            const int wsa_err = ::WSAStartup(MAKEWORD(2, 2), &wsa_data);
            if (wsa_err != 0) {
                EV_LOGE("[viewer %llu] WSAStartup failed: %d",
                    static_cast<unsigned long long>(instance_id_), wsa_err);
                render_target_.Shutdown();
                return false;
            }
            winsock_started_ = true;
        }

        // Clear decoder queue / abort flags.
        // IMPORTANT: Reset() assumes no active ByteDataBlock/Writer.
        // (Init is not allowed while running_ == true).
        frame_q_.Reset();
        frame_q_.ResetAbort();
        q_packets_.store(0, std::memory_order_relaxed);

        perf_.q_len.store(0, std::memory_order_relaxed);
        perf_.q_max.store(0, std::memory_order_relaxed);

        {
            std::lock_guard<std::mutex> lock(tasks_mutex_);
            tasks_.clear();
        }

        connected_.store(false, std::memory_order_release);
        disconnected_.store(false, std::memory_order_release);
        stop_send_thread_.store(false, std::memory_order_release);

        want_frames_.Reset();
        want_frames_.SetRequestCallback([this](std::uint8_t count) {
            SendTask task;
            task.type = SendTaskType::kWantFrame;
            task.want_frame_count = count;
            EnqueueSendTask(task);
            });

        dispatcher_ = std::make_unique<PacketDispatcher>();
        SetupPacketDispatcher();

        std::string host = ip ? ip : "127.0.0.1";
        std::string pass = password ? password : "";
        if (port == 0) port = 64610;

        ViewerStreamConfig cfg;
        cfg.host = host;
        cfg.port = port;
        cfg.connect_timeout_s = 10;
        cfg.send_capacity = 8 * 1024 * 1024;
        cfg.recv_capacity = 8 * 1024 * 1024;
        cfg.password_utf8 = pass;

        cfg.on_packet_received = [this](const std::uint8_t* data, std::size_t size) {
            if (dispatcher_) dispatcher_->ProcessPacket(data, size);
            };

        cfg.on_connect = [this]() {
            EV_LOGI("[viewer %llu][net] connected", static_cast<unsigned long long>(instance_id_));
            connected_.store(true, std::memory_order_release);
            want_frames_.Prime();
            };

        cfg.on_disconnect = [this](int error_code) {
            EV_LOGW("[viewer %llu][net] disconnected, error_code=%d",
                static_cast<unsigned long long>(instance_id_), error_code);
            HandleDisconnect();
            };

        stream_ = std::make_unique<StreamViewer>(cfg);
        stream_ptr_ = stream_.get();

        // Start send thread.
        send_thread_ = std::thread(&EasyViewerImpl::SendThreadLoop, this);

        // Start stats + decode.
        running_.store(true, std::memory_order_release);
        stats_thread_ = std::thread(&EasyViewerImpl::StatsLoop, this);
        decode_thread_ = std::thread(&EasyViewerImpl::DecoderLoop, this);

        // Connect.
        if (!stream_->Connect()) {
            EV_LOGE("[viewer %llu] StreamViewer::Connect() failed, last_error=%d",
                static_cast<unsigned long long>(instance_id_), stream_->LastError());
            Shutdown();
            return false;
        }

        EV_LOGI("[viewer %llu] initialized (host=%s, port=%u)",
            static_cast<unsigned long long>(instance_id_), host.c_str(),
            static_cast<unsigned>(port));
        return true;
    }

    void Shutdown() {
        // Idempotent.
        running_.exchange(false, std::memory_order_acq_rel);

        StopDecoderQueue();

        stop_send_thread_.store(true, std::memory_order_release);
        tasks_cv_.notify_all();
        want_frames_.NotifyDisconnect();

        if (decode_thread_.joinable()) decode_thread_.join();
        if (stats_thread_.joinable()) stats_thread_.join();
        if (send_thread_.joinable()) send_thread_.join();

        if (stream_) {
            stream_->Shutdown();
            stream_.reset();
            stream_ptr_ = nullptr;
        }
        dispatcher_.reset();

        ff_h264_.Close();
        ff_hevc_.Close();
        ff_vp9_.Close();

        render_target_.Shutdown();

        {
            std::lock_guard<std::mutex> lock(frame_geom_.mutex);
            frame_geom_.width = 0;
            frame_geom_.height = 0;
            frame_geom_.draw_rect = RECT{ 0, 0, 0, 0 };
        }
        {
            std::lock_guard<std::mutex> lock(uv_.mutex);
            uv_.u0 = 0.0f;
            uv_.v0 = 0.0f;
            uv_.u1 = 1.0f;
            uv_.v1 = 1.0f;
        }

        if (winsock_started_) {
            ::WSACleanup();
            winsock_started_ = false;
        }

        EV_LOGI("[viewer %llu] shutdown complete", static_cast<unsigned long long>(instance_id_));
    }

    ID3D11ShaderResourceView* GetSRV(int* out_w, int* out_h) {
        return render_target_.GetLatestSRV(out_w, out_h);
    }

    void EndGuiFrame() {
        return render_target_.EndGuiFrame();
    }

    void SetDrawRect(float x0, float y0, float x1, float y1) {
        std::lock_guard<std::mutex> lock(frame_geom_.mutex);
        frame_geom_.draw_rect.left = static_cast<LONG>(std::lround(x0));
        frame_geom_.draw_rect.top = static_cast<LONG>(std::lround(y0));
        frame_geom_.draw_rect.right = static_cast<LONG>(std::lround(x1));
        frame_geom_.draw_rect.bottom = static_cast<LONG>(std::lround(y1));
    }

    void SetUV(float u0, float v0, float u1, float v1) {
        std::lock_guard<std::mutex> lock(uv_.mutex);
        uv_.u0 = u0;
        uv_.v0 = v0;
        uv_.u1 = u1;
        uv_.v1 = v1;
    }

    void OnWndProc(HWND /*hwnd*/, UINT msg, WPARAM wparam, LPARAM lparam) {
        if (!allow_input_.load(std::memory_order_relaxed)) return;

        switch (msg) {
        case WM_MOUSEMOVE:
        case WM_LBUTTONDOWN:
        case WM_LBUTTONUP:
        case WM_RBUTTONDOWN:
        case WM_RBUTTONUP:
        case WM_MBUTTONDOWN:
        case WM_MBUTTONUP:
        case WM_XBUTTONDOWN:
        case WM_XBUTTONUP:
        case WM_MOUSEWHEEL:
        case WM_MOUSEHWHEEL:
            EnqueueMouseFromWndProc(msg, wparam, lparam);
            return;

        case WM_KEYDOWN:
        case WM_SYSKEYDOWN:
            EnqueueKeyFromWndProc(static_cast<UINT>(wparam), true);
            return;

        case WM_KEYUP:
        case WM_SYSKEYUP:
            EnqueueKeyFromWndProc(static_cast<UINT>(wparam), false);
            return;

        default:
            break;
        }
    }

    void SetInputEnabled(bool input_enabled) {
        allow_input_.store(input_enabled, std::memory_order_relaxed);
    }

    bool GetStats(ViewerStats* out_stats) const {
        if (out_stats == nullptr) return false;
        if (!running_.load(std::memory_order_relaxed)) return false;

        out_stats->avg_fps = stat_avg_fps_.load(std::memory_order_relaxed);
        out_stats->avg_mb_s = stat_avg_mbs_.load(std::memory_order_relaxed);
        out_stats->mb_sent = stat_mb_sent_.load(std::memory_order_relaxed);
        out_stats->mb_got = stat_mb_got_.load(std::memory_order_relaxed);
        out_stats->frames_total = frames_presented_.load(std::memory_order_relaxed);
        out_stats->q_len = perf_.q_len.load(std::memory_order_relaxed);
        out_stats->q_max = perf_.q_max.load(std::memory_order_relaxed);
        return true;
    }

private:
    void ResetPerfAndStats() {
        perf_.ns_qwait.store(0, std::memory_order_relaxed);
        perf_.cnt_qwait.store(0, std::memory_order_relaxed);
        perf_.ns_qlat.store(0, std::memory_order_relaxed);
        perf_.cnt_qlat.store(0, std::memory_order_relaxed);
        perf_.ns_send.store(0, std::memory_order_relaxed);
        perf_.cnt_send.store(0, std::memory_order_relaxed);
        perf_.ns_recv.store(0, std::memory_order_relaxed);
        perf_.cnt_recv.store(0, std::memory_order_relaxed);
        perf_.ns_vp.store(0, std::memory_order_relaxed);
        perf_.cnt_vp.store(0, std::memory_order_relaxed);
        perf_.ns_present.store(0, std::memory_order_relaxed);
        perf_.cnt_present.store(0, std::memory_order_relaxed);
        perf_.q_len.store(0, std::memory_order_relaxed);
        perf_.q_max.store(0, std::memory_order_relaxed);

        frames_presented_.store(0, std::memory_order_relaxed);
        logs_.store(0, std::memory_order_relaxed);
        mouse_.store(0, std::memory_order_relaxed);
        keys_.store(0, std::memory_order_relaxed);
        bytes_recv_.store(0, std::memory_order_relaxed);
        bytes_sent_.store(0, std::memory_order_relaxed);

        stat_avg_fps_.store(0.0, std::memory_order_relaxed);
        stat_avg_mbs_.store(0.0, std::memory_order_relaxed);
        stat_mb_sent_.store(0.0, std::memory_order_relaxed);
        stat_mb_got_.store(0.0, std::memory_order_relaxed);

        dropped_unknown_codec_.store(0, std::memory_order_relaxed);
    }

    void UpdateQMax(std::size_t v) {
        std::uint64_t cur = perf_.q_max.load(std::memory_order_relaxed);
        while (v > cur && !perf_.q_max.compare_exchange_weak(cur, v)) {
        }
    }

    // ---------------- Decoder queue ----------------
    void StopDecoderQueue() {
        // Abort blocks Wait() and StartWriteSession().
        frame_q_.AbortWaits();

        // Stats become irrelevant after stop; clamp to 0 so UI doesn't show garbage.
        q_packets_.store(0, std::memory_order_relaxed);
        perf_.q_len.store(0, std::memory_order_relaxed);
    }

    // ---------------- Threads ----------------
    void DecoderLoop() {
        ::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);

        if (!ff_h264_.EnsureInit(render_target_.Device(), render_target_.Context())) {
            HandleDisconnect();
            return;
        }
        if (!ff_hevc_.EnsureInit(render_target_.Device(), render_target_.Context())) {
            HandleDisconnect();
            return;
        }
        if (!ff_vp9_.EnsureInit(render_target_.Device(), render_target_.Context())) {
            HandleDisconnect();
            return;
        }

        while (true) {
            const auto t0 = Clock::now();
            ByteStreamQueue::ByteDataBlock block = frame_q_.Wait();
            const auto t1 = Clock::now();

            perf_.ns_qwait.fetch_add(ev::NsFrom(t1 - t0), std::memory_order_relaxed);
            perf_.cnt_qwait.fetch_add(1, std::memory_order_relaxed);

            // Aborted => exit.
            if (!block) {
                break;
            }

            // Update q_len (safe clamp against underflow).
            {
                const std::uint64_t prev = q_packets_.fetch_sub(1, std::memory_order_relaxed);
                if (prev == 0) {
                    // Underflow correction (can happen if stop/reset races; keep stats sane).
                    q_packets_.store(0, std::memory_order_relaxed);
                    perf_.q_len.store(0, std::memory_order_relaxed);
                }
                else {
                    perf_.q_len.store(prev - 1, std::memory_order_relaxed);
                }
            }

            if (block.size() < sizeof(FrameQueueHeader)) {
                // Corrupted/empty packet; release and continue.
                block.Release();
                continue;
            }

            FrameQueueHeader hdr{};
            std::memcpy(&hdr, block.data(), sizeof(hdr));

            if (hdr.magic != kFrameQueueMagic) {
                // Not our packet; drop.
                block.Release();
                continue;
            }

            const std::size_t payload_size = static_cast<std::size_t>(hdr.payload_size);
            const std::size_t need = sizeof(FrameQueueHeader) + payload_size;

            if (payload_size == 0 || need > block.size()) {
                // Corrupted size; drop.
                block.Release();
                continue;
            }

            // Queue latency stats (now - enq).
            {
                const std::uint64_t now_ns = ev::NsFrom(Clock::now().time_since_epoch());
                const std::uint64_t qlat_ns = (now_ns >= hdr.enq_ns) ? (now_ns - hdr.enq_ns) : 0;
                perf_.ns_qlat.fetch_add(qlat_ns, std::memory_order_relaxed);
                perf_.cnt_qlat.fetch_add(1, std::memory_order_relaxed);
            }

            const std::uint8_t* payload = block.data() + sizeof(FrameQueueHeader);

            if (hdr.fourcc == FourccH264()) {
                ff_h264_.DecodePacketAndPresent(payload, payload_size, hdr.ts_us);
                block.Release();
                continue;
            }
            if (hdr.fourcc == FourccHevc()) {
                ff_hevc_.DecodePacketAndPresent(payload, payload_size, hdr.ts_us);
                block.Release();
                continue;
            }
            if (hdr.fourcc == FourccVp90()) {
                ff_vp9_.DecodePacketAndPresent(payload, payload_size, hdr.ts_us);
                block.Release();
                continue;
            }

            dropped_unknown_codec_.fetch_add(1, std::memory_order_relaxed);

            EV_LOGW("[viewer %llu][decoder] dropping unknown fourcc=0x%08X, size=%zu",
                static_cast<unsigned long long>(instance_id_),
                static_cast<unsigned>(hdr.fourcc), payload_size);

            block.Release();
        }
    }

    void StatsLoop() {
        auto last = Clock::now();

        std::uint64_t p_frames = 0;
        std::uint64_t p_logs = 0;
        std::uint64_t p_mouse = 0;
        std::uint64_t p_keys = 0;
        std::uint64_t p_bytes_recv = 0;
        std::uint64_t p_bytes_sent = 0;

        struct Snap {
            std::uint64_t ns = 0;
            std::uint64_t cnt = 0;
        };

        auto diff_avg_ms = [](std::atomic<std::uint64_t>& ns,
            std::atomic<std::uint64_t>& cnt,
            Snap* s) -> double {
                const std::uint64_t n = ns.load(std::memory_order_relaxed);
                const std::uint64_t c = cnt.load(std::memory_order_relaxed);
                const std::uint64_t dn = n - s->ns;
                const std::uint64_t dc = c - s->cnt;
                s->ns = n;
                s->cnt = c;
                return dc ? ((static_cast<double>(dn) / 1e6) / static_cast<double>(dc)) : 0.0;
            };

        Snap s_qwait{}, s_qlat{}, s_send{}, s_recv{}, s_vp{}, s_present{};

        while (running_.load(std::memory_order_relaxed)) {
            std::this_thread::sleep_for(std::chrono::seconds(2));

            const auto now = Clock::now();
            double dt = std::chrono::duration<double>(now - last).count();
            if (dt <= 1e-9) dt = 1e-9;
            last = now;

            const std::uint64_t f = frames_presented_.load(std::memory_order_relaxed);
            const std::uint64_t l = logs_.load(std::memory_order_relaxed);
            const std::uint64_t m = mouse_.load(std::memory_order_relaxed);
            const std::uint64_t k = keys_.load(std::memory_order_relaxed);

            const std::uint64_t df = f - p_frames;
            const std::uint64_t dl = l - p_logs;
            const std::uint64_t dm = m - p_mouse;
            const std::uint64_t dk = k - p_keys;

            p_frames = f;
            p_logs = l;
            p_mouse = m;
            p_keys = k;

            const double fps = static_cast<double>(df) / dt;

            const double ms_qwait = diff_avg_ms(perf_.ns_qwait, perf_.cnt_qwait, &s_qwait);
            const double ms_qlat = diff_avg_ms(perf_.ns_qlat, perf_.cnt_qlat, &s_qlat);
            const double ms_send = diff_avg_ms(perf_.ns_send, perf_.cnt_send, &s_send);
            const double ms_recv = diff_avg_ms(perf_.ns_recv, perf_.cnt_recv, &s_recv);
            const double ms_vp = diff_avg_ms(perf_.ns_vp, perf_.cnt_vp, &s_vp);
            const double ms_pres = diff_avg_ms(perf_.ns_present, perf_.cnt_present, &s_present);

            const std::uint64_t qlen = perf_.q_len.load(std::memory_order_relaxed);
            const std::uint64_t qmax = perf_.q_max.load(std::memory_order_relaxed);

            const std::uint64_t br = bytes_recv_.load(std::memory_order_relaxed);
            const std::uint64_t bs = bytes_sent_.load(std::memory_order_relaxed);

            const std::uint64_t dbr = br - p_bytes_recv;
            const std::uint64_t dbs = bs - p_bytes_sent;

            p_bytes_recv = br;
            p_bytes_sent = bs;

            const double mb_recv_total = static_cast<double>(br) / (1024.0 * 1024.0);
            const double mb_sent_total = static_cast<double>(bs) / (1024.0 * 1024.0);
            const double mbps = (static_cast<double>(dbr) / (1024.0 * 1024.0)) / dt;

            stat_avg_fps_.store(fps, std::memory_order_relaxed);
            stat_avg_mbs_.store(mbps, std::memory_order_relaxed);
            stat_mb_got_.store(mb_recv_total, std::memory_order_relaxed);
            stat_mb_sent_.store(mb_sent_total, std::memory_order_relaxed);

            std::printf(
                "[viewer %llu][2s] FPS=%.1f Qlen=%llu Qmax=%llu "
                "ms: Qwait=%.3f Qlat=%.3f Send=%.3f Recv=%.3f VP=%.3f Present=%.3f "
                "LOGS=%llu MOUSE=%llu KEYS=%llu MBps=%.2f MB(sent)=%.1f MB(got)=%.1f\n",
                static_cast<unsigned long long>(instance_id_), fps,
                static_cast<unsigned long long>(qlen),
                static_cast<unsigned long long>(qmax), ms_qwait, ms_qlat, ms_send, ms_recv,
                ms_vp, ms_pres, static_cast<unsigned long long>(dl),
                static_cast<unsigned long long>(dm),
                static_cast<unsigned long long>(dk), mbps, mb_sent_total, mb_recv_total);
            std::fflush(stdout);

            (void)dbs;
        }
    }

    void SendThreadLoop() {
        EV_LOGI("[viewer %llu] send thread started", static_cast<unsigned long long>(instance_id_));

        while (true) {
            SendTask task;
            {
                std::unique_lock<std::mutex> lock(tasks_mutex_);
                tasks_cv_.wait(lock, [this] {
                    return stop_send_thread_.load(std::memory_order_acquire) || !tasks_.empty();
                    });

                if (stop_send_thread_.load(std::memory_order_acquire) && tasks_.empty()) {
                    break;
                }

                if (tasks_.empty()) continue;

                task = tasks_.front();
                tasks_.pop_front();
            }

            if (stream_ptr_ == nullptr || stream_ == nullptr || !stream_->IsConnected() ||
                dispatcher_ == nullptr) {
                continue;
            }

            switch (task.type) {
            case SendTaskType::kMouse: {
                (void)dispatcher_->SendMouse(*stream_ptr_, task.mouse_x, task.mouse_y,
                    task.mouse_wheel, task.mouse_flags);
                break;
            }
            case SendTaskType::kKeyboard: {
                (void)dispatcher_->SendKeyboard(*stream_ptr_, task.key_vk, task.key_scan,
                    task.key_is_down);
                break;
            }
            case SendTaskType::kWantFrame: {
                (void)dispatcher_->SendWantFrame(*stream_ptr_, task.want_frame_count);
                break;
            }
            default:
                break;
            }
        }

        EV_LOGI("[viewer %llu] send thread exiting", static_cast<unsigned long long>(instance_id_));
    }

    // ---------------- Packet handling ----------------
    void SetupPacketDispatcher() {
        if (!dispatcher_) return;

        // Send packets.
        dispatcher_->RegisterPacket(EasyPacketType::kWantFrame, EasyPacketDirection::kSend,
            std::function<std::unique_ptr<IEasyPacket>()>(),
            PacketCallbackFn());
        dispatcher_->RegisterPacket(EasyPacketType::kMouse, EasyPacketDirection::kSend,
            std::function<std::unique_ptr<IEasyPacket>()>(),
            PacketCallbackFn());
        dispatcher_->RegisterPacket(EasyPacketType::kKeyboard, EasyPacketDirection::kSend,
            std::function<std::unique_ptr<IEasyPacket>()>(),
            PacketCallbackFn());

        // Recv packets.
        dispatcher_->RegisterPacket(
            EasyPacketType::kFrame, EasyPacketDirection::kRecv,
            []() { return std::make_unique<FramePacket>(); },
            [this](const IEasyPacket& packet) {
                const auto& frame = static_cast<const FramePacket&>(packet);
                OnFramePacket(frame);
            });

        dispatcher_->RegisterPacket(
            EasyPacketType::kLog, EasyPacketDirection::kRecv,
            []() { return std::make_unique<LogPacket>(); },
            [this](const IEasyPacket& packet) {
                const auto& log = static_cast<const LogPacket&>(packet);
                OnLogPacket(log);
            });
    }

    void OnFramePacket(const FramePacket& frame) {
        if (frame.data_ == nullptr || frame.data_size_ == 0) {
            EV_LOGW("[viewer %llu] received empty frame packet",
                static_cast<unsigned long long>(instance_id_));
            return;
        }

        want_frames_.NotifyGotFrame();

        // Count received bytes независимо от того, удалось ли поставить в очередь
        // (это реально "получено из сети").
        bytes_recv_.fetch_add(frame.data_size_, std::memory_order_relaxed);

        const std::size_t payload_size = frame.data_size_;
        const std::size_t total_size = sizeof(FrameQueueHeader) + payload_size;

        // Can't fit into 8MB queue -> drop (or increase kDecoderQueueBytes).
        if (total_size > kDecoderQueueBytes) {
            EV_LOGW("[viewer %llu] frame too big for ByteStreamQueue: payload=%zu total=%zu (limit=%zu) fourcc=0x%08X",
                static_cast<unsigned long long>(instance_id_),
                payload_size, total_size, kDecoderQueueBytes,
                static_cast<unsigned>(frame.codec_fourcc_));
            return;
        }

        // Reserve one packet in the fixed buffer (may block if queue is full).
        ByteStreamQueue::ByteStreamWriter writer = frame_q_.StartWriteSession(total_size);
        if (!writer.IsValid()) {
            // Aborted (shutdown/disconnect) => just drop.
            return;
        }

        FrameQueueHeader hdr{};
        hdr.magic = kFrameQueueMagic;
        hdr.fourcc = frame.codec_fourcc_;
        hdr.w = frame.width_;
        hdr.h = frame.height_;
        hdr.ts_us = frame.timestamp_us_;
        hdr.enq_ns = ev::NsFrom(Clock::now().time_since_epoch());
        hdr.payload_size = static_cast<std::uint32_t>(payload_size);
        hdr.reserved = 0;

        // Write header+payload in one contiguous copy.
        std::size_t max_len = 0;
        std::uint8_t* dst = writer.AcquireWriteBuffer(&max_len);

        if (dst == nullptr || max_len < total_size) {
            // Should never happen, but to avoid leaking a "reserved" segment forever,
            // we Signal() an empty/corrupted packet which will be dropped by decoder.
            EV_LOGW("[viewer %llu] ByteStreamQueue writer buffer too small (max=%zu need=%zu) -> signalling empty",
                static_cast<unsigned long long>(instance_id_), max_len, total_size);
            writer.Signal();
            return;
        }

        std::memcpy(dst, &hdr, sizeof(hdr));
        std::memcpy(dst + sizeof(hdr), frame.data_, payload_size);
        (void)writer.Commit(total_size);

        // Publish packet to consumer.
        writer.Signal();

        // Update q stats.
        const std::uint64_t q_now = q_packets_.fetch_add(1, std::memory_order_relaxed) + 1;
        perf_.q_len.store(q_now, std::memory_order_relaxed);
        UpdateQMax(static_cast<std::size_t>(q_now));
    }

    void OnLogPacket(const LogPacket& /*log*/) {
        logs_.fetch_add(1, std::memory_order_relaxed);
        bytes_recv_.fetch_add(sizeof(std::uint64_t), std::memory_order_relaxed);
    }

    void HandleDisconnect() {
        disconnected_.store(true, std::memory_order_release);

        stop_send_thread_.store(true, std::memory_order_release);
        tasks_cv_.notify_all();

        want_frames_.NotifyDisconnect();

        running_.store(false, std::memory_order_release);
        StopDecoderQueue();
    }

    // ---------------- Input mapping ----------------
    bool WindowToFrame(int x_win, int y_win, int* x_frame, int* y_frame) {
        if (x_frame) *x_frame = 0;
        if (y_frame) *y_frame = 0;

        std::lock_guard<std::mutex> lk(frame_geom_.mutex);
        std::lock_guard<std::mutex> lk2(uv_.mutex);

        if (frame_geom_.width <= 0 || frame_geom_.height <= 0) return false;

        const RECT dr = frame_geom_.draw_rect;
        if (dr.right <= dr.left || dr.bottom <= dr.top) return false;

        if (x_win < dr.left || x_win >= dr.right || y_win < dr.top || y_win >= dr.bottom) {
            return false;
        }

        const float u_clip = float(x_win - dr.left) / float(dr.right - dr.left);
        const float v_clip = float(y_win - dr.top) / float(dr.bottom - dr.top);

        const float u_frame = uv_.u0 + u_clip * (uv_.u1 - uv_.u0);
        const float v_frame = uv_.v0 + v_clip * (uv_.v1 - uv_.v0);

        int xf = int(u_frame * frame_geom_.width + 0.5f);
        int yf = int(v_frame * frame_geom_.height + 0.5f);

        xf = std::clamp(xf, 0, frame_geom_.width - 1);
        yf = std::clamp(yf, 0, frame_geom_.height - 1);

        if (x_frame) *x_frame = xf;
        if (y_frame) *y_frame = yf;
        return true;
    }

    void EnqueueMouseFromWndProc(DWORD msg, WPARAM wparam, LPARAM lparam) {
        const int x_win = GET_X_LPARAM(lparam);
        const int y_win = GET_Y_LPARAM(lparam);

        int xf = 0;
        int yf = 0;
        if (!WindowToFrame(x_win, y_win, &xf, &yf)) return;

        SendTask task;
        task.type = SendTaskType::kMouse;
        task.mouse_x = xf;
        task.mouse_y = yf;

        switch (msg) {
        case WM_MOUSEMOVE:
            task.mouse_flags = MOUSEEVENTF_MOVE;
            break;
        case WM_LBUTTONDOWN:
            task.mouse_flags = MOUSEEVENTF_LEFTDOWN;
            break;
        case WM_LBUTTONUP:
            task.mouse_flags = MOUSEEVENTF_LEFTUP;
            break;
        case WM_RBUTTONDOWN:
            task.mouse_flags = MOUSEEVENTF_RIGHTDOWN;
            break;
        case WM_RBUTTONUP:
            task.mouse_flags = MOUSEEVENTF_RIGHTUP;
            break;
        case WM_MBUTTONDOWN:
            task.mouse_flags = MOUSEEVENTF_MIDDLEDOWN;
            break;
        case WM_MBUTTONUP:
            task.mouse_flags = MOUSEEVENTF_MIDDLEUP;
            break;
        case WM_XBUTTONDOWN:
            task.mouse_flags = MOUSEEVENTF_XDOWN;
            task.mouse_wheel = (HIWORD(wparam) == XBUTTON2) ? 2 : 1;
            break;
        case WM_XBUTTONUP:
            task.mouse_flags = MOUSEEVENTF_XUP;
            task.mouse_wheel = (HIWORD(wparam) == XBUTTON2) ? 2 : 1;
            break;
        case WM_MOUSEWHEEL:
            task.mouse_flags = MOUSEEVENTF_WHEEL;
            task.mouse_wheel = GET_WHEEL_DELTA_WPARAM(wparam);
            break;
        case WM_MOUSEHWHEEL:
            task.mouse_flags = MOUSEEVENTF_HWHEEL;
            task.mouse_wheel = GET_WHEEL_DELTA_WPARAM(wparam);
            break;
        default:
            return;
        }

        EnqueueSendTask(task);

        mouse_.fetch_add(1, std::memory_order_relaxed);
        bytes_sent_.fetch_add(32, std::memory_order_relaxed);
    }

    void EnqueueKeyFromWndProc(UINT vk, bool down) {
        SendTask task;
        task.type = SendTaskType::kKeyboard;
        task.key_vk = static_cast<std::uint16_t>(vk);
        task.key_scan = static_cast<std::uint16_t>(::MapVirtualKey(vk, MAPVK_VK_TO_VSC));
        task.key_is_down = down ? 1 : 0;

        EnqueueSendTask(task);

        keys_.fetch_add(1, std::memory_order_relaxed);
        bytes_sent_.fetch_add(16, std::memory_order_relaxed);
    }

    void EnqueueSendTask(const SendTask& task) {
        {
            std::lock_guard<std::mutex> lock(tasks_mutex_);
            if (stop_send_thread_.load(std::memory_order_acquire)) return;
            tasks_.push_back(task);
        }
        tasks_cv_.notify_one();
    }

    // ---------------- State ----------------
    const std::uint64_t instance_id_;

    ev::FrameGeom frame_geom_;
    ev::UvRect uv_;
    ev::PerfAgg perf_;

    std::atomic<bool> running_{ false };

    std::atomic<std::uint64_t> frames_presented_{ 0 };
    std::atomic<std::uint64_t> logs_{ 0 };
    std::atomic<std::uint64_t> mouse_{ 0 };
    std::atomic<std::uint64_t> keys_{ 0 };

    std::atomic<std::uint64_t> bytes_recv_{ 0 };
    std::atomic<std::uint64_t> bytes_sent_{ 0 };

    std::atomic<bool> allow_input_{ true };

    std::atomic<double> stat_avg_fps_{ 0.0 };
    std::atomic<double> stat_avg_mbs_{ 0.0 };
    std::atomic<double> stat_mb_sent_{ 0.0 };
    std::atomic<double> stat_mb_got_{ 0.0 };

    ev::D3D11ImGuiRenderTarget render_target_;

    // Decoder queue (ByteStreamQueue, fixed 8MB buffer, no per-frame allocations).
    ByteStreamQueue frame_q_{ kDecoderQueueBytes, kDecoderQueueMaxPackets };

    // Approx packet count for stats (q_len/q_max). It is not required for correctness.
    std::atomic<std::uint64_t> q_packets_{ 0 };

    // Decoders.
    ev::FFVideoDecoder ff_h264_;
    ev::FFVideoDecoder ff_hevc_;
    ev::FFVideoDecoder ff_vp9_;

    std::atomic<int> dropped_unknown_codec_{ 0 };

    std::thread stats_thread_;
    std::thread decode_thread_;

    // Network.
    std::unique_ptr<PacketDispatcher> dispatcher_;
    std::unique_ptr<StreamViewer> stream_;
    IStreamBase* stream_ptr_ = nullptr;

    std::atomic<bool> connected_{ false };
    std::atomic<bool> disconnected_{ false };
    std::atomic<bool> stop_send_thread_{ false };

    std::mutex tasks_mutex_;
    std::condition_variable tasks_cv_;
    std::deque<SendTask> tasks_;
    WantFrameBatchCounter want_frames_;
    std::thread send_thread_;

    bool winsock_started_ = false;
};

// ============================================================================
// EasyViewer public wrapper.
// ============================================================================
EasyViewer::EasyViewer() : impl_(std::make_unique<EasyViewerImpl>()) {}

EasyViewer::~EasyViewer() { Shutdown(); }

EasyViewer::EasyViewer(EasyViewer&&) noexcept = default;
EasyViewer& EasyViewer::operator=(EasyViewer&&) noexcept = default;

bool EasyViewer::Init(ID3D11Device* device,
    ID3D11DeviceContext* context,
    HWND hwnd,
    const char* ip,
    std::uint16_t port,
    const char* password) {
    if (!impl_) return false;
    return impl_->Init(device, context, hwnd, ip, port, password);
}

void EasyViewer::Shutdown() {
    if (!impl_) return;
    impl_->Shutdown();
}

ID3D11ShaderResourceView* EasyViewer::GetSRV(int* out_w, int* out_h) {
    if (!impl_) return nullptr;
    return impl_->GetSRV(out_w, out_h);
}

void EasyViewer::EndGuiFrame() {
    if (!impl_) return;
    return impl_->EndGuiFrame();
}

void EasyViewer::SetDrawRect(float x0, float y0, float x1, float y1) {
    if (!impl_) return;
    impl_->SetDrawRect(x0, y0, x1, y1);
}

void EasyViewer::SetUV(float u0, float v0, float u1, float v1) {
    if (!impl_) return;
    impl_->SetUV(u0, v0, u1, v1);
}

void EasyViewer::OnWndProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    if (!impl_) return;
    impl_->OnWndProc(hwnd, msg, wparam, lparam);
}

void EasyViewer::SetInputEnabled(bool input_enabled) {
    if (!impl_) return;
    impl_->SetInputEnabled(input_enabled);
}

bool EasyViewer::GetStats(ViewerStats* out_stats) const {
    if (!impl_) return false;
    return impl_->GetStats(out_stats);
}
