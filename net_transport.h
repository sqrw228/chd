// net_transport.h
#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <winsock2.h>
#include <windows.h>
#include <basetsd.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "ringbuf.h"
#include "byte_stream_queue.hpp"

// Неблокирующий режим для сокета: 1 = non-blocking, 0 = blocking.
int net_set_nonblock(SOCKET s);

// Безопасное закрытие сокета (проверяет INVALID_SOCKET).
void net_closesock(SOCKET s);

// Обёртка вокруг select() с учётом Windows.
int net_select_rw(SOCKET maxfd,
    fd_set* rf,
    fd_set* wf,
    timeval* tv,
    fd_set* ef = nullptr);

// Настройка TCP-сокета: NODELAY, KEEPALIVE, буферы.
void net_tune_socket(SOCKET s);

// Нормальное завершение TCP-соединения (shutdown).
void net_tcp_shutdown(SOCKET s);

// Неблокирующая отправка len байт.
// >0 — отправлено столько байт,
// =0 — EWOULDBLOCK (попробовать позже),
// <0 — ошибка/разрыв соединения.
int net_nb_send(SOCKET s, const void* buf, int len);

// Неблокирующее чтение len байт.
// >0 — прочитано столько байт,
// =0 — EWOULDBLOCK,
// <0 — ошибка/разрыв соединения.
int net_nb_recv(SOCKET s, void* buf, int len);

// poll сокета с помощью select.
// timeout_usec — таймаут в микросекундах.
// Возвращает:
// 0 — ок, can_read/can_write выставлены;
// -1 — фатальная ошибка сокета.
int net_poll_socket(SOCKET s,
    int timeout_usec,
    bool want_read,
    bool want_write,
    bool* can_read,
    bool* can_write);

// ---------------------------------------------------------------------------
// Коллбэки и NetConfig.
// ---------------------------------------------------------------------------

using ReceiveCallback =
std::function<void(const uint8_t* data, std::size_t size)>;
using HandshakeCallback = std::function<bool(SOCKET)>;
using ConnectCallback = std::function<void()>;
using DisconnectCallback = std::function<void(int error_code)>;

// Для входящего preprocessor — просто "сырые байты" подряд.
using NetDataPreprocessor =
std::function<void(uint8_t* data, std::size_t size)>;

struct NetConfig {
    // Адрес/hostname и порт.
    std::string host;
    uint16_t port = 0;

    // Таймаут подключения в секундах (-1 = бесконечно).
    int connect_timeout_s = -1;

    // Размеры буферов.
    // send_capacity — размер исходящего кольцевого буфера.
    // recv_capacity — максимальный размер одного payload'а.
    std::size_t send_capacity = 0;
    std::size_t recv_capacity = 0;

    // Callback'и.
    NetDataPreprocessor received_data_preprocessor;
    ReceiveCallback on_data_received;         // сообщение (payload) готово
    HandshakeCallback preform_handshake;     // блокирующий handshake
    ConnectCallback on_connect;              // вызывается один раз из сетевого потока
    DisconnectCallback on_disconnect;        // вызывается при любой ошибке send/recv
};

// ---------------------------------------------------------------------------
// NetTransport — обёртка вокруг одного TCP-сокета с внутренним сетевым потоком.
//
// Внутри:
// - send_buf_ — кольцевой буфер исходящих байт;
// - recv_queue_ — кольцевой zero-copy буфер для входящих payload'ов;
// - RecvThreadMain — поток обработки готовых payload'ов.
//
// Протокол сообщения:
// [0..3] magic = 0x01020304 (network order)
// [4..7] size = uint32 (payload size, network order)
// [8..]  payload[length]
// ---------------------------------------------------------------------------
class NetTransport {
public:
    using ReceiveCallback = ::ReceiveCallback;
    using HandshakeCallback = ::HandshakeCallback;
    using ConnectCallback = ::ConnectCallback;
    using DisconnectCallback = ::DisconnectCallback;

    // Конструктор только сохраняет параметры и инициализирует буферы.
    explicit NetTransport(const NetConfig& config);

    // RAII: останавливает потоки, shutdown+close сокета.
    ~NetTransport();

    NetTransport(const NetTransport&) = delete;
    NetTransport& operator=(const NetTransport&) = delete;
    NetTransport(NetTransport&&) = delete;
    NetTransport& operator=(NetTransport&&) = delete;

    // Блокирующее подключение (connect + handshake).
    //
    // Алгоритм:
    // - открывает сокет и делает connect с таймаутом (через select),
    // - при успехе возвращает сокет в блокирующий режим,
    // - вызывает preform_handshake_(socket) на *блокирующем* сокете,
    // - если handshake вернул true:
    //   * переводит сокет в non-block,
    //   * настраивает его (net_tune_socket),
    //   * запускает сетевой поток и поток обработки входящих пакетов,
    //   * возвращает true;
    // - если handshake вернул false:
    //   * закрывает сокет,
    //   * возвращает false.
    //
    // Повторный вызов после успешного подключения и остановки потоков
    // корректно пересоздаёт подключение.
    bool preformConnection();

    // Явная остановка сетевого потока и закрытие сокета.
    // Идемпотентно: можно вызывать несколько раз.
    void Shutdown();

    // Флаг: сетевой поток ещё жив и не остановлен.
    bool IsRunning() const {
        return running_.load(std::memory_order_acquire);
    }

    // Последний код ошибки (0, если всё ок или соединение закрыто без ошибок).
    int last_error() const {
        return error_code_.load(std::memory_order_acquire);
    }

    // Отправить одно "сообщение" (payload) размером size байт.
    //
    // Сетевой поток увидит его как:
    // [magic(4 байта)][size(4 байта)][payload(size байт)]
    bool Send(uint8_t* data, std::size_t size,
        RingDataPreprocessor preprocessor = nullptr);

    // Отправить "сообщение" из нескольких кусков payload'а.
    bool SendChunks(const RingPointers* chunks,
        std::size_t num_chunks,
        RingDataPreprocessor preprocessor = nullptr);

    // Сколько байт уже лежит в исходящем буфере (ждёт отправки).
    std::size_t outbound_size() const { return send_buf_.BytesUsed(); }

    // Доступ к исходному сокету (read-only).
    SOCKET getSocket() const { return socket_; }

private:
    void NetworkThreadMain();
    void RecvThreadMain();

    int RecvAndPreprocess(SOCKET s, uint8_t* buf, int len, int flags);

    // Внутренние helpers.
    bool FlushSendQueue();          // выталкивает всё из send_buf_ в сокет
    bool ProcessIncomingMessages(); // читает header/payload и пишет в recv_queue_

    void NotifyDisconnect(int error_code);

    // Параметры подключения.
    const std::string host_;
    const uint16_t port_;
    const int connect_timeout_s_;

    SOCKET socket_ = INVALID_SOCKET;
    RingBuf send_buf_;

    // Приёмная сторона: временный буфер для кусков payload'а (чтение из сокета).
    const std::size_t max_payload_size_;   // максимальный размер payload
    std::size_t recv_bytes_used_ = 0;      // сколько байт payload уже прочитано/записано

    // Чтение заголовка.
    uint8_t header_buf_[8] = {};
    std::size_t header_bytes_read_ = 0;
    std::size_t current_payload_size_ = 0;  // ожидаемый размер payload'а

    // Очередь входящих пакетов (payload без заголовка).
    ByteStreamQueue recv_queue_;
    // Текущий writer для входящего payload'а (живёт, пока не дочитаем весь payload).
    ByteStreamQueue::ByteStreamWriter current_recv_writer_;

    std::thread network_thread_;
    std::thread recv_thread_;

    std::atomic<bool> stop_flag_{ false };
    std::atomic<bool> running_{ false };
    std::atomic<int> error_code_{ 0 };

    NetDataPreprocessor received_data_preprocessor;
    ReceiveCallback on_data_received_;
    HandshakeCallback preform_handshake_;
    ConnectCallback on_connect_;
    DisconnectCallback on_disconnect_;

    std::atomic<bool> disconnect_notified_{ false };

    // Гарантирует атомарность Send() / SendChunks() на уровне "сообщения":
    // header+payload не перемешиваются с другими Send/SendChunks из других потоков.
    mutable std::mutex send_mutex_;
};

