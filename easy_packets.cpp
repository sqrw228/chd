// easy_packets.cpp
#include "easy_packets.h"

#include <algorithm>
#include <cstring>  // std::memcpy
#include <limits>

// Вспомогательные payload-структуры, используются только внутри этого файла.
namespace {

    // Frame delay from client->proxy->viewer payload.
#pragma pack(push, 1)
    struct WantFramePayload {
        std::uint8_t count;
    };
#pragma pack(pop)

    // Mouse payload.
#pragma pack(push, 1)
    struct MousePayload {
        std::int32_t x;
        std::int32_t y;
        std::int32_t wheel;
        std::uint32_t flags;
    };
#pragma pack(pop)

    // Keyboard payload.
#pragma pack(push, 1)
    struct KeyboardPayload {
        std::uint16_t vk;
        std::uint16_t scan;
        std::uint8_t is_down;
    };
#pragma pack(pop)

    // Frame header внутри payload'а (без данных кадра).
    // Сразу после этого заголовка в payload идут data_size байт данных кадра.
#pragma pack(push, 1)
    struct FramePayloadHeader {
        std::uint16_t width;
        std::uint16_t height;
        std::uint32_t codec_fourcc;
        std::uint32_t flags;
        std::uint64_t timestamp_us;
        std::uint32_t data_size;
    };
#pragma pack(pop)

}  // namespace

// ============================================================================
// PacketStorage
// ============================================================================

std::size_t PacketStorage::Size() const {
    return buffer_.size();
}

std::uint8_t* PacketStorage::GetPointer() {
    return buffer_.empty() ? nullptr : buffer_.data();
}

const std::uint8_t* PacketStorage::GetPointer() const {
    return buffer_.empty() ? nullptr : buffer_.data();
}

void PacketStorage::WriteData(const std::uint8_t* data, std::size_t size) {
    if (size > buffer_.size()) {
        buffer_.resize(size);
    }
    if (data != nullptr && size > 0) {
        std::memcpy(buffer_.data(), data, size);
    }
}

// ============================================================================
// EasyPackets — фасад для отправки через PacketDispatcher
// ============================================================================

bool EasyPackets::SendWantFrame(std::uint8_t count) {
    return dispatcher_.SendWantFrame(stream_, count);
}

bool EasyPackets::SendMouse(std::int32_t x,
    std::int32_t y,
    std::int32_t wheel,
    std::uint32_t flags) {
    return dispatcher_.SendMouse(stream_, x, y, wheel, flags);
}

bool EasyPackets::SendKeyboard(std::uint16_t vk,
    std::uint16_t scan,
    std::uint8_t is_down) {
    return dispatcher_.SendKeyboard(stream_, vk, scan, is_down);
}

bool EasyPackets::SendFrame(const std::uint8_t* data,
    std::uint32_t data_size,
    std::uint16_t width,
    std::uint16_t height,
    std::uint32_t codec_fourcc,
    std::uint32_t flags,
    std::uint64_t timestamp_us) {
    return dispatcher_.SendFrame(stream_,
        data,
        data_size,
        width,
        height,
        codec_fourcc,
        flags,
        timestamp_us);
}

bool EasyPackets::SendLog(std::uint64_t message) {
    return dispatcher_.SendLog(stream_, message);
}

// ============================================================================
// WantFrame
// ============================================================================

EasyPacketType WantFramePacket::Type() const {
    return EasyPacketType::kWantFrame;
}

bool WantFramePacket::BuildAndSend(IStreamBase& stream) const {
    EasyPacketHeader header{};
    header.magic = kEasyMagic;
    header.type = static_cast<std::uint16_t>(EasyPacketType::kWantFrame);
    header.reserved = 0;
    header.payload_size = static_cast<std::uint32_t>(sizeof(WantFramePayload));

    WantFramePayload payload{};
    payload.count = count_;

    RingPointers chunks[2];

    // Чанк 0 — заголовок.
    chunks[0].data = reinterpret_cast<std::uint8_t*>(
        const_cast<EasyPacketHeader*>(&header));
    chunks[0].size = sizeof(header);

    // Чанк 1 — payload.
    chunks[1].data = reinterpret_cast<std::uint8_t*>(&payload);
    chunks[1].size = sizeof(payload);

    return stream.sendPacketChunks(chunks, 2);
}

bool WantFramePacket::ParseFromBytes(const EasyPacketHeader& hdr,
    const std::uint8_t* payload,
    std::size_t payload_len,
    PacketStorage* /*storages*/,
    std::size_t /*storage_count*/) {
    if (hdr.type != static_cast<std::uint16_t>(EasyPacketType::kWantFrame)) {
        return false;
    }
    if (payload_len != sizeof(WantFramePayload)) {
        return false;
    }

    WantFramePayload tmp{};
    std::memcpy(&tmp, payload, sizeof(tmp));

    count_ = tmp.count;

    return true;
}

// ============================================================================
// MousePacket
// ============================================================================

EasyPacketType MousePacket::Type() const {
    return EasyPacketType::kMouse;
}

bool MousePacket::BuildAndSend(IStreamBase& stream) const {
    EasyPacketHeader header{};
    header.magic = kEasyMagic;
    header.type = static_cast<std::uint16_t>(EasyPacketType::kMouse);
    header.reserved = 0;
    header.payload_size = static_cast<std::uint32_t>(sizeof(MousePayload));

    MousePayload payload{};
    payload.x = x_;
    payload.y = y_;
    payload.wheel = wheel_;
    payload.flags = flags_;

    RingPointers chunks[2];

    // Чанк 0 — заголовок.
    chunks[0].data = reinterpret_cast<std::uint8_t*>(
        const_cast<EasyPacketHeader*>(&header));
    chunks[0].size = sizeof(header);

    // Чанк 1 — payload.
    chunks[1].data = reinterpret_cast<std::uint8_t*>(&payload);
    chunks[1].size = sizeof(payload);

    return stream.sendPacketChunks(chunks, 2);
}

bool MousePacket::ParseFromBytes(const EasyPacketHeader& hdr,
    const std::uint8_t* payload,
    std::size_t payload_len,
    PacketStorage* /*storages*/,
    std::size_t /*storage_count*/) {
    if (hdr.type != static_cast<std::uint16_t>(EasyPacketType::kMouse)) {
        return false;
    }
    if (payload_len != sizeof(MousePayload)) {
        return false;
    }

    MousePayload tmp{};
    std::memcpy(&tmp, payload, sizeof(tmp));

    x_ = tmp.x;
    y_ = tmp.y;
    wheel_ = tmp.wheel;
    flags_ = tmp.flags;

    return true;
}

// ============================================================================
// KeyboardPacket
// ============================================================================

EasyPacketType KeyboardPacket::Type() const {
    return EasyPacketType::kKeyboard;
}

bool KeyboardPacket::BuildAndSend(IStreamBase& stream) const {
    EasyPacketHeader header{};
    header.magic = kEasyMagic;
    header.type = static_cast<std::uint16_t>(EasyPacketType::kKeyboard);
    header.reserved = 0;
    header.payload_size =
        static_cast<std::uint32_t>(sizeof(KeyboardPayload));

    KeyboardPayload payload{};
    payload.vk = vk_;
    payload.scan = scan_;
    payload.is_down = is_down_;

    RingPointers chunks[2];

    chunks[0].data = reinterpret_cast<std::uint8_t*>(
        const_cast<EasyPacketHeader*>(&header));
    chunks[0].size = sizeof(header);

    chunks[1].data = reinterpret_cast<std::uint8_t*>(&payload);
    chunks[1].size = sizeof(payload);

    return stream.sendPacketChunks(chunks, 2);
}

bool KeyboardPacket::ParseFromBytes(const EasyPacketHeader& hdr,
    const std::uint8_t* payload,
    std::size_t payload_len,
    PacketStorage* /*storages*/,
    std::size_t /*storage_count*/) {
    if (hdr.type != static_cast<std::uint16_t>(EasyPacketType::kKeyboard)) {
        return false;
    }
    if (payload_len != sizeof(KeyboardPayload)) {
        return false;
    }

    KeyboardPayload tmp{};
    std::memcpy(&tmp, payload, sizeof(tmp));

    vk_ = tmp.vk;
    scan_ = tmp.scan;
    is_down_ = tmp.is_down;

    return true;
}

// ============================================================================
// FramePacket
// ============================================================================

EasyPacketType FramePacket::Type() const {
    return EasyPacketType::kFrame;
}

bool FramePacket::BuildAndSend(IStreamBase& stream) const {
    EasyPacketHeader header{};
    header.magic = kEasyMagic;
    header.type = static_cast<std::uint16_t>(EasyPacketType::kFrame);
    header.reserved = 0;

    FramePayloadHeader payload_hdr{};
    payload_hdr.width = width_;
    payload_hdr.height = height_;
    payload_hdr.codec_fourcc = codec_fourcc_;
    payload_hdr.flags = flags_;
    payload_hdr.timestamp_us = timestamp_us_;
    payload_hdr.data_size = data_size_;

    const std::uint32_t header_part_size =
        static_cast<std::uint32_t>(sizeof(FramePayloadHeader));
    const std::uint32_t total_payload_size =
        header_part_size + data_size_;

    header.payload_size = total_payload_size;

    RingPointers chunks[3];
    std::size_t chunk_count = 2;

    // Чанк 0 — EasyPacketHeader.
    chunks[0].data = reinterpret_cast<std::uint8_t*>(
        const_cast<EasyPacketHeader*>(&header));
    chunks[0].size = sizeof(header);

    // Чанк 1 — FramePayloadHeader.
    chunks[1].data = reinterpret_cast<std::uint8_t*>(&payload_hdr);
    chunks[1].size = sizeof(payload_hdr);

    // Чанк 2 — данные кадра (если есть).
    if (data_ != nullptr && data_size_ > 0) {
        chunks[2].data = const_cast<std::uint8_t*>(data_);
        chunks[2].size = data_size_;
        chunk_count = 3;
    }

    return stream.sendPacketChunks(chunks, chunk_count);
}

bool FramePacket::ParseFromBytes(const EasyPacketHeader& hdr,
    const std::uint8_t* payload,
    std::size_t payload_len,
    PacketStorage* /*storages*/,
    std::size_t /*storage_count*/) {
    if (hdr.type != static_cast<std::uint16_t>(EasyPacketType::kFrame)) {
        return false;
    }

    if (payload_len < sizeof(FramePayloadHeader)) {
        return false;
    }

    FramePayloadHeader frame_hdr{};
    std::memcpy(&frame_hdr, payload, sizeof(frame_hdr));

    const std::size_t expected_total =
        sizeof(FramePayloadHeader) +
        static_cast<std::size_t>(frame_hdr.data_size);

    if (payload_len < expected_total) {
        // Данных меньше, чем заявлено.
        return false;
    }

    width_ = frame_hdr.width;
    height_ = frame_hdr.height;
    codec_fourcc_ = frame_hdr.codec_fourcc;
    flags_ = frame_hdr.flags;
    timestamp_us_ = frame_hdr.timestamp_us;
    data_size_ = frame_hdr.data_size;

    // ZERO-COPY: просто запоминаем указатель на данные внутри входящего payload.
    // ВАЖНО: этот указатель валиден только в рамках вызова callback'а
    // PacketDispatcher::ProcessPacket (пока жив ByteDataBlock у NetTransport).
    data_ = payload + sizeof(FramePayloadHeader);

    return true;
}

// ============================================================================
// LogPacket
// ============================================================================

EasyPacketType LogPacket::Type() const {
    return EasyPacketType::kLog;
}

bool LogPacket::BuildAndSend(IStreamBase& stream) const {
    EasyPacketHeader header{};
    header.magic = kEasyMagic;
    header.type = static_cast<std::uint16_t>(EasyPacketType::kLog);
    header.reserved = 0;
    header.payload_size = static_cast<std::uint32_t>(sizeof(message_));

    RingPointers chunks[2];

    chunks[0].data = reinterpret_cast<std::uint8_t*>(
        const_cast<EasyPacketHeader*>(&header));
    chunks[0].size = sizeof(header);

    chunks[1].data = reinterpret_cast<std::uint8_t*>(
        const_cast<std::uint64_t*>(&message_));
    chunks[1].size = sizeof(message_);
    
    return stream.sendPacketChunks(chunks, 2);
}

bool LogPacket::ParseFromBytes(const EasyPacketHeader& hdr,
    const std::uint8_t* payload,
    std::size_t payload_len,
    PacketStorage* /*storages*/,
    std::size_t /*storage_count*/) {
    if (hdr.type != static_cast<std::uint16_t>(EasyPacketType::kLog)) {
        return false;
    }
    if (payload_len != sizeof(std::uint64_t)) {
        return false;
    }

    std::uint64_t tmp = 0;
    std::memcpy(&tmp, payload, sizeof(tmp));
    message_ = tmp;
    return true;
}

// ============================================================================
// PacketDispatcher
// ============================================================================

void PacketDispatcher::RegisterPacket(
    EasyPacketType type,
    EasyPacketDirection direction,
    std::function<std::unique_ptr<IEasyPacket>()> factory,
    PacketCallbackFn callback) {
    PacketRegistryEntry entry;
    entry.direction = direction;
    entry.factory = std::move(factory);
    entry.callback = std::move(callback);

    // Инициализируем grow-only хранилища на основе RequiredStorageCount().
    if (entry.factory) {
        std::unique_ptr<IEasyPacket> probe = entry.factory();
        if (probe) {
            const std::size_t storage_count =
                probe->RequiredStorageCount();
            entry.storages.resize(storage_count);
        }
    }

    registry_[type] = std::move(entry);
}

const PacketRegistryEntry* PacketDispatcher::Find(
    EasyPacketType type) const {
    auto it = registry_.find(type);
    if (it == registry_.end()) {
        return nullptr;
    }
    return &it->second;
}

bool PacketDispatcher::ProcessPacket(const std::uint8_t* data,
    std::size_t size) const {
    if (!data || size < sizeof(EasyPacketHeader)) {
        return false;
    }

    // Читаем заголовок аккуратно (без UB с выравниванием).
    EasyPacketHeader hdr{};
    std::memcpy(&hdr, data, sizeof(EasyPacketHeader));

    // Проверяем magic.
    if (hdr.magic != kEasyMagic) {
        return false;
    }

    // Конвертируем type.
    const std::uint16_t raw_type = hdr.type;
    const EasyPacketType type =
        static_cast<EasyPacketType>(raw_type);

    // Проверяем payload_size.
    constexpr std::size_t kHeaderSize =
        sizeof(EasyPacketHeader);
    const std::size_t payload_size =
        static_cast<std::size_t>(hdr.payload_size);

    if (payload_size > size - kHeaderSize) {
        // Пакет говорит, что payload больше, чем реально пришло.
        return false;
    }

    const PacketRegistryEntry* entry = Find(type);
    if (!entry) {
        // Для этого типа пакета нет зарегистрированного обработчика.
        return false;
    }

    // Если пакет зарегистрирован только как SEND, принимать его нельзя.
    if (entry->direction == EasyPacketDirection::kSend) {
        return false;
    }

    // Создаём экземпляр пакета через фабрику.
    std::unique_ptr<IEasyPacket> packet =
        entry->factory ? entry->factory() : nullptr;
    if (!packet) {
        return false;
    }

    const std::uint8_t* payload_ptr = data + kHeaderSize;

    PacketStorage* storages_ptr =
        entry->storages.empty()
        ? nullptr
        : const_cast<PacketStorage*>(entry->storages.data());
    const std::size_t storage_count = entry->storages.size();

    if (!packet->ParseFromBytes(hdr,
        payload_ptr,
        payload_size,
        storages_ptr,
        storage_count)) {
        return false;
    }

    // Вызываем callback, если он есть.
    if (entry->callback) {
        entry->callback(*packet);
    }

    return true;
}

bool PacketDispatcher::SendPacket(IStreamBase& stream,
    const IEasyPacket& packet) const {
    const EasyPacketType type = packet.Type();
    const PacketRegistryEntry* entry = Find(type);
    if (!entry) {
        // Тип не зарегистрирован — считаем это ошибкой протокола.
        return false;
    }

    // Если пакет зарегистрирован только как RECV, отправлять его нельзя.
    if (entry->direction == EasyPacketDirection::kRecv) {
        return false;
    }

    return packet.BuildAndSend(stream);
}

bool PacketDispatcher::SendWantFrame(IStreamBase& stream,
    std::uint8_t count) const {
    WantFramePacket packet(count);
    return SendPacket(stream, packet);
}

bool PacketDispatcher::SendMouse(IStreamBase& stream,
    std::int32_t x,
    std::int32_t y,
    std::int32_t wheel,
    std::uint32_t flags) const {
    MousePacket packet(x, y, wheel, flags);
    return SendPacket(stream, packet);
}

bool PacketDispatcher::SendKeyboard(IStreamBase& stream,
    std::uint16_t vk,
    std::uint16_t scan,
    std::uint8_t is_down) const {
    KeyboardPacket packet(vk, scan, is_down);
    return SendPacket(stream, packet);
}

bool PacketDispatcher::SendFrame(IStreamBase& stream,
    const std::uint8_t* data,
    std::uint32_t data_size,
    std::uint16_t width,
    std::uint16_t height,
    std::uint32_t codec_fourcc,
    std::uint32_t flags,
    std::uint64_t timestamp_us) const {
    FramePacket packet(width,
        height,
        codec_fourcc,
        flags,
        timestamp_us,
        data,
        data_size);
    return SendPacket(stream, packet);
}

bool PacketDispatcher::SendLog(IStreamBase& stream,
    std::uint64_t message) const {
    LogPacket packet(message);
    return SendPacket(stream, packet);
}
