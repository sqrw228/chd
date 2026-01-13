// RingBuf.cpp
#include "RingBuf.h"

#include <algorithm>
#include <cassert>
#include <cstring>

RingBuf::RingBuf(std::size_t capacity)
    : buf_(capacity + 1),
    size_(capacity + 1),
    head_(0),
    tail_(0) {
    // capacity может быть 0 — это странно, но математически работает.
}

void RingBuf::Reset() {
    std::unique_lock<std::mutex> lock(mtx_);
    head_ = tail_ = 0;
    lock.unlock();
    cv_free_.notify_all();  // всё стало свободным
}

std::size_t RingBuf::BytesFreeNolock() const noexcept {
    if (head_ >= tail_) {
        // Сколько занято: head_ - tail_, остальное — free.
        return Capacity() - (head_ - tail_);
    }

    // Хвост "впереди" головы.
    return tail_ - head_ - 1;
}

std::size_t RingBuf::BytesFree() const {
    std::lock_guard<std::mutex> lock(mtx_);
    return BytesFreeNolock();
}

std::size_t RingBuf::BytesUsed() const {
    std::lock_guard<std::mutex> lock(mtx_);
    return BytesUsedNolock();
}

uint8_t* RingBuf::head_ptr() {
    std::lock_guard<std::mutex> lock(mtx_);
    return buf_.data() + head_;
}

const uint8_t* RingBuf::head_ptr() const {
    std::lock_guard<std::mutex> lock(mtx_);
    return buf_.data() + head_;
}

uint8_t* RingBuf::tail_ptr() {
    std::lock_guard<std::mutex> lock(mtx_);
    return buf_.data() + tail_;
}

const uint8_t* RingBuf::tail_ptr() const {
    std::lock_guard<std::mutex> lock(mtx_);
    return buf_.data() + tail_;
}

uint8_t* RingBuf::WriteNolock(const uint8_t* src, std::size_t count) {
    // Ничего писать не нужно — просто вернуть текущий head.
    if (count == 0) {
        return buf_.data() + head_;
    }

    const std::size_t buf_size = size_;
    const bool overflow = (count > BytesFreeNolock());

    std::size_t nrecv = 0;
    while (nrecv != count) {
        const std::size_t linear =
            std::min(buf_size - head_, count - nrecv);
        std::memcpy(buf_.data() + head_, src + nrecv, linear);
        head_ += linear;
        nrecv += linear;
        if (head_ == buf_size) {
            head_ = 0;
        }
    }

    if (overflow) {
        // Потеряли старые данные, tail_ становится на байт за head_.
        tail_ = next_index(head_);
        assert(BytesFreeNolock() == 0);
    }

    return buf_.data() + head_;
}

void RingBuf::BuildChunksForRange(std::size_t start,
    std::size_t len,
    RingPointers* out_chunks,
    std::size_t* out_count) const {
    assert(out_chunks);
    assert(out_count);

    *out_count = 0;
    if (len == 0) {
        return;
    }

    const std::size_t buf_size = size_;
    if (buf_size == 0) {
        return;
    }

    const std::size_t max_span = Capacity();
    if (max_span == 0) {
        // Нулевая ёмкость — нечего отдавать наружу.
        return;
    }

    // Если логический диапазон len больше, чем кольцо физически может хранить,
    // мы можем безопасно представить только ПОСЛЕДНИЕ max_span байт.
    if (len > max_span) {
        const std::size_t skip = len - max_span;
        // Сдвигаем start вперёд по кольцу, чтобы "отрезать" самые старые байты.
        start = (start + skip) % buf_size;
        len = max_span;
    }

    // На этом этапе гарантировано: 0 < len <= capacity() < buf_size.

    // Первый линейный фрагмент от start до конца буфера.
    const std::size_t first_len =
        std::min(len, buf_size - start);

    out_chunks[0].data = const_cast<uint8_t*>(buf_.data() + start);
    out_chunks[0].size = first_len;
    *out_count = 1;

    // Второй фрагмент — от начала буфера, если диапазон "перевалил" через конец.
    if (first_len < len) {
        const std::size_t second_len = len - first_len;
        out_chunks[1].data = const_cast<uint8_t*>(buf_.data());
        out_chunks[1].size = second_len;
        *out_count = 2;
    }
}

uint8_t* RingBuf::Write(const uint8_t* src,
    std::size_t count,
    RingDataPreprocessor preprocessor) {
    if (count == 0) {
        std::lock_guard<std::mutex> lock(mtx_);
        return buf_.data() + head_;
    }

    const auto* u8src = static_cast<const uint8_t*>(src);
    std::lock_guard<std::mutex> lock(mtx_);

    // Запоминаем позицию головы ДО записи.
    const std::size_t start = head_;
    uint8_t* result = WriteNolock(u8src, count);

    if (preprocessor) {
        RingPointers chunks[2];
        std::size_t num_chunks = 0;

        // BuildChunksForRange сама:
        //   - обрежет диапазон до capacity(), если count > capacity();
        //   - скорректирует start так, чтобы описывать только живые байты.
        BuildChunksForRange(start, count, chunks, &num_chunks);

        if (num_chunks > 0) {
            preprocessor(chunks, num_chunks);
        }
    }

    return result;
}

uint8_t* RingBuf::WriteChunksNolock(const RingPointers* chunks,
    std::size_t num_chunks,
    RingDataPreprocessor preprocessor) {
    const std::size_t start = head_;
    std::size_t total_written = 0;
    uint8_t* result = nullptr;

    for (std::size_t i = 0; i < num_chunks; ++i) {
        const RingPointers& db = chunks[i];
        if (!db.data || db.size == 0) {
            continue;
        }

        const auto* u8src = static_cast<const uint8_t*>(db.data);
        result = WriteNolock(u8src, db.size);
        total_written += db.size;
    }

    if (!result) {
        // Все куски были пустыми — возвращаем текущий head.
        return buf_.data() + head_;
    }

    if (preprocessor && total_written > 0) {
        RingPointers written_chunks[2];
        std::size_t written_count = 0;

        // BuildChunksForRange сама обрежет диапазон,
        // если total_written > capacity().
        BuildChunksForRange(start,
            total_written,
            written_chunks,
            &written_count);

        if (written_count > 0) {
            preprocessor(written_chunks, written_count);
        }
    }

    return result;
}

uint8_t* RingBuf::WriteChunks(const RingPointers* chunks,
    std::size_t num_chunks,
    RingDataPreprocessor preprocessor) {
    if (chunks == nullptr || num_chunks == 0) {
        std::lock_guard<std::mutex> lock(mtx_);
        return buf_.data() + head_;
    }

    std::lock_guard<std::mutex> lock(mtx_);
    return WriteChunksNolock(chunks, num_chunks, preprocessor);
}

uint8_t* RingBuf::WriteChunkAndChunks(const RingPointers single_chunk,
    bool bFirst,
    const RingPointers* chunks,
    std::size_t num_chunks,
    RingDataPreprocessor preprocessor) {
    const bool have_single =
        (single_chunk.data != nullptr && single_chunk.size > 0);

    // Есть ли хоть один непустой кусок в массиве chunks.
    bool have_array = false;
    if (chunks && num_chunks > 0) {
        for (std::size_t i = 0; i < num_chunks; ++i) {
            if (chunks[i].data && chunks[i].size > 0) {
                have_array = true;
                break;
            }
        }
    }

    if (!have_single && !have_array) {
        // Нечего писать — просто вернуть текущий head.
        std::lock_guard<std::mutex> lock(mtx_);
        return buf_.data() + head_;
    }

    std::lock_guard<std::mutex> lock(mtx_);

    const std::size_t start = head_;
    std::size_t total_written = 0;
    uint8_t* result = nullptr;

    auto accumulate_size = [](const RingPointers* arr,
        std::size_t n) -> std::size_t {
            std::size_t sum = 0;
            for (std::size_t i = 0; i < n; ++i) {
                if (arr[i].data && arr[i].size > 0) {
                    sum += arr[i].size;
                }
            }
            return sum;
        };

    // Пишем single_chunk перед основным массивом.
    if (bFirst && have_single) {
        RingPointers single_arr[1] = { single_chunk };
        result = WriteChunksNolock(single_arr, 1, nullptr);
        total_written += single_chunk.size;
    }

    // Пишем основной массив chunks.
    if (have_array) {
        result = WriteChunksNolock(chunks, num_chunks, nullptr);
        total_written += accumulate_size(chunks, num_chunks);
    }

    // Пишем single_chunk после основного массива.
    if (!bFirst && have_single) {
        RingPointers single_arr[1] = { single_chunk };
        result = WriteChunksNolock(single_arr, 1, nullptr);
        total_written += single_chunk.size;
    }

    if (!result) {
        // Теоретически сюда попасть не должны (есть хотя бы один непустой кусок),
        // но на всякий случай возвращаем текущий head.
        return buf_.data() + head_;
    }

    if (preprocessor && total_written > 0) {
        RingPointers written_chunks[2];
        std::size_t written_count = 0;

        // Представляем ОДИН логический диапазон:
        // [start .. start + total_written),
        // даже если он несколько раз обошёл кольцо.
        // BuildChunksForRange обрежет до capacity(), если нужно.
        BuildChunksForRange(start,
            total_written,
            written_chunks,
            &written_count);

        if (written_count > 0) {
            preprocessor(written_chunks, written_count);
        }
    }

    return result;
}

SSIZE_T RingBuf::RecvFrom(SOCKET fd,
    std::size_t count,
    RingDataPreprocessor preprocessor) {
    std::lock_guard<std::mutex> lock(mtx_);

    const std::size_t buf_size = size_;
    const std::size_t nfree = BytesFreeNolock();

    const std::size_t max_now = std::min(buf_size - head_, count);
    if (max_now == 0) {
        return 0;
    }

    // Позиция начала приёма до вызова recv().
    const std::size_t start = head_;

    SSIZE_T n = static_cast<SSIZE_T>(
        ::recv(fd,
            reinterpret_cast<char*>(buf_.data() + head_),
            static_cast<int>(max_now),
            0));

    if (n > 0) {
        const std::size_t sn = static_cast<std::size_t>(n);
        assert(head_ + sn <= buf_size);
        head_ += sn;
        if (head_ == buf_size) {
            head_ = 0;
        }

        if (sn > nfree) {
            // Переполнение — потеряли старые данные.
            tail_ = next_index(head_);
            assert(BytesFreeNolock() == 0);
        }

        if (preprocessor) {
            RingPointers chunks[2];
            std::size_t num_chunks = 0;

            // Представляем именно те байты, которые теперь считаются "новыми".
            // Если sn > capacity(), BuildChunksForRange:
            //   - отбросит самые старые лишние байты,
            //   - оставит только последние capacity() байт из этого приёма.
            BuildChunksForRange(start, sn, chunks, &num_chunks);

            if (num_chunks > 0) {
                preprocessor(chunks, num_chunks);
            }
        }
    }

    return n;
}

uint8_t* RingBuf::Read(uint8_t* dst,
    std::size_t count,
    RingDataPreprocessor preprocessor) {
    std::unique_lock<std::mutex> lock(mtx_);

    const std::size_t used = BytesUsedNolock();
    if (count > used) {
        return nullptr;
    }

    const std::size_t buf_size = size_;
    const std::size_t start = tail_;

    // Перед выдачей данных вызываем опциональный preprocessor.
    if (preprocessor && count > 0) {
        RingPointers chunks[2];
        std::size_t num_chunks = 0;
        BuildChunksForRange(start, count, chunks, &num_chunks);
        if (num_chunks > 0) {
            preprocessor(chunks, num_chunks);
        }
    }

    auto* u8dst = static_cast<uint8_t*>(dst);
    std::size_t written = 0;

    while (written != count) {
        const std::size_t linear =
            std::min(buf_size - tail_, count - written);
        std::memcpy(u8dst + written, buf_.data() + tail_, linear);
        tail_ += linear;
        written += linear;
        if (tail_ == buf_size) {
            tail_ = 0;
        }
    }

    assert(count + BytesUsedNolock() == used);

    uint8_t* result = buf_.data() + tail_;
    lock.unlock();
    cv_free_.notify_all();  // освободили count байт
    return result;
}

SSIZE_T RingBuf::SendTo(SOCKET fd,
    std::size_t count,
    RingDataPreprocessor preprocessor) {
    std::unique_lock<std::mutex> lock(mtx_);

    const std::size_t used = BytesUsedNolock();
    if (count > used) {
        return 0;
    }

    const std::size_t buf_size = size_;
    const std::size_t max_now = std::min(buf_size - tail_, count);

    if (preprocessor && max_now > 0) {
        RingPointers chunks[1];
        chunks[0].data = const_cast<uint8_t*>(buf_.data() + tail_);
        chunks[0].size = max_now;
        preprocessor(chunks, 1);
    }

    SSIZE_T n = static_cast<SSIZE_T>(
        ::send(fd,
            reinterpret_cast<const char*>(buf_.data() + tail_),
            static_cast<int>(max_now),
            0));

    if (n > 0) {
        const std::size_t sn = static_cast<std::size_t>(n);
        assert(tail_ + sn <= buf_size);
        tail_ += sn;
        if (tail_ == buf_size) {
            tail_ = 0;
        }

        assert(sn + BytesUsedNolock() == used);

        lock.unlock();
        cv_free_.notify_all();  // освободили sn байт
    }

    return n;
}

int RingBuf::Discard(std::size_t count) {
    std::unique_lock<std::mutex> lock(mtx_);

    const std::size_t used = BytesUsedNolock();
    if (count > used) {
        return -1;
    }

    const std::size_t tail_off = tail_;
    const std::size_t new_off = (tail_off + count) % size_;
    tail_ = new_off;

    lock.unlock();
    cv_free_.notify_all();  // освободили count байт
    return 0;
}

int RingBuf::AdvanceHead(std::size_t count) {
    std::lock_guard<std::mutex> lock(mtx_);

    const std::size_t freeb = BytesFreeNolock();
    if (count > freeb) {
        return -1;
    }

    const std::size_t head_off = head_;
    const std::size_t new_off = (head_off + count) % size_;
    head_ = new_off;

    // Мы только заняли место, ничего не освободили — notify не нужен.
    return 0;
}

bool RingBuf::WaitSpace(std::size_t count) {
    if (count == 0) {
        return true;
    }

    const std::size_t need = std::min(count, Capacity());

    std::unique_lock<std::mutex> lock(mtx_);
    cv_free_.wait(lock, [this, need]() {
        // Просыпаемся либо когда есть место, либо когда нас попросили abort’нуть.
        return aborted_ || BytesFreeNolock() >= need;
        });

    // Если abort активирован — сообщаем вызывающему.
    if (aborted_) {
        return false;
    }
    return true;
}
