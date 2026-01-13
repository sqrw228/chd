// stream_viewer.h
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

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "stream_base.hpp"

// Callback для готового пакета (payload) после сборки в NetTransport.
using ViewerPacketCallback = std::function<void(const uint8_t* data,
    std::size_t size)>;

// Конфигурация StreamViewer.
struct ViewerStreamConfig {
    // Адрес/hostname прокси и порт.
    std::string host;
    uint16_t    port = 0;

    // Таймаут подключения в секундах (-1 = бесконечно).
    int connect_timeout_s = -1;

    // Размеры буферов NetTransport.
    //   send_capacity — размер исходящего кольцевого буфера (байты).
    //   recv_capacity — максимальный размер одного payload'а (байты).
    std::size_t send_capacity = 0;
    std::size_t recv_capacity = 0;

    // Пароль для viewer-аутентификации (UTF‑8).
    std::string password_utf8;

    // Вызывается из сетевого потока для каждого полностью
    // собранного сообщения (payload).
    ViewerPacketCallback on_packet_received;

    // Необязательные события жизненного цикла.
    // Эти callback'и вызываются уже из сетевого потока NetTransport.
    ConnectCallback    on_connect;     // вызов после успешного запуска потока
    DisconnectCallback on_disconnect;  // при любой ошибке send/recv (error_code)
};

// ---------------------------------------------------------------------------
// StreamViewer — высокоуровневый клиент поверх NetTransport,
// который:
//   - устанавливает TCP-соединение с proxy;
//   - выполняет приватный блокирующий handshake для viewer:
//
//       struct net_viewer_auth_hdr {
//         char     magic[4];   // "RDXV"
//         uint16_t pwlen_be;   // длина пароля, BE
//       }
//
//       отправляется: [hdr][пароль_utf8]
//
//   - запускает внутренний сетевой поток NetTransport;
//   - доставляет входящие payload'ы через on_packet_received;
//   - предоставляет удобный sendPacket().
//
// Handshake (включая send) выполняется строго в блокирующем режиме
// до перевода сокета в non-block внутри NetTransport::preformConnection().
// ---------------------------------------------------------------------------
class StreamViewer : public IStreamBase {
public:
    explicit StreamViewer(const ViewerStreamConfig& config);
    ~StreamViewer();

    StreamViewer(const StreamViewer&) = delete;
    StreamViewer& operator=(const StreamViewer&) = delete;
    StreamViewer(StreamViewer&&) = delete;
    StreamViewer& operator=(StreamViewer&&) = delete;

    // Блокирующее подключение (TCP connect + viewer-handshake + запуск NetTransport).
    //
    // Возвращает:
    //   true  — соединение установлено, внутренний поток запущен;
    //   false — любая ошибка (connect/handshake/запуск потока).
    bool Connect() override;

    // Явная остановка транспорта и закрытие сокета.
    // Идемпотентно.
    void Shutdown() override;

    // Флаг: NetTransport ещё жив и не остановлен.
    bool IsConnected() const override;

    // Последний код ошибки NetTransport (0 — нет ошибок / graceful close).
    int LastError() const override;

    // Отправить один пакет (payload) в NetTransport.
    //
    // Внутри NetTransport будет сформирован кадр:
    //   [magic][size][payload]
    // и положен в его send-очередь.
    //
    // Возвращает:
    //   true  — пакет поставлен в очередь на отправку;
    //   false — транспорт не подключён / остановлен / слишком большой пакет.
    bool sendPacket(uint8_t* data, std::size_t size) override;

    bool sendPacketChunks(RingPointers* data, std::size_t count) override;

    // Доступ к сырым объектам — на случай низкоуровневой интеграции.
    NetTransport* transport() const override { 
        return transport_.get(); 
    }

private:
    // Приватный viewer-handshake на *блокирующем* сокете.
    bool PerformHandshake(SOCKET s);

    // Обёртка над пользовательским on_packet_received.
    void HandlePacket(const uint8_t* data, std::size_t size);

    // Обёртки над пользовательскими on_connect/on_disconnect.
    void HandleConnect();
    void HandleDisconnect(int error_code);

    ViewerStreamConfig               config_;
    std::unique_ptr<NetTransport>    transport_;
};

