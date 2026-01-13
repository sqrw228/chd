#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

#include <condition_variable>
#include <memory>
#include <mutex>
#include <vector>
#include <cassert>

// Потокобезопасная очередь "пакетов байт" поверх фиксированного буфера.
// Буфер выделяется один раз в конструкторе, далее динамических аллокаций нет.
// Писатель создаёт сессию через StartWriteSession(packet_size), записывает
// байты через ByteStreamWriter::Write(), затем вызывает Signal(), после чего
// ждущий поток может получить пакет через Wait() в виде ByteDataBlock.
//
// Wait() блокируется, пока:
//   * не появится готовый пакет (Signal() от писателя),
//   * или не будет вызван AbortWaits().
//
// AbortWaits() прерывает все текущие и будущие Wait(), пока не будет
// вызван ResetAbort().
//
// Важно:
//  * zero-copy: читатель получает указатель прямо в общий буфер;
//  * zero-allocate: после создания ByteStreamQueue динамических аллокаций нет;
//  * поддерживается множество писателей, но чтение FIFO (один потребитель).
class ByteStreamQueue {
public:
    class ByteDataBlock;
    class ByteStreamWriter;

    // buffer_size  - общий размер внутреннего буфера в байтах (должен быть > 0).
    // max_packets  - максимальное число одновременно находящихся в очереди
    //                "пакетов" + внутренних паддингов (для выравнивания при
    //                переходе через конец буфера). Если сильно не знаешь,
    //                можно взять что-то вроде buffer_size / средний_размер_пакета.
    explicit ByteStreamQueue(std::size_t buffer_size,
        std::size_t max_packets = 1024);

    ~ByteStreamQueue();

    ByteStreamQueue(const ByteStreamQueue&) = delete;
    ByteStreamQueue& operator=(const ByteStreamQueue&) = delete;

    // Начать сессию записи одного "пакета" ровно packet_size байт.
    //
    // packet_size:
    //   * должен быть > 0 и <= buffer_size;
    //   * StartWriteSession блокируется, пока не появится непрерывный участок
    //     свободного буфера нужного размера и свободный слот метаданных;
    //   * возвращает невалидный ByteStreamWriter, если очередь в состоянии "аборт".
    //
    // Важно: фактически записанный объём может быть < packet_size, но под этот
    // пакет резервируется ровно packet_size байт буфера, которые будут
    // освобождены только после Release() соответствующего ByteDataBlock.
    ByteStreamWriter StartWriteSession(std::size_t packet_size);

    // Заблокироваться до прихода следующего пакета.
    //
    // Возвращает:
    //   * непустой ByteDataBlock, если пакет есть;
    //   * пустой ByteDataBlock (operator bool() == false), если был вызван
    //     AbortWaits() и очередь сейчас в состоянии "аборт".
    //
    // Блок остаётся валидным до вызова Release() или до разрушения объекта.
    ByteDataBlock Wait();

    // Прерывает все текущие и будущие Wait(), пока не будет вызван ResetAbort().
    // Пакеты в буфере не трогаются (можно потом сделать Reset()).
    void AbortWaits();

    // Очищает все пакеты и освобождает весь буфер (логически).
    // Флаг "аборт" не изменяется.
    //
    // Предполагается, что к моменту вызова нет активного ByteDataBlock /
    // ByteStreamWriter; иначе поведение не определено.
    void Reset();

    // Снимает флаг "аборт", поставленный AbortWaits(), и позволяет Wait()
    // и StartWriteSession снова блокироваться и работать.
    void ResetAbort();

    // Текущее количество байт в уже подготовленных, но ещё не выданных
    // через Wait() пакетах.
    std::size_t Size() const;

private:
    struct Segment;
    struct SharedState;

    static std::size_t NextIndex(std::size_t index, std::size_t limit);

    // ---------------------------------------------------------------
    // Общие данные, разделяемые между очередью и обёртками.
    struct SharedState {
        // Буфер данных.
        std::unique_ptr<std::uint8_t[]> buffer;
        std::size_t buffer_size = 0;

        // Описатели сегментов (пакеты + паддинги).
        std::vector<Segment> segments;
        std::size_t max_segments = 0;

        // Индексы кольцевой очереди сегментов.
        std::size_t head_index = 0;   // самый старый активный сегмент
        std::size_t tail_index = 0;   // позиция для следующего сегмента
        std::size_t active_segments = 0;

        // Кольцевые указатели в байтовом буфере.
        std::size_t head_offset = 0;  // начало области занятых байт
        std::size_t tail_offset = 0;  // конец области занятых байт (точка записи)
        std::size_t used_capacity = 0;  // суммарный capacity всех активных сегментов

        bool aborted = false;

        mutable std::mutex mutex;
        std::condition_variable cv_data;   // для Wait()
        std::condition_variable cv_space;  // для StartWriteSession()
    };

    // Состояние одного сегмента буфера.
    struct Segment {
        enum class State : std::uint8_t {
            kFree,          // слот свободен
            kReserved,      // StartWriteSession зарезервировал, Signal ещё не был
            kReady,         // пакет готов, ждёт выдачи через Wait()
            kInUse,         // пакет выдан Wait(), ждём Release()
            kPaddingReady   // внутренний "пустой" сегмент для выравнивания
        };

        std::size_t offset = 0;    // начало сегмента в буфере
        std::size_t capacity = 0;  // зарезервированный размер (для управления буфером)
        std::size_t size = 0;      // фактический размер данных (для kReady/kInUse)

        State state = State::kFree;
    };

    std::shared_ptr<SharedState> state_;
};

// RAII-обёртка вокруг готового пакета.
class ByteStreamQueue::ByteDataBlock {
public:
    ByteDataBlock() = default;
    ByteDataBlock(const ByteDataBlock&) = delete;
    ByteDataBlock& operator=(const ByteDataBlock&) = delete;

    ByteDataBlock(ByteDataBlock&& other) noexcept { MoveFrom(std::move(other)); }
    ByteDataBlock& operator=(ByteDataBlock&& other) noexcept {
        if (this != &other) {
            Release();
            MoveFrom(std::move(other));
        }
        return *this;
    }

    ~ByteDataBlock() { Release(); }

    std::uint8_t* data() const { return data_; }
    std::size_t size() const { return size_; }

    void Release();

    explicit operator bool() const {
        return !released_ && data_ != nullptr && size_ != 0;
    }

private:
    friend class ByteStreamQueue;

    ByteDataBlock(std::shared_ptr<SharedState> state, std::size_t segment_index);

    void MoveFrom(ByteDataBlock&& other) noexcept {
        state_ = std::move(other.state_);
        segment_index_ = other.segment_index_;
        data_ = other.data_;
        size_ = other.size_;
        released_ = other.released_;

        other.segment_index_ = kInvalidSegment;
        other.data_ = nullptr;
        other.size_ = 0;
        other.released_ = true;
    }

    static constexpr std::size_t kInvalidSegment =
        static_cast<std::size_t>(-1);

    std::weak_ptr<SharedState> state_;
    std::size_t segment_index_ = kInvalidSegment;
    std::uint8_t* data_ = nullptr;
    std::size_t size_ = 0;
    bool released_ = true;
};

// Писатель одного пакета.
class ByteStreamQueue::ByteStreamWriter {
public:
    ByteStreamWriter() = default;
    ByteStreamWriter(const ByteStreamWriter&) = delete;
    ByteStreamWriter& operator=(const ByteStreamWriter&) = delete;

    ByteStreamWriter(ByteStreamWriter&& other) noexcept {
        MoveFrom(std::move(other));
    }
    ByteStreamWriter& operator=(ByteStreamWriter&& other) noexcept {
        if (this != &other) {
            MoveFrom(std::move(other));
        }
        return *this;
    }

    ~ByteStreamWriter() = default;

    bool Write(const std::uint8_t* src, std::size_t len);

    // Zero-copy API:
    //  - AcquireWriteBuffer: даёт указатель на внутренний буфер и максимальный размер,
    //    который можно записать одним куском.
    //  - Commit: сообщает, что было записано len байт (len <= max_len).
    uint8_t* AcquireWriteBuffer(std::size_t* max_len);
    bool Commit(std::size_t len);

    void Signal();

    bool IsValid() const {
        return !signalled_ && segment_index_ != kInvalidSegment;
    }

private:
    friend class ByteStreamQueue;

    ByteStreamWriter(std::shared_ptr<SharedState> state,
        std::size_t segment_index,
        std::size_t capacity)
        : state_(std::move(state)),
        segment_index_(segment_index),
        capacity_(capacity) {}

    void MoveFrom(ByteStreamWriter&& other) noexcept {
        state_ = std::move(other.state_);
        segment_index_ = other.segment_index_;
        capacity_ = other.capacity_;
        written_ = other.written_;
        signalled_ = other.signalled_;

        other.segment_index_ = kInvalidSegment;
        other.capacity_ = 0;
        other.written_ = 0;
        other.signalled_ = true;
    }

    static constexpr std::size_t kInvalidSegment =
        static_cast<std::size_t>(-1);

    std::weak_ptr<SharedState> state_;
    std::size_t segment_index_ = kInvalidSegment;
    std::size_t capacity_ = 0;
    std::size_t written_ = 0;
    bool signalled_ = false;
};

// ===================== Реализация =======================

inline std::size_t ByteStreamQueue::NextIndex(std::size_t index,
    std::size_t limit) {
    ++index;
    if (index >= limit) index = 0;
    return index;
}

inline ByteStreamQueue::ByteStreamQueue(std::size_t buffer_size,
    std::size_t max_packets)
    : state_(std::make_shared<SharedState>()) {
    if (buffer_size == 0) {
        buffer_size = 1;
    }
    if (max_packets == 0) {
        max_packets = 1;
    }

    state_->buffer =
        std::unique_ptr<std::uint8_t[]>(new std::uint8_t[buffer_size]);
    state_->buffer_size = buffer_size;

    state_->segments.resize(max_packets);
    state_->max_segments = max_packets;

    state_->head_index = 0;
    state_->tail_index = 0;
    state_->active_segments = 0;
    state_->head_offset = 0;
    state_->tail_offset = 0;
    state_->used_capacity = 0;
    state_->aborted = false;
}

inline ByteStreamQueue::~ByteStreamQueue() {
    auto state = state_;
    if (!state) return;

    {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->aborted = true;
    }
    state->cv_data.notify_all();
    state->cv_space.notify_all();
}

inline ByteStreamQueue::ByteStreamWriter
ByteStreamQueue::StartWriteSession(std::size_t packet_size) {
    auto state = state_;
    if (!state || packet_size == 0) {
        return ByteStreamWriter();
    }
    if (packet_size > state->buffer_size) {
        return ByteStreamWriter();
    }

    std::unique_lock<std::mutex> lock(state->mutex);

    while (true) {
        if (state->aborted) {
            return ByteStreamWriter();
        }

        // ВАЖНО: если очередь пуста, нормализуем позицию в буфере.
        if (state->active_segments == 0) {
            state->head_offset = 0;
            state->tail_offset = 0;
            state->used_capacity = 0;
        }

        const std::size_t free_capacity =
            state->buffer_size - state->used_capacity;

        if (free_capacity < packet_size) {
            state->cv_space.wait(lock);
            continue;
        }

        std::size_t contiguous_free = 0;
        if (state->active_segments == 0) {
            // после нормализации tail_offset == 0
            contiguous_free = state->buffer_size;
        }
        else if (state->tail_offset >= state->head_offset) {
            contiguous_free = state->buffer_size - state->tail_offset;
        }
        else {
            contiguous_free = state->head_offset - state->tail_offset;
        }

        bool need_wrap_padding = false;
        std::size_t needed_segments = 1;

        if (packet_size <= contiguous_free) {
            need_wrap_padding = false;
            needed_segments = 1;
        }
        else {
            if (state->active_segments > 0 &&
                state->tail_offset >= state->head_offset &&
                packet_size <= state->head_offset) {
                need_wrap_padding = true;
                needed_segments = 2;  // паддинг + реальный пакет
            }
            else {
                state->cv_space.wait(lock);
                continue;
            }
        }

        if (state->active_segments + needed_segments > state->max_segments) {
            state->cv_space.wait(lock);
            continue;
        }

        if (need_wrap_padding) {
            const std::size_t pad_size = state->buffer_size - state->tail_offset;

            const std::size_t pad_index = state->tail_index;
            Segment& pad_seg = state->segments[pad_index];
            pad_seg.offset = state->tail_offset;
            pad_seg.capacity = pad_size;
            pad_seg.size = 0;
            pad_seg.state = Segment::State::kPaddingReady;

            state->tail_offset = 0;
            state->used_capacity += pad_size;
            ++state->active_segments;
            state->tail_index = NextIndex(state->tail_index, state->max_segments);

            state->cv_data.notify_all();
        }

        const std::size_t segment_index = state->tail_index;
        Segment& seg = state->segments[segment_index];
        seg.offset = state->tail_offset;
        seg.capacity = packet_size;
        seg.size = 0;
        seg.state = Segment::State::kReserved;

        state->tail_offset += packet_size;
        if (state->tail_offset == state->buffer_size) {
            state->tail_offset = 0;
        }
        state->used_capacity += packet_size;
        ++state->active_segments;
        state->tail_index = NextIndex(state->tail_index, state->max_segments);

        if (state->active_segments == 1) {
            state->head_offset = seg.offset;
            state->head_index = segment_index;
        }

        assert(seg.offset + seg.capacity <= state->buffer_size);

        return ByteStreamWriter(state, segment_index, packet_size);
    }
}

inline ByteStreamQueue::ByteDataBlock ByteStreamQueue::Wait() {
    auto state = state_;
    if (!state) {
        return ByteDataBlock();
    }

    std::unique_lock<std::mutex> lock(state->mutex);

    while (true) {
        state->cv_data.wait(lock, [&]() {
            if (state->aborted) return true;
            if (state->active_segments == 0) return false;
            const Segment& head_seg = state->segments[state->head_index];
            return head_seg.state == Segment::State::kReady ||
                head_seg.state == Segment::State::kPaddingReady;
            });

        if (state->aborted) {
            return ByteDataBlock();
        }

        Segment& head_seg = state->segments[state->head_index];

        if (head_seg.state == Segment::State::kPaddingReady) {
            head_seg.state = Segment::State::kFree;

            state->head_offset =
                (head_seg.offset + head_seg.capacity) % state->buffer_size;
            state->used_capacity -= head_seg.capacity;

            state->head_index =
                NextIndex(state->head_index, state->max_segments);
            --state->active_segments;

            if (state->active_segments == 0) {
                state->head_offset = 0;
                state->tail_offset = 0;
                state->used_capacity = 0;
                state->head_index = 0;
                state->tail_index = 0;
            }

            state->cv_space.notify_all();
            continue;
        }

        if (head_seg.state == Segment::State::kReady) {
            head_seg.state = Segment::State::kInUse;

            auto shared = state;
            ByteDataBlock block(shared, state->head_index);
            return block;
        }
    }
}

inline void ByteStreamQueue::AbortWaits() {
    auto state = state_;
    if (!state) return;

    {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->aborted = true;
    }
    state->cv_data.notify_all();
    state->cv_space.notify_all();
}

inline void ByteStreamQueue::Reset() {
    auto state = state_;
    if (!state) return;

    {
        std::lock_guard<std::mutex> lock(state->mutex);

        for (auto& seg : state->segments) {
            seg.offset = 0;
            seg.capacity = 0;
            seg.size = 0;
            seg.state = Segment::State::kFree;
        }

        state->head_index = 0;
        state->tail_index = 0;
        state->active_segments = 0;
        state->head_offset = 0;
        state->tail_offset = 0;
        state->used_capacity = 0;
    }

    state->cv_space.notify_all();
    state->cv_data.notify_all();
}

inline void ByteStreamQueue::ResetAbort() {
    auto state = state_;
    if (!state) return;

    std::lock_guard<std::mutex> lock(state->mutex);
    state->aborted = false;
}

inline std::size_t ByteStreamQueue::Size() const {
    auto state = state_;
    if (!state) return 0;

    std::lock_guard<std::mutex> lock(state->mutex);

    if (state->active_segments == 0) return 0;

    std::size_t total = 0;
    std::size_t index = state->head_index;
    for (std::size_t i = 0; i < state->active_segments; ++i) {
        const Segment& seg = state->segments[index];
        if (seg.state == Segment::State::kReady ||
            seg.state == Segment::State::kInUse) {
            total += seg.size;
        }
        index = NextIndex(index, state->max_segments);
    }
    return total;
}

// ----------------- ByteDataBlock -----------------

inline ByteStreamQueue::ByteDataBlock::ByteDataBlock(
    std::shared_ptr<SharedState> state, std::size_t segment_index)
    : state_(state), segment_index_(segment_index), released_(false) {
    auto shared = state_.lock();
    if (!shared || segment_index_ >= shared->max_segments) {
        segment_index_ = kInvalidSegment;
        data_ = nullptr;
        size_ = 0;
        released_ = true;
        return;
    }

    const Segment& seg = shared->segments[segment_index_];
    data_ = shared->buffer.get() + seg.offset;
    size_ = seg.size;
}

inline void ByteStreamQueue::ByteDataBlock::Release() {
    if (released_) return;

    auto shared = state_.lock();
    if (!shared || segment_index_ == kInvalidSegment) {
        released_ = true;
        data_ = nullptr;
        size_ = 0;
        return;
    }

    std::unique_lock<std::mutex> lock(shared->mutex);

    if (segment_index_ >= shared->max_segments) {
        released_ = true;
        data_ = nullptr;
        size_ = 0;
        return;
    }

    Segment& seg = shared->segments[segment_index_];

    if (seg.state == Segment::State::kInUse &&
        segment_index_ == shared->head_index) {
        seg.state = Segment::State::kFree;

        shared->head_offset =
            (seg.offset + seg.capacity) % shared->buffer_size;
        shared->used_capacity -= seg.capacity;

        shared->head_index =
            ByteStreamQueue::NextIndex(shared->head_index, shared->max_segments);
        --shared->active_segments;

        if (shared->active_segments == 0) {
            shared->head_offset = 0;
            shared->tail_offset = 0;
            shared->used_capacity = 0;
            shared->head_index = 0;
            shared->tail_index = 0;
        }

        shared->cv_space.notify_all();
    }

    released_ = true;
    data_ = nullptr;
    size_ = 0;
}

// ----------------- ByteStreamWriter -----------------

// ----------------- ByteStreamWriter -----------------

inline uint8_t* ByteStreamQueue::ByteStreamWriter::AcquireWriteBuffer(
    std::size_t* max_len) {
    if (!max_len || signalled_ || segment_index_ == kInvalidSegment) {
        return nullptr;
    }

    auto shared = state_.lock();
    if (!shared || segment_index_ >= shared->max_segments) {
        return nullptr;
    }

    if (written_ >= capacity_) {
        *max_len = 0;
        return nullptr;
    }

    const Segment& seg = shared->segments[segment_index_];
    const std::size_t remaining = capacity_ - written_;

    *max_len = remaining;
    return shared->buffer.get() + seg.offset + written_;
}

inline bool ByteStreamQueue::ByteStreamWriter::Commit(std::size_t len) {
    if (signalled_ || segment_index_ == kInvalidSegment) {
        return false;
    }

    if (len == 0) {
        return true;
    }

    auto shared = state_.lock();
    if (!shared || segment_index_ >= shared->max_segments) {
        return false;
    }

    if (written_ + len > capacity_) {
        return false;
    }

    written_ += len;
    return true;
}

inline bool ByteStreamQueue::ByteStreamWriter::Write(const std::uint8_t* src,
    std::size_t len) {
    if (!src || len == 0) {
        return false;
    }

    std::size_t max_len = 0;
    uint8_t* dst = AcquireWriteBuffer(&max_len);
    if (!dst || max_len == 0) {
        return false;
    }

    if (len > max_len) {
        len = max_len;
    }

    std::memcpy(dst, src, len);
    return Commit(len);
}

inline void ByteStreamQueue::ByteStreamWriter::Signal() {
    if (signalled_ || segment_index_ == kInvalidSegment) {
        return;
    }

    auto shared = state_.lock();
    if (!shared || segment_index_ >= shared->max_segments) {
        signalled_ = true;
        segment_index_ = kInvalidSegment;
        capacity_ = 0;
        written_ = 0;
        return;
    }

    std::lock_guard<std::mutex> lock(shared->mutex);

    Segment& seg = shared->segments[segment_index_];
    if (seg.state != Segment::State::kReserved) {
        signalled_ = true;
        segment_index_ = kInvalidSegment;
        capacity_ = 0;
        written_ = 0;
        return;
    }

    seg.size = written_;
    seg.state = Segment::State::kReady;

    signalled_ = true;

    shared->cv_data.notify_all();
}
