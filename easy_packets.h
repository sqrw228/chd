// easy_packets.h
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>
#include <chrono>

#include "stream_base.hpp"  // IStreamBase, RingPointers, NetTransport

// ============================================================================
// Общие вещи для "лёгких" пакетов
// ============================================================================

// Типы "лёгких" пакетов.
enum class EasyPacketType : std::uint16_t {
    //служебные
    kWantFrame = 0x0101,

    //пользовательские
    kMouse = 0x0201,
    kKeyboard = 0x0202,
    kFrame = 0x0203,
    kLog = 0x0204,
};

// Направление использования пакета при регистрации.
enum class EasyPacketDirection : std::uint8_t {
    kSend,   // пакет можно только отправлять
    kRecv,   // пакет можно только принимать
    kBoth,   // пакет можно и отправлять, и принимать
};

// Константа magic для EasyPacketHeader.
// 'EPKT' в big-endian виде (для удобства просмотра в hex).
constexpr std::uint32_t kEasyMagic =
(static_cast<std::uint32_t>('E') << 24) |
(static_cast<std::uint32_t>('P') << 16) |
(static_cast<std::uint32_t>('K') << 8) |
(static_cast<std::uint32_t>('T') << 0);

// Вспомогательная функция — текущее время в микросекундах
// по std::chrono::steady_clock.
inline std::uint64_t NowTimestampUsUniversal() {
    using namespace std::chrono;
    return static_cast<std::uint64_t>(
        duration_cast<microseconds>(
            system_clock::now().time_since_epoch()
        ).count());
}

// Вспомогательная функция — текущее время в микросекундах
// по std::chrono::steady_clock.
inline std::uint64_t NowTimestampUs() {
    using namespace std::chrono;
    return static_cast<std::uint64_t>(
        duration_cast<microseconds>(
            steady_clock::now().time_since_epoch())
        .count());
}

// Плотный заголовок пакета, который пойдёт ВНУТРИ payload'а.
// Снаружи StreamClient всё равно добавит свой [magic][size][payload].
#pragma pack(push, 1)
struct EasyPacketHeader {
    std::uint32_t magic;        // kEasyMagic
    std::uint16_t type;         // EasyPacketType (как число)
    std::uint16_t reserved;     // на будущее, сейчас 0
    std::uint32_t payload_size; // размер payload'а в байтах
};
#pragma pack(pop)

class PacketStorage;
class PacketDispatcher;

// ============================================================================
// EasyPackets — тонкий фасад над PacketDispatcher + IStreamBase.
// Внешний код МОЖЕТ пользоваться им, но все операции всё равно идут
// через PacketDispatcher.
// ============================================================================

class EasyPackets {
public:
    EasyPackets(IStreamBase& stream, PacketDispatcher& dispatcher)
        : stream_(stream), dispatcher_(dispatcher) {}

    // Frame delay: type = kWantFrame.
    // payload:
    //   uint8_t count;
    bool SendWantFrame(std::uint8_t count);

    // Mouse: type = kMouse.
    // payload:
    //   int32_t  x;
    //   int32_t  y;
    //   int32_t  wheel;
    //   uint32_t flags;
    bool SendMouse(std::int32_t x,
        std::int32_t y,
        std::int32_t wheel,
        std::uint32_t flags);

    // Keyboard: type = kKeyboard.
    // payload:
    //   uint16_t vk;
    //   uint16_t scan;
    //   uint8_t  is_down;
    bool SendKeyboard(std::uint16_t vk,
        std::uint16_t scan,
        std::uint8_t is_down);

    // Frame: type = kFrame.
    //
    // payload:
    //   uint16_t width;
    //   uint16_t height;
    //   uint32_t codec_fourcc;
    //   uint32_t flags;
    //   uint64_t timestamp_us;
    //   uint32_t data_size;
    //   uint8_t  data[data_size];
    //
    // data указывается как внешний буфер, EasyPackets его не копирует —
    // просто передаёт указатель дальше в sendPacketChunks().
    bool SendFrame(const std::uint8_t* data,
        std::uint32_t data_size,
        std::uint16_t width,
        std::uint16_t height,
        std::uint32_t codec_fourcc,
        std::uint32_t flags,
        std::uint64_t timestamp_us);

    // Log: type = kLog.
    // payload:
    //   uint64_t message;
    bool SendLog(std::uint64_t message);

private:
    IStreamBase& stream_;          // НЕ владеет.
    PacketDispatcher& dispatcher_; // НЕ владеет.
};

// ============================================================================
// Grow-only хранилище для частей пакета неизвестного размера
// ============================================================================

// Хранилище создаётся и управляется только PacketDispatcher, но
// IEasyPacket может использовать его в ParseFromBytes().
class PacketStorage {
public:
    // ВАЖНО: конструктор должен быть public, чтобы std::vector<PacketStorage>
    // мог создавать элементы.
    PacketStorage() = default;

    // Текущий размер данных.
    std::size_t Size() const;

    // Указатель на внутренний буфер (может быть nullptr, если Size()==0).
    std::uint8_t* GetPointer();
    const std::uint8_t* GetPointer() const;

    // Записать новые данные:
    //   - если size > текущего размера, буфер растёт (grow-only),
    //   - содержимое полностью перезаписывается новыми данными.
    void WriteData(const std::uint8_t* data, std::size_t size);

private:
    friend class PacketDispatcher;

    std::vector<std::uint8_t> buffer_;
};

// ============================================================================
// Базовый интерфейс пакетов
// ============================================================================

class IEasyPacket {
public:
    virtual ~IEasyPacket() = default;

    // Тип пакета (Mouse/Keyboard/Frame/Log/…).
    virtual EasyPacketType Type() const = 0;

    // Сколько независимых grow-only хранилищ нужно пакету.
    // По умолчанию 0. FramePacket переопределяет и возвращает 1.
    virtual std::size_t RequiredStorageCount() const { return 0; }

protected:
    // Собрать пакет и отправить его через IStreamBase::sendPacketChunks().
    // ДОСТУПНО ТОЛЬКО ДЛЯ PacketDispatcher (friend).
    virtual bool BuildAndSend(IStreamBase& stream) const = 0;

    // Распарсить пакет из байтов.
    // hdr           — уже распарсенный EasyPacketHeader.
    // payload       — указатель на payload (сразу после hdr).
    // payload_len   — длина payload в байтах (hdr.payload_size, проверенная заранее).
    // storages      — массив grow-only хранилищ (может быть nullptr, если storage_count == 0).
    // storage_count — размер массива storages.
    //
    // Должен заполнить поля объекта (*this) и вернуть true при успехе.
    // ДОСТУПНО ТОЛЬКО ДЛЯ PacketDispatcher (friend).
    virtual bool ParseFromBytes(const EasyPacketHeader& hdr,
        const std::uint8_t* payload,
        std::size_t payload_len,
        PacketStorage* storages,
        std::size_t storage_count) = 0;

    friend class PacketDispatcher;
};

// ============================================================================
// Конкретные пакеты
// ============================================================================

// WantFrame:
// payload:
//   uint8_t count;
class WantFramePacket : public IEasyPacket {
public:
    WantFramePacket() = default;
    WantFramePacket(std::uint8_t count)
        : count_(count) {}

    EasyPacketType Type() const override;

    // Поля оставлены публичными для удобного чтения из callback'ов.
    std::uint8_t count_ = 0;

protected:
    bool BuildAndSend(IStreamBase& stream) const override;
    bool ParseFromBytes(const EasyPacketHeader& hdr,
        const std::uint8_t* payload,
        std::size_t payload_len,
        PacketStorage* storages,
        std::size_t storage_count) override;
};

// MousePacket:
// payload:
//   int32_t  x;
//   int32_t  y;
//   int32_t  wheel;
//   uint32_t flags;
class MousePacket : public IEasyPacket {
public:
    MousePacket() = default;
    MousePacket(std::int32_t x,
        std::int32_t y,
        std::int32_t wheel,
        std::uint32_t flags)
        : x_(x), y_(y), wheel_(wheel), flags_(flags) {}

    EasyPacketType Type() const override;

    // Поля оставлены публичными для удобного чтения из callback'ов.
    std::int32_t x_ = 0;
    std::int32_t y_ = 0;
    std::int32_t wheel_ = 0;
    std::uint32_t flags_ = 0;

protected:
    bool BuildAndSend(IStreamBase& stream) const override;
    bool ParseFromBytes(const EasyPacketHeader& hdr,
        const std::uint8_t* payload,
        std::size_t payload_len,
        PacketStorage* storages,
        std::size_t storage_count) override;
};

// KeyboardPacket:
// payload:
//   uint16_t vk;
//   uint16_t scan;
//   uint8_t  is_down;
class KeyboardPacket : public IEasyPacket {
public:
    KeyboardPacket() = default;
    KeyboardPacket(std::uint16_t vk,
        std::uint16_t scan,
        std::uint8_t is_down)
        : vk_(vk), scan_(scan), is_down_(is_down) {}

    EasyPacketType Type() const override;

    std::uint16_t vk_ = 0;
    std::uint16_t scan_ = 0;
    std::uint8_t is_down_ = 0;

protected:
    bool BuildAndSend(IStreamBase& stream) const override;
    bool ParseFromBytes(const EasyPacketHeader& hdr,
        const std::uint8_t* payload,
        std::size_t payload_len,
        PacketStorage* storages,
        std::size_t storage_count) override;
};

// FramePacket:
// payload:
//   uint16_t width;
//   uint16_t height;
//   uint32_t codec_fourcc;
//   uint32_t flags;
//   uint64_t timestamp_us;
//   uint32_t data_size;
//   uint8_t  data[data_size];
//
// Для отправки:
//   - data_ / data_size_ указывают на внешний буфер (невладеющий указатель).
// Для приёма:
//   - данные копируются в grow-only хранилище PacketStorage[0],
//     data_ / data_size_ указывают на storage.GetPointer()/Size().
class FramePacket : public IEasyPacket {
public:
    FramePacket() = default;
    FramePacket(std::uint16_t width,
        std::uint16_t height,
        std::uint32_t codec_fourcc,
        std::uint32_t flags,
        std::uint64_t timestamp_us,
        const std::uint8_t* data,
        std::uint32_t data_size)
        : width_(width),
        height_(height),
        codec_fourcc_(codec_fourcc),
        flags_(flags),
        timestamp_us_(timestamp_us),
        data_(data),
        data_size_(data_size) {}

    EasyPacketType Type() const override;

    std::size_t RequiredStorageCount() const override { return 0; }

    std::uint16_t width_ = 0;
    std::uint16_t height_ = 0;
    std::uint32_t codec_fourcc_ = 0;
    std::uint32_t flags_ = 0;
    std::uint64_t timestamp_us_ = 0;

    const std::uint8_t* data_ = nullptr;  // невладеющий указатель
    std::uint32_t data_size_ = 0;

protected:
    bool BuildAndSend(IStreamBase& stream) const override;
    bool ParseFromBytes(const EasyPacketHeader& hdr,
        const std::uint8_t* payload,
        std::size_t payload_len,
        PacketStorage* storages,
        std::size_t storage_count) override;
};

// LogPacket: type = EasyPacketType::kLog, payload = uint64_t message.
class LogPacket : public IEasyPacket {
public:
    LogPacket() = default;
    explicit LogPacket(std::uint64_t message) : message_(message) {}

    EasyPacketType Type() const override;

    std::uint64_t message_ = 0;

protected:
    bool BuildAndSend(IStreamBase& stream) const override;
    bool ParseFromBytes(const EasyPacketHeader& hdr,
        const std::uint8_t* payload,
        std::size_t payload_len,
        PacketStorage* storages,
        std::size_t storage_count) override;
};

// ============================================================================
// Диспетчер пакетов: регистрация обработчиков и разбор/отправка
// ============================================================================

// Коллбек после успешного разбора пакета.
using PacketCallbackFn = std::function<void(const IEasyPacket&)>;

struct PacketRegistryEntry {
    EasyPacketDirection direction = EasyPacketDirection::kBoth;
    // Фабрика создаёт пустой пакет соответствующего типа.
    std::function<std::unique_ptr<IEasyPacket>()> factory;
    // Пользовательский callback, вызывается после ParseFromBytes().
    PacketCallbackFn callback;
    // Grow-only хранилища для данного типа пакета.
    std::vector<PacketStorage> storages;
};

struct EasyPacketTypeHash {
    std::size_t operator()(EasyPacketType type) const noexcept {
        return static_cast<std::size_t>(type);
    }
};

class PacketDispatcher {
public:
    // Регистрация типа пакета:
    //   type      — тип (kMouse, kKeyboard, kFrame, kLog, ...).
    //   direction — направление (Send/Recv/Both).
    //   factory   — создаёт instance правильного класса.
    //   callback  — вызывается, когда пакет этого типа успешно распарсен.
    //
    // Правила:
    //   - kSend: ProcessPacket() такие пакеты игнорирует, но их можно
    //            использовать для отправки через SendPacket()/SendXXX().
    //   - kRecv: ProcessPacket() может разбирать и вызывать callback, но
    //            SendPacket()/SendXXX() вернёт false для такого типа.
    //   - kBoth: разрешены и отправка, и приём.
    void RegisterPacket(EasyPacketType type,
        EasyPacketDirection direction,
        std::function<std::unique_ptr<IEasyPacket>()> factory,
        PacketCallbackFn callback);

    // Разобрать и обработать входящий пакет.
    // Возвращает true, если пакет корректен и обработан; иначе false.
    bool ProcessPacket(const std::uint8_t* data, std::size_t size) const;

    // Базовый способ отправки:
    //   - проверяет, что тип зарегистрирован;
    //   - проверяет направление (не kRecv);
    //   - вызывает внутренний BuildAndSend().
    bool SendPacket(IStreamBase& stream, const IEasyPacket& packet) const;

    // Удобные helper'ы для отправки конкретных типов.
    bool SendWantFrame(IStreamBase& stream,
        std::uint8_t count) const;
    
    bool SendMouse(IStreamBase& stream,
        std::int32_t x,
        std::int32_t y,
        std::int32_t wheel,
        std::uint32_t flags) const;

    bool SendKeyboard(IStreamBase& stream,
        std::uint16_t vk,
        std::uint16_t scan,
        std::uint8_t is_down) const;

    bool SendFrame(IStreamBase& stream,
        const std::uint8_t* data,
        std::uint32_t data_size,
        std::uint16_t width,
        std::uint16_t height,
        std::uint32_t codec_fourcc,
        std::uint32_t flags,
        std::uint64_t timestamp_us) const;

    bool SendLog(IStreamBase& stream,
        std::uint64_t message) const;

    // Найти запись в реестре (может вернуть nullptr, если не зарегистрировано).
    const PacketRegistryEntry* Find(EasyPacketType type) const;

private:
    std::unordered_map<EasyPacketType,
        PacketRegistryEntry,
        EasyPacketTypeHash>
        registry_;
};
