// stream_viewer.cpp
//
// StreamViewer — клиент для подключения к proxy через NetTransport
// с viewer-handshake'ом по протоколу:
//
//   #define NET_PROTO_MAGIC_PROXY  "RDXP"
//   #define NET_PROTO_MAGIC_VIEWER "RDXV"
//   #define NET_PROTO_MAGIC_LEN    4
//
//   struct net_viewer_auth_hdr {
//       char     magic[NET_PROTO_MAGIC_LEN]; // "RDXV"
//       uint16_t pwlen_be;                   // длина пароля, BE
//   };
//
// Отправляем на прокси:
//
//   [ "RDXV" | pwlen_be | password_utf8[0..pwlen-1] ]
//
// Handshake выполняется полностью в блокирующем режиме на сокете,
// который NetTransport передаёт в preform_handshake(SOCKET).
// После успешного handshake сокет переводится в non-blocking внутри
// NetTransport::preformConnection().

#include "stream_viewer.h"

#include <algorithm>
#include <cstring>
#include <limits>

#ifdef _WIN32
// windows.h / winsock2.h уже подключены через заголовки.
#else
#error "This implementation is Windows-specific (uses WinSock/WinAPI)."
#endif

namespace {

    // ------------------------ Константы протокола -------------------------------

    constexpr char kNetProtoMagicProxy[] = "RDXP";
    constexpr char kNetProtoMagicViewer[] = "RDXV";
    constexpr std::size_t kNetProtoMagicLen = 4;

    struct ViewerAuthHeader {
        char     magic[kNetProtoMagicLen];  // "RDXV"
        uint16_t pwlen_be;                  // длина пароля, big-endian
    };

    // ------------------------ Вспомогательные функции ---------------------------

    // Блокирующая отправка ровно len байт.
    // Возвращает true, если все байты отправлены; false при любой ошибке/разрыве.
    bool SendAllBlocking(SOCKET s, const uint8_t* buf, std::size_t len) {
        std::size_t sent_total = 0;
        while (sent_total < len) {
            const std::size_t remain = len - sent_total;
            const int         to_send = static_cast<int>(
                std::min<std::size_t>(remain,
                    static_cast<std::size_t>(
                        std::numeric_limits<int>::max())));

            int n = ::send(s,
                reinterpret_cast<const char*>(buf + sent_total),
                to_send,
                0);
            if (n == SOCKET_ERROR) {
                int e = WSAGetLastError();
                if (e == WSAEINTR) {
                    continue;  // повторить попытку
                }
                return false;
            }
            if (n == 0) {
                // Для TCP 0 на send() при len>0 — это разрыв/ошибка.
                return false;
            }
            sent_total += static_cast<std::size_t>(n);
        }
        return true;
    }

}  // namespace

// ------------------------------ StreamViewer --------------------------------

StreamViewer::StreamViewer(const ViewerStreamConfig& config)
    : config_(config) {
    // Готовим конфиг для NetTransport.
    NetConfig net_cfg;
    net_cfg.host = config_.host;
    net_cfg.port = config_.port;
    net_cfg.connect_timeout_s = config_.connect_timeout_s;
    net_cfg.send_capacity = config_.send_capacity;
    net_cfg.recv_capacity = config_.recv_capacity;

    // Приватный viewer-handshake в блокирующем режиме.
    net_cfg.preform_handshake = [this](SOCKET s) -> bool {
        return this->PerformHandshake(s);
        };

    // Доставка payload'ов наверх.
    net_cfg.on_data_received =
        [this](const uint8_t* data, std::size_t size) {
        this->HandlePacket(data, size);
        };

    // События жизненного цикла.
    net_cfg.on_connect =
        [this]() { this->HandleConnect(); };

    net_cfg.on_disconnect =
        [this](int error_code) { this->HandleDisconnect(error_code); };

    transport_ = std::make_unique<NetTransport>(net_cfg);
}

StreamViewer::~StreamViewer() {
    Shutdown();
}

bool StreamViewer::Connect() {
    if (!transport_) {
        return false;
    }
    if (transport_->IsRunning()) {
        // Уже подключены.
        return true;
    }
    return transport_->preformConnection();
}

void StreamViewer::Shutdown() {
    if (transport_) {
        transport_->Shutdown();
    }
}

bool StreamViewer::IsConnected() const {
    return transport_ && transport_->IsRunning();
}

int StreamViewer::LastError() const {
    if (!transport_) {
        return 0;
    }
    return transport_->last_error();
}

bool StreamViewer::sendPacket(uint8_t* data, std::size_t size) {
    if (!transport_) {
        return false;
    }
    if (data == nullptr && size != 0) {
        return false;
    }
    if (!transport_->IsRunning()) {
        return false;
    }

    // Просто отправляем payload наверх, NetTransport сам добавит свой
    // [magic][size] и положит в send-очередь.
    return transport_->Send(data, size);
}


bool StreamViewer::sendPacketChunks(RingPointers* packets, std::size_t count) {
    if (!transport_) {
        return false;
    }
    if (packets == nullptr && count != 0) {
        return false;
    }
    if (!transport_->IsRunning()) {
        return false;
    }

    // Просто отправляем payload наверх, NetTransport сам добавит свой
    // [magic][size] и положит в send-очередь.
    return transport_->SendChunks(packets, count);
}

bool StreamViewer::PerformHandshake(SOCKET s) {
    // Реализация viewer-auth handshake в соответствии с примером:
    //
    //   struct net_viewer_auth_hdr {
    //       char     magic[NET_PROTO_MAGIC_LEN]; // "RDXV"
    //       uint16_t pwlen_be;                   // длина пароля, BE
    //   };
    //
    //   const char* pw = password_utf8 ? password_utf8 : "";
    //   const size_t pwlen = clamp_str16(pw); // <= 65535
    //
    //   [hdr][pw]

    const char* pw = nullptr;
    std::size_t pwlen = 0;

    if (!config_.password_utf8.empty()) {
        pw = config_.password_utf8.c_str();
        pwlen = config_.password_utf8.size();
    }
    else {
        pw = "";
        pwlen = 0;
    }

    // Аналог detail::clamp_str16: длина не больше, чем помещается в uint16_t.
    if (pwlen > 0xFFFFu) {
        pwlen = 0xFFFFu;
    }

    ViewerAuthHeader hdr{};
    std::memcpy(hdr.magic, kNetProtoMagicViewer, kNetProtoMagicLen);
    hdr.pwlen_be = htons(static_cast<uint16_t>(pwlen));

    static_assert(sizeof(ViewerAuthHeader) == kNetProtoMagicLen + sizeof(uint16_t),
        "ViewerAuthHeader layout must be packed as [magic][pwlen_be]");

    const std::size_t total_size = sizeof(hdr) + pwlen;

    // Отправляем заголовок + пароль строго в блокирующем режиме.
    if (!SendAllBlocking(s,
        reinterpret_cast<const uint8_t*>(&hdr),
        sizeof(hdr))) {
        return false;
    }

    if (pwlen > 0) {
        if (!SendAllBlocking(s,
            reinterpret_cast<const uint8_t*>(pw),
            pwlen)) {
            return false;
        }
    }

    // Протокол viewer-аутентификации в примере ничего не говорит про
    // ответ от прокси, поэтому считаем handshake успешным, если всё
    // успешно отправлено. В случае отказа прокси, соединение будет
    // разорвано позже и NetTransport зафиксирует ошибку.
    (void)kNetProtoMagicProxy;  // magic прокси может использоваться на сервере.

    return true;
}

void StreamViewer::HandlePacket(const uint8_t* data, std::size_t size) {
    if (config_.on_packet_received) {
        try {
            config_.on_packet_received(data, size);
        }
        catch (...) {
            // Не даём исключению вылететь из сетевого потока.
        }
    }
}

void StreamViewer::HandleConnect() {
    if (config_.on_connect) {
        try {
            config_.on_connect();
        }
        catch (...) {
            // Игнорируем исключения из пользовательского callback.
        }
    }
}

void StreamViewer::HandleDisconnect(int error_code) {
    if (config_.on_disconnect) {
        try {
            config_.on_disconnect(error_code);
        }
        catch (...) {
            // Игнорируем исключения из пользовательского callback.
        }
    }
}
