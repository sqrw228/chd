// net_transport.cpp
#define NOMINMAX
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif
#define _CRT_SECURE_NO_WARNINGS

#include "net_transport.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#define FD_SETSIZE 1024
#include <ws2tcpip.h>
#include <mstcpip.h>

#pragma comment(lib, "Ws2_32.lib")
#else
#error "Windows only"
#endif

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <limits>
#include <utility>

// ------------------------ Низкоуровневые net_* helpers ----------------------

int net_set_nonblock(SOCKET s) {
    u_long nb = 1;
    return ioctlsocket(s, FIONBIO, &nb);
}

void net_closesock(SOCKET s) {
    if (s != INVALID_SOCKET) {
        closesocket(s);
    }
}

int net_select_rw(SOCKET /*maxfd*/,
    fd_set* rf,
    fd_set* wf,
    timeval* tv,
    fd_set* ef) {
    // На Windows первый аргумент select игнорируется.
    return select(0, rf, wf, ef, tv);
}

void net_tune_socket(SOCKET s) {
    int one = 1;
    (void)setsockopt(s, IPPROTO_TCP, TCP_NODELAY,
        reinterpret_cast<const char*>(&one), sizeof(one));

    BOOL ka = TRUE;
    (void)setsockopt(s, SOL_SOCKET, SO_KEEPALIVE,
        reinterpret_cast<const char*>(&ka), sizeof(ka));

    constexpr int kSockBufSize = 128 * 1024;
    (void)setsockopt(s, SOL_SOCKET, SO_SNDBUF,
        reinterpret_cast<const char*>(&kSockBufSize),
        sizeof(kSockBufSize));
    (void)setsockopt(s, SOL_SOCKET, SO_RCVBUF,
        reinterpret_cast<const char*>(&kSockBufSize),
        sizeof(kSockBufSize));

#ifdef SIO_KEEPALIVE_VALS
    DWORD bytes = 0;
    tcp_keepalive ka_in{};
    ka_in.onoff = TRUE;
    ka_in.keepalivetime = 60'000;      // 60 сек бездействия
    ka_in.keepaliveinterval = 10'000;  // 10 сек между пробами
    (void)WSAIoctl(s, SIO_KEEPALIVE_VALS, &ka_in, sizeof(ka_in),
        nullptr, 0, &bytes, nullptr, nullptr);
#endif
}

void net_tcp_shutdown(SOCKET s) {
    if (s != INVALID_SOCKET) {
        shutdown(s, SD_BOTH);
    }
}

int net_nb_send(SOCKET s, const void* buf, int len) {
    if (len <= 0) {
        return 0;
    }
    if (!buf) {
        return -1;
    }

    int n = send(s, static_cast<const char*>(buf), len, 0);
    if (n > 0) {
        return n;
    }
    if (n == 0) {
        return -1;  // трактуем как разрыв
    }

    int e = WSAGetLastError();
    return (e == WSAEWOULDBLOCK) ? 0 : -1;
}

int net_nb_recv(SOCKET s, void* buf, int len) {
    if (len <= 0) {
        return 0;
    }
    if (!buf) {
        return -1;
    }

    int n = recv(s, static_cast<char*>(buf), len, 0);
    if (n > 0) {
        return n;
    }
    if (n == 0) {
        return -1;  // graceful close
    }

    int e = WSAGetLastError();
    return (e == WSAEWOULDBLOCK) ? 0 : -1;
}

int net_poll_socket(SOCKET s,
    int timeout_usec,
    bool want_read,
    bool want_write,
    bool* can_read,
    bool* can_write) {
    if (can_read) {
        *can_read = false;
    }
    if (can_write) {
        *can_write = false;
    }
    if (s == INVALID_SOCKET) {
        return -1;
    }

    fd_set rf;
    fd_set wf;
    fd_set ef;
    FD_ZERO(&rf);
    FD_ZERO(&wf);
    FD_ZERO(&ef);

    if (want_read) {
        FD_SET(s, &rf);
    }
    if (want_write) {
        FD_SET(s, &wf);
    }
    FD_SET(s, &ef);  // мониторим ошибки

    timeval tv{};
    tv.tv_sec = timeout_usec / 1'000'000;
    tv.tv_usec = timeout_usec % 1'000'000;

    int n =
        net_select_rw(s, want_read ? &rf : nullptr, want_write ? &wf : nullptr,
            &tv, &ef);
    if (n < 0) {
        int e = WSAGetLastError();
        if (e == WSAEINTR) {
            return 0;  // повторим
        }
        return -1;
    }

    if (can_read) {
        *can_read = want_read ? (FD_ISSET(s, &rf) != 0) : false;
    }
    if (can_write) {
        *can_write = want_write ? (FD_ISSET(s, &wf) != 0) : false;
    }

    if (FD_ISSET(s, &ef)) {
        int soerr = 0;
        int slen = sizeof(soerr);
        if (getsockopt(s, SOL_SOCKET, SO_ERROR,
            reinterpret_cast<char*>(&soerr), &slen) == SOCKET_ERROR) {
            soerr = WSAGetLastError();
        }
        if (soerr != 0) {
            return -1;
        }
    }

    return 0;
}

// ------------------------------ NetTransport --------------------------------

namespace {

    constexpr std::size_t kNetFlushMaxChunk = 128u * 1024u;
    constexpr int kNetPollTimeoutUsec = 1'000;  // 1 ms

    constexpr std::size_t kNetHeaderSize = sizeof(uint32_t) * 2;
    constexpr uint32_t kNetMagic = 0x01020304u;

    // Условный код "протокольной ошибки" для error_code_.
    constexpr int kProtoErrorCode = WSAEPROTONOSUPPORT;

    // Сколько сегментов (пакетов) максимум держим в очереди входящих payload'ов.
    constexpr std::size_t kRecvQueueMaxPackets = 1024;

}  // namespace

NetTransport::NetTransport(const NetConfig& config)
    : host_(config.host),
    port_(config.port),
    connect_timeout_s_(config.connect_timeout_s),
    socket_(INVALID_SOCKET),
    send_buf_(config.send_capacity),
    max_payload_size_(config.recv_capacity),
    recv_queue_(config.recv_capacity > 0 ? config.recv_capacity : 1,
        kRecvQueueMaxPackets),
    received_data_preprocessor(config.received_data_preprocessor),
    on_data_received_(config.on_data_received),
    preform_handshake_(config.preform_handshake),
    on_connect_(config.on_connect),
    on_disconnect_(config.on_disconnect) {
    if (max_payload_size_ == 0) {
        // Конфигурация с нулевым recv_capacity не имеет смысла.
        error_code_.store(WSAENOBUFS, std::memory_order_release);
    }
}

NetTransport::~NetTransport() {
    Shutdown();
}

bool NetTransport::preformConnection() {
    if (IsRunning()) {
        // Уже подключены и поток работает.
        return true;
    }

    // Останавливаем и дожидаемся старых потоков (если были).
    if (network_thread_.joinable()) {
        network_thread_.join();
    }
    if (recv_thread_.joinable()) {
        recv_queue_.AbortWaits();
        recv_thread_.join();
    }

    // Сбрасываем исходящий и входящий буферы.
    send_buf_.Reset();
    send_buf_.ResetAbort();

    recv_queue_.Reset();
    recv_queue_.ResetAbort();

    current_recv_writer_ = ByteStreamQueue::ByteStreamWriter();

    header_bytes_read_ = 0;
    current_payload_size_ = 0;
    recv_bytes_used_ = 0;

    if (host_.empty() || port_ == 0) {
        return false;
    }

    // На всякий случай закрываем предыдущий сокет, если он остался.
    if (socket_ != INVALID_SOCKET) {
        net_closesock(socket_);
        socket_ = INVALID_SOCKET;
    }

    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;

    addrinfo* res = nullptr;
    char port_str[16];
    std::snprintf(port_str, sizeof(port_str), "%u", port_);

    if (getaddrinfo(host_.c_str(), port_str, &hints, &res) != 0 || !res) {
        error_code_.store(WSAHOST_NOT_FOUND, std::memory_order_release);
        return false;
    }

    const ULONGLONG deadline_ms =
        (connect_timeout_s_ >= 0)
        ? (GetTickCount64() +
            static_cast<ULONGLONG>(connect_timeout_s_) * 1000ULL)
        : 0ULL;

    SOCKET connected = INVALID_SOCKET;
    int last_err = 0;

    for (addrinfo* ai = res; ai != nullptr; ai = ai->ai_next) {
        SOCKET s = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (s == INVALID_SOCKET) {
            last_err = WSAGetLastError();
            continue;
        }

        // Для таймаута используем неблокирующий connect + select.
        if (net_set_nonblock(s) == SOCKET_ERROR) {
            last_err = WSAGetLastError();
            net_closesock(s);
            continue;
        }

        int rc = connect(s, ai->ai_addr, static_cast<int>(ai->ai_addrlen));
        if (rc == 0) {
            // Немедленный успех.
            u_long nb0 = 0;
            (void)ioctlsocket(s, FIONBIO, &nb0);  // обратно в блокирующий
            connected = s;
            break;
        }

        const int err = WSAGetLastError();
        if (err != WSAEWOULDBLOCK && err != WSAEINPROGRESS && err != WSAEALREADY) {
            last_err = err;
            net_closesock(s);
            continue;
        }

        // Ждём завершения connect: успех -> writefds, ошибка -> exceptfds.
        for (;;) {
            DWORD wait_ms = 50;
            if (connect_timeout_s_ >= 0) {
                const ULONGLONG now = GetTickCount64();
                if (now >= deadline_ms) {
                    last_err = WSAETIMEDOUT;
                    net_closesock(s);
                    s = INVALID_SOCKET;
                    break;
                }
                const ULONGLONG remain = deadline_ms - now;
                wait_ms = (remain > 50ULL) ? 50U : static_cast<DWORD>(remain);
            }

            fd_set wf;
            FD_ZERO(&wf);
            FD_SET(s, &wf);

            fd_set ef;
            FD_ZERO(&ef);
            FD_SET(s, &ef);

            timeval tv{};
            tv.tv_sec = static_cast<long>(wait_ms / 1000U);
            tv.tv_usec = static_cast<long>((wait_ms % 1000U) * 1000U);

            int n = select(0, nullptr, &wf, &ef, &tv);
            if (n < 0) {
                const int se = WSAGetLastError();
                if (se == WSAEINTR) {
                    continue;
                }
                last_err = se;
                net_closesock(s);
                s = INVALID_SOCKET;
                break;
            }
            if (n == 0) {
                // Маленький шаг ожидания истёк — повторим до дедлайна.
                continue;
            }

            int soerr = 0;
            int slen = sizeof(soerr);
            if (getsockopt(s, SOL_SOCKET, SO_ERROR,
                reinterpret_cast<char*>(&soerr), &slen) ==
                SOCKET_ERROR) {
                soerr = WSAGetLastError();
            }

            if (soerr == 0) {
                // Успех: возвращаем сокет в блокирующий режим для handshake.
                u_long nb0 = 0;
                (void)ioctlsocket(s, FIONBIO, &nb0);
                connected = s;
            }
            else {
                last_err = soerr;
                net_closesock(s);
                s = INVALID_SOCKET;
            }
            break;
        }

        if (connected != INVALID_SOCKET) {
            break;
        }
    }

    freeaddrinfo(res);

    if (connected == INVALID_SOCKET) {
        error_code_.store(last_err ? last_err : WSAENOTCONN,
            std::memory_order_release);
        return false;
    }

    // Handshake на блокирующем сокете.
    if (preform_handshake_) {
        bool ok = false;
        try {
            ok = preform_handshake_(connected);
        }
        catch (...) {
            ok = false;
        }

        if (!ok) {
            net_closesock(connected);
            error_code_.store(WSAECONNABORTED, std::memory_order_release);
            return false;
        }
    }

    // После успешного handshake переводим сокет в non-block и настраиваем его.
    if (net_set_nonblock(connected) == SOCKET_ERROR) {
        int e = WSAGetLastError();
        net_closesock(connected);
        error_code_.store(e, std::memory_order_release);
        return false;
    }

    net_tune_socket(connected);

    socket_ = connected;
    header_bytes_read_ = 0;
    current_payload_size_ = 0;
    recv_bytes_used_ = 0;
    disconnect_notified_.store(false, std::memory_order_release);

    // Запускаем сетевой поток и поток обработки входящих пакетов.
    try {
        stop_flag_.store(false, std::memory_order_release);
        network_thread_ = std::thread(&NetTransport::NetworkThreadMain, this);
        recv_thread_ = std::thread(&NetTransport::RecvThreadMain, this);
    }
    catch (...) {
        if (network_thread_.joinable()) {
            stop_flag_.store(true, std::memory_order_release);
            net_tcp_shutdown(connected);
            network_thread_.join();
        }
        if (recv_thread_.joinable()) {
            recv_queue_.AbortWaits();
            recv_thread_.join();
        }
        net_closesock(connected);
        socket_ = INVALID_SOCKET;
        error_code_.store(WSAENOBUFS, std::memory_order_release);
        return false;
    }

    return true;
}

void NetTransport::Shutdown() {
    bool expected = false;
    (void)stop_flag_.compare_exchange_strong(expected, true,
        std::memory_order_acq_rel);

    if (socket_ != INVALID_SOCKET) {
        net_tcp_shutdown(socket_);
    }

    // Останавливаем обработку входящих пакетов.
    recv_queue_.AbortWaits();

    if (network_thread_.joinable()) {
        network_thread_.join();
    }
    if (recv_thread_.joinable()) {
        recv_thread_.join();
    }

    if (socket_ != INVALID_SOCKET) {
        net_closesock(socket_);
        socket_ = INVALID_SOCKET;
    }

    running_.store(false, std::memory_order_release);

    // Разбудить все Send/SendChunks, которые ждут wait_space().
    send_buf_.AbortWaits();
}

bool NetTransport::Send(uint8_t* data,
    std::size_t size,
    RingDataPreprocessor preprocessor) {
    if (size == 0) {
        return true;
    }
    if (!data) {
        return false;
    }
    if (socket_ == INVALID_SOCKET || !IsRunning()) {
        return false;
    }

    if (size >
        static_cast<std::size_t>(std::numeric_limits<uint32_t>::max())) {
        error_code_.store(WSAEMSGSIZE, std::memory_order_release);
        return false;
    }

    const std::size_t total_bytes = kNetHeaderSize + size;

    // Один message-фрейм (header+payload) должен помещаться в send_buf_ целиком.
    if (total_bytes > send_buf_.Capacity()) {
        error_code_.store(WSAEMSGSIZE, std::memory_order_release);
        return false;
    }

    std::lock_guard<std::mutex> send_lock(send_mutex_);

    // 8-байтовый заголовок.
    uint8_t header[kNetHeaderSize];
    uint32_t magic_net = htonl(kNetMagic);
    uint32_t size_net = htonl(static_cast<uint32_t>(size));

    std::memcpy(header, &magic_net, sizeof(magic_net));
    std::memcpy(header + 4, &size_net, sizeof(size_net));

    RingPointers chunks[2] = {
        {header, kNetHeaderSize},
        {data, size},
    };

    // Ждём место под весь кадр.
    if (!send_buf_.WaitSpace(total_bytes)) {
        return false;
    }

    if (!IsRunning() || socket_ == INVALID_SOCKET) {
        return false;
    }

    // Одним вызовом записываем header + payload.
    send_buf_.WriteChunks(chunks, 2, preprocessor);
    return true;
}

bool NetTransport::SendChunks(const RingPointers* chunks,
    std::size_t num_chunks,
    RingDataPreprocessor preprocessor) {
    if (!chunks || num_chunks == 0) {
        // Нечего отправлять — трактуем как no-op.
        return true;
    }

    if (socket_ == INVALID_SOCKET || !IsRunning()) {
        return false;
    }

    // Суммарный размер payload'а, с защитой от переполнения 32-битного поля size.
    constexpr std::size_t kMaxPayload32 =
        static_cast<std::size_t>(std::numeric_limits<uint32_t>::max());

    std::size_t total_payload = 0;

    for (std::size_t i = 0; i < num_chunks; ++i) {
        const RingPointers& c = chunks[i];
        if (c.size == 0) {
            continue;
        }
        if (c.data == nullptr) {
            // Невалидный указатель при ненулевом размере — считаем ошибкой.
            return false;
        }

        if (c.size > kMaxPayload32 - total_payload) {
            // Переполнение 32-битного поля size.
            error_code_.store(WSAEMSGSIZE, std::memory_order_release);
            return false;
        }

        total_payload += c.size;
    }

    if (total_payload == 0) {
        // Все куски были пустыми.
        return true;
    }

    const std::size_t total_frame_bytes = kNetHeaderSize + total_payload;

    if (total_frame_bytes > send_buf_.Capacity()) {
        // Один кадр не помещается целиком в кольцо — это протокольная/конфигурационная ошибка.
        error_code_.store(WSAEMSGSIZE, std::memory_order_release);
        return false;
    }

    std::lock_guard<std::mutex> send_lock(send_mutex_);

    // Собираем заголовок.
    uint8_t header[kNetHeaderSize];
    uint32_t magic_net = htonl(kNetMagic);
    uint32_t size_net = htonl(static_cast<uint32_t>(total_payload));

    std::memcpy(header, &magic_net, sizeof(magic_net));
    std::memcpy(header + 4, &size_net, sizeof(size_net));

    RingPointers header_chunk;
    header_chunk.data = header;
    header_chunk.size = kNetHeaderSize;

    // Ждём место под весь кадр (header + все payload'ы).
    if (!send_buf_.WaitSpace(total_frame_bytes)) {
        return false;
    }

    if (!IsRunning() || socket_ == INVALID_SOCKET) {
        return false;
    }

    // Записываем header первым, затем массив кусочков.
    send_buf_.WriteChunkAndChunks(header_chunk,
        /*bFirst=*/true,
        chunks,
        num_chunks,
        preprocessor);

    return true;
}

void NetTransport::NotifyDisconnect(int error_code) {
    error_code_.store(error_code, std::memory_order_release);

    bool expected = false;
    if (!disconnect_notified_.compare_exchange_strong(
        expected, true, std::memory_order_acq_rel)) {
        return;  // уже уведомили ранее
    }

    if (on_disconnect_) {
        try {
            on_disconnect_(error_code);
        }
        catch (...) {
            // коллбек не должен рушить сетевой поток
        }
    }

    send_buf_.AbortWaits();
    recv_queue_.AbortWaits();
}

void NetTransport::NetworkThreadMain() {
    running_.store(true, std::memory_order_release);

    // Сообщаем о старте обработки из сетевого потока.
    if (on_connect_) {
        try {
            on_connect_();
        }
        catch (...) {
            std::printf("got exception in on_connect_\n");
            NotifyDisconnect(WSAECONNABORTED);
            running_.store(false, std::memory_order_release);
            return;
        }
    }

    while (!stop_flag_.load(std::memory_order_acquire)) {
        if (socket_ == INVALID_SOCKET) {
            break;
        }

        const bool want_read = true;  // читаем всегда, сокет неблокирующий
        const bool want_write = (send_buf_.BytesUsed() > 0);

        bool can_read = false;
        bool can_write = false;

        int rc = net_poll_socket(socket_, kNetPollTimeoutUsec, want_read,
            want_write, &can_read, &can_write);
        if (rc < 0) {
            std::printf("net_poll_socket failed: rc < 0\n");
            NotifyDisconnect(WSAGetLastError());
            break;
        }

        if (can_write && want_write) {
            if (!FlushSendQueue()) {
                break;
            }
        }

        if (can_read && want_read) {
            if (!ProcessIncomingMessages()) {
                break;
            }
        }
    }

    running_.store(false, std::memory_order_release);
}

void NetTransport::RecvThreadMain() {
    for (;;) {
        // Ждём следующий пакет.
        ByteStreamQueue::ByteDataBlock block = recv_queue_.Wait();
        if (!block) {
            // Очередь в состоянии abort или соединение завершено.
            break;
        }

        // Полный payload собран.
        try {
            if (on_data_received_) {
                on_data_received_(block.data(), block.size());
            }
        }
        catch (...) {
            std::printf(
                "calling NotifyDisconnect because of exception from "
                "on_data_received_(block.data(), block.size());\n");
            NotifyDisconnect(WSAECONNABORTED);
            block.Release();
            break;
        }

        // Освобождаем пакет после обработки.
        block.Release();
    }
}

bool NetTransport::FlushSendQueue() {
    for (;;) {
        std::size_t avail = send_buf_.BytesUsed();
        if (avail == 0) {
            return true;
        }

        const std::size_t want = std::min(avail, kNetFlushMaxChunk);

        SSIZE_T sent = send_buf_.SendTo(socket_, want);
        if (sent > 0) {
            continue;  // есть ещё
        }
        if (sent == 0) {
            std::printf("NotifyDisconnect: sent == 0\n");
            // send вернул 0 — трактуем как разрыв.
            NotifyDisconnect(0);
            return false;
        }

        int e = WSAGetLastError();
        if (e == WSAEWOULDBLOCK || e == WSAEINTR) {
            return true;
        }

        std::printf("calling NotifyDisconnect(e) because of unknown error\n");
        NotifyDisconnect(e);
        return false;
    }
}

int NetTransport::RecvAndPreprocess(SOCKET s, uint8_t* buf, int len,
    int flags) {
    int n = recv(s, reinterpret_cast<char*>(buf), len, flags);

    if (n > 0) {
        if (received_data_preprocessor) {
            try {
                received_data_preprocessor(buf, static_cast<std::size_t>(n));
            }
            catch (...) {
                // Если пользовательский preprocessor бросит исключение —
                // обрубим соединение на уровне ProcessIncomingMessages.
            }
        }
    }

    return n;
}

bool NetTransport::ProcessIncomingMessages() {
    // State machine: читаем либо заголовок, либо payload.
    for (;;) {
        // 1) Заголовок ещё не дочитан.
        if (header_bytes_read_ < kNetHeaderSize) {
            const int want =
                static_cast<int>(kNetHeaderSize - header_bytes_read_);

            int n = RecvAndPreprocess(socket_,
                header_buf_ + header_bytes_read_, want, 0);

            if (n > 0) {
                header_bytes_read_ += static_cast<std::size_t>(n);
                if (header_bytes_read_ < kNetHeaderSize) {
                    // Заголовок ещё не полный, ждём следующих данных.
                    return true;
                }

                // Заголовок полный — разбираем.
                uint32_t magic_net = 0;
                uint32_t size_net = 0;
                std::memcpy(&magic_net, header_buf_, sizeof(magic_net));
                std::memcpy(&size_net, header_buf_ + 4, sizeof(size_net));

                const uint32_t magic = ntohl(magic_net);
                const uint32_t size = ntohl(size_net);

                if (magic != kNetMagic) {
                    std::printf(
                        "calling NotifyDisconnect because of magic != kNetMagic\n");
                    NotifyDisconnect(kProtoErrorCode);
                    return false;
                }

                if (size > max_payload_size_) {
                    // Пакет больше нашего приёмного буфера — отклоняем.
                    std::printf(
                        "calling NotifyDisconnect because of size > max_payload_size_\n");
                    NotifyDisconnect(kProtoErrorCode);
                    return false;
                }

                current_payload_size_ = static_cast<std::size_t>(size);
                recv_bytes_used_ = 0;

                if (current_payload_size_ == 0) {
                    // Пустое сообщение — сразу отдаём callback (без ByteStreamQueue).
                    try {
                        if (on_data_received_) {
                            on_data_received_(nullptr, 0);
                        }
                    }
                    catch (...) {
                        std::printf(
                            "calling NotifyDisconnect because of exception from "
                            "on_data_received_(nullptr, 0);\n");
                        NotifyDisconnect(WSAECONNABORTED);
                        return false;
                    }
                    header_bytes_read_ = 0;
                    current_payload_size_ = 0;
                    // Идём по циклу дальше — может сразу быть следующий заголовок.
                    continue;
                }

                // Для непустого payload'а резервируем место в ByteStreamQueue.
                current_recv_writer_ =
                    recv_queue_.StartWriteSession(current_payload_size_);
                if (!current_recv_writer_.IsValid()) {
                    std::printf(
                        "calling NotifyDisconnect because StartWriteSession failed\n");
                    NotifyDisconnect(WSAECONNABORTED);
                    return false;
                }

                // Заголовок разобран, дальше будем читать payload.
                continue;
            }

            if (n == 0) {
                // Graceful close.
                std::printf(
                    "calling NotifyDisconnect because of Graceful Close: n == 0\n");
                NotifyDisconnect(0);
                return false;
            }

            int e = WSAGetLastError();
            if (e == WSAEWOULDBLOCK || e == WSAEINTR) {
                return true;
            }
            NotifyDisconnect(e);
            return false;
        }

        // 2) Заголовок уже есть, читаем payload текущего сообщения.
        if (current_payload_size_ > 0 &&
            recv_bytes_used_ < current_payload_size_) {
            const std::size_t remaining =
                current_payload_size_ - recv_bytes_used_;

            if (!current_recv_writer_.IsValid()) {
                std::printf(
                    "calling NotifyDisconnect because writer is invalid while "
                    "receiving payload\n");
                NotifyDisconnect(kProtoErrorCode);
                return false;
            }

            // Берём прямой указатель на свободный кусок внутри ByteStreamQueue.
            std::size_t max_len = 0;
            uint8_t* dst = current_recv_writer_.AcquireWriteBuffer(&max_len);
            if (!dst || max_len == 0) {
                std::printf(
                    "calling NotifyDisconnect because AcquireWriteBuffer() failed\n");
                NotifyDisconnect(kProtoErrorCode);
                return false;
            }

            const std::size_t to_read =
                std::min<std::size_t>(remaining, max_len);

            const int want = static_cast<int>(
                std::min<std::size_t>(to_read,
                    static_cast<std::size_t>(
                        std::numeric_limits<int>::max())));

            // Читаем сразу внутрь очереди.
            int n = RecvAndPreprocess(socket_, dst, want, 0);
            if (n > 0) {
                const std::size_t n_bytes = static_cast<std::size_t>(n);

                if (!current_recv_writer_.Commit(n_bytes)) {
                    std::printf(
                        "calling NotifyDisconnect because Commit() to ByteStreamQueue "
                        "failed\n");
                    NotifyDisconnect(kProtoErrorCode);
                    return false;
                }

                recv_bytes_used_ += n_bytes;
                if (recv_bytes_used_ < current_payload_size_) {
                    // Payload ещё не весь — ждём дальше.
                    return true;
                }

                // Полный payload записан в ByteStreamQueue, сигналим готовность.
                current_recv_writer_.Signal();

                recv_bytes_used_ = 0;
                current_payload_size_ = 0;
                header_bytes_read_ = 0;

                // Продолжаем цикл — возможно, в сокете уже висит следующий пакет.
                continue;
            }

            if (n == 0) {
                std::printf("calling NotifyDisconnect because of n == 0\n");
                NotifyDisconnect(0);
                return false;
            }

            int e = WSAGetLastError();
            if (e == WSAEWOULDBLOCK || e == WSAEINTR) {
                return true;
            }

            std::printf(
                "calling NotifyDisconnect because of unknown error at line %d \n",
                __LINE__);
            NotifyDisconnect(e);
            return false;
        }

        // Теоретически сюда не должны попасть.
        return true;
    }
}
