// RingBuf.h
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

#include <cstdint>
#include <cstddef>
#include <vector>
#include <mutex>
#include <condition_variable>
#include <functional>

// Небольшой вспомогательный буфер для write_chunks и dataPreprocessor.
struct RingPointers {
    uint8_t* data = nullptr;
    std::size_t size = 0;
};

// Callback для пост‑обработки данных прямо в кольцевом буфере.
// chunks указывает на один или несколько непрерывных фрагментов данных
// внутри кольца. Коллбэк может быть nullptr (тогда не вызывается).
using RingDataPreprocessor = std::function<void(const RingPointers* chunks,
    std::size_t num_chunks)>;

class RingBuf {
public:
    explicit RingBuf(std::size_t capacity);
    ~RingBuf() = default;

    RingBuf(const RingBuf&) = delete;
    RingBuf& operator=(const RingBuf&) = delete;
    RingBuf(RingBuf&&) = delete;
    RingBuf& operator=(RingBuf&&) = delete;

    // Очистка (буфер становится пустым).
    void Reset();

    // Внутренний размер (capacity + 1).
    std::size_t BufferSize() const noexcept { return size_; }
    // Логическая ёмкость (макс. число байт данных).
    std::size_t Capacity() const noexcept { return size_ - 1; }

    // Сколько байт свободно/занято (потокобезопасно).
    std::size_t BytesFree() const;
    std::size_t BytesUsed() const;

    bool IsFull() const { return BytesFree() == 0; }
    bool IsEmpty() const { return BytesUsed() == 0; }

    // Низкоуровневые указатели на голову/хвост (без гарантий консистентности,
    // но без data race — все чтения индексов под мьютексом).
    uint8_t* head_ptr();
    const uint8_t* head_ptr() const;
    uint8_t* tail_ptr();
    const uint8_t* tail_ptr() const;

    // Записать count байт из src.
    // Может перезаписывать старые данные при count > bytes_free().
    // Возвращает указатель на новую "head".
    //
    // Если preprocessor != nullptr, то после завершения записи вызывается
    //   preprocessor(chunks, num_chunks),
    // где chunks описывает только что записанный диапазон в кольце
    // (1–2 фрагмента, с указателями на внутренний буфер).
    uint8_t* Write(const uint8_t* src,
        std::size_t count,
        RingDataPreprocessor preprocessor = nullptr);

    // Записать несколько кусков подряд, держа одну блокировку.
    // Семантика эквивалентна последовательным вызовам write() для каждого
    // буфера из массива chunks (с теми же правилами overflow), но без
    // лишних lock/unlock.
    //
    // Возвращает указатель на "head" после записи последнего непустого куска.
    // Если все куски пустые, возвращает текущий head.
    //
    // Если preprocessor != nullptr, то после записи всех кусков вызывается
    //   preprocessor(chunks, num_chunks),
    // где chunks описывает совокупный записанный диапазон в кольце
    // (1–2 фрагмента).
    uint8_t* WriteChunks(const RingPointers* chunks,
        std::size_t num_chunks,
        RingDataPreprocessor preprocessor = nullptr);

    // Записать один single_chunk плюс массив chunks.
    //
    // Если bFirst == true:
    //   записывается [ single_chunk, chunks[0], chunks[1], ... ]
    // Если bFirst == false:
    //   записывается [ chunks[0], chunks[1], ..., single_chunk ]
    //
    // В остальном семантика записи и preprocessor такая же, как у write_chunks.
    uint8_t* WriteChunkAndChunks(const RingPointers single_chunk,
        bool bFirst,
        const RingPointers* chunks,
        std::size_t num_chunks,
        RingDataPreprocessor preprocessor = nullptr);

    // Прочитать максимум count байт из сокета в кольцо (как ringbuf_recv).
    // Может перезаписать старые данные, если read > bytes_free().
    //
    // Если preprocessor != nullptr и фактически было прочитано >0 байт,
    // вызывается preprocessor(chunks, num_chunks) ПОСЛЕ записи данных в кольцо,
    // где chunks описывает только что полученный диапазон.
    SSIZE_T RecvFrom(SOCKET fd,
        std::size_t count,
        RingDataPreprocessor preprocessor = nullptr);

    // Считать из кольца count байт в dst.
    // Если данных меньше, вернёт nullptr.
    // При успехе возвращает указатель на новую "tail".
    //
    // Если preprocessor != nullptr, вызывается ДО копирования в dst:
    //   preprocessor(chunks, num_chunks),
    // где chunks описывает диапазон, который будет считан (1–2 фрагмента).
    uint8_t* Read(uint8_t* dst,
        std::size_t count,
        RingDataPreprocessor preprocessor = nullptr);

    // Отправить по сокету максимум count байт из кольца (как ringbuf_send).
    // Если данных меньше count, возвращает 0.
    //
    // Если preprocessor != nullptr, вызывается ДО send():
    //   preprocessor(chunks, num_chunks),
    // где chunks описывает диапазон, который будет попытаться отправиться.
    SSIZE_T SendTo(SOCKET fd,
        std::size_t count,
        RingDataPreprocessor preprocessor = nullptr);

    // Логический discard: сдвинуть tail на count байт.
    // 0 при успехе, -1 если count > bytes_used().
    int Discard(std::size_t count);

    // Логический advance_head: занять count байт без записи.
    // 0 при успехе, -1 если count > bytes_free().
    int AdvanceHead(std::size_t count);

    // Блокирует поток, пока свободных байт не станет >= count.
    // count не должен превышать capacity().
    // Возвращает:
    //   true  — свободное место появилось;
    //   false — ожидание было прервано через abort_waits().
    bool WaitSpace(std::size_t count);

    // Вызываешь при shutdown/abort.
    void AbortWaits() {
        {
            std::lock_guard<std::mutex> lock(mtx_);
            aborted_ = true;
        }
        cv_free_.notify_all();  // разбудить всех ждущих
    }

    // Можно ещё сделать reset, если нужно переиспользовать буфер:
    void ResetAbort() {
        std::lock_guard<std::mutex> lock(mtx_);
        aborted_ = false;
    }

private:
    // Внутренние версии без блокировок (mtx_ уже захвачен).
    std::size_t BytesFreeNolock() const noexcept;
    std::size_t BytesUsedNolock() const noexcept {
        return Capacity() - BytesFreeNolock();
    }

    std::size_t next_index(std::size_t idx) const noexcept {
        return (idx + 1) % size_;
    }

    // Внутренний метод записи без блокировок.
    // Семантика полностью совпадает с write(), но вызывается при уже
    // захваченном mtx_.
    uint8_t* WriteNolock(const uint8_t* src, std::size_t count);

    // Внутренний метод записи нескольких кусков при уже захваченном mtx_.
    // Реализует всю логику write_chunks (и post‑processing).
    uint8_t* WriteChunksNolock(const RingPointers* chunks,
        std::size_t num_chunks,
        RingDataPreprocessor preprocessor);

    // Построить до двух фрагментов (chunks) для диапазона [start, start+len)
    // внутри кольца. Предполагается, что mtx_ захвачен.
    void BuildChunksForRange(std::size_t start,
        std::size_t len,
        RingPointers* out_chunks,
        std::size_t* out_count) const;

    std::vector<uint8_t> buf_;   // размер = capacity + 1
    std::size_t          size_;  // внутренний размер
    std::size_t          head_;  // индекс следующей записи
    std::size_t          tail_;  // индекс следующего чтения
    mutable std::mutex   mtx_;
    mutable std::condition_variable cv_free_;

    bool aborted_ = false;
};
