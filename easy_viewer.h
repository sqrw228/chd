// easy_viewer.h
#pragma once

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN

#include <cstdint>
#include <memory>

#include <d3d11.h>
#include <windows.h>

// Агрегированная статистика для ImGui GUI.
// Все значения усредняются/накапливаются на стороне viewer-а.
struct ViewerStats {
    double avg_fps = 0.0;           // средний FPS за последний интервал (2с)
    double avg_mb_s = 0.0;          // средний входящий поток (MB/s) за последний интервал
    double mb_sent = 0.0;           // всего отправлено (viewer -> agent), MB (оценка)
    double mb_got = 0.0;            // всего получено (agent -> viewer), MB
    std::uint64_t frames_total = 0; // всего отрисовано кадров
    std::uint64_t q_len = 0;        // текущая длина очереди кадров
    std::uint64_t q_max = 0;        // максимальная длина очереди за время сессии
};

// Pimpl (скрываем тяжёлые зависимости: FFmpeg, StreamViewer, треды и т.п.).
class EasyViewerImpl;

// Класс viewer-а для ImGui.
// Можно создавать несколько независимых экземпляров (например, вкладки с разными подключениями).
class EasyViewer {
public:
    EasyViewer();
    ~EasyViewer();

    EasyViewer(const EasyViewer&) = delete;
    EasyViewer& operator=(const EasyViewer&) = delete;

    EasyViewer(EasyViewer&&) noexcept;
    EasyViewer& operator=(EasyViewer&&) noexcept;

    // Инициализация viewer-а.
    // device/context/hwnd — GUI-поток (ImGui/рендер).
    //
    // Внутри viewer создаёт отдельный MEDIA D3D11 device/context на том же адаптере,
    // и передаёт кадры в GUI через shared textures + keyed mutex (без гонок GetSRV).
    //
    // ip/password могут быть nullptr или пустыми (зависит от реализации EasyViewerImpl).
    bool Init(ID3D11Device* device,
        ID3D11DeviceContext* context,
        HWND hwnd,
        const char* ip,
        std::uint16_t port,
        const char* password);

    // Остановка и очистка (идемпотентно).
    void Shutdown();

    // Получить SRV с последним кадром и его размер.
    //
    // Важно:
    // - Возвращаемый SRV принадлежит viewer-у, вызывать Release() НЕ нужно.
    // - SRV безопасен для использования из GUI-потока при параллельном декодировании
    //   (кадры приходят через shared textures + keyed mutex).
    // - Не храните SRV между кадрами; используйте только для текущего GUI-кадра.
    ID3D11ShaderResourceView* GetSRV(int* out_w, int* out_h);
    void EndGuiFrame();

    // Сообщить viewer-у, в какой прямоугольник (в координатах клиентской области окна)
    // ImGui рисует текущий кадр. Нужен для hit‑test мыши.
    void SetDrawRect(float x0, float y0, float x1, float y1);

    // UV-координаты текущего вывода (для crop/fit).
    void SetUV(float u0, float v0, float u1, float v1);

    // Проброс Win32-сообщений (мышь+клавиатура) в удалённую сессию.
    void OnWndProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam);

    // Разрешить/запретить отправку ввода в удалённую сессию.
    void SetInputEnabled(bool input_enabled);

    // Получить снимок текущей статистики для отображения в GUI.
    // Возвращает false, если viewer ещё не запущен.
    bool GetStats(ViewerStats* out_stats) const;

private:
    std::unique_ptr<EasyViewerImpl> impl_;
};
