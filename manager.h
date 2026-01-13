#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "../rdx/easy_viewer.h"        // ViewerStats + EasyViewer (implementation-only)

// ----------------------------------------------------------------------------
// Tab id (value-type).
// ----------------------------------------------------------------------------
struct tab_id final {
    uint64_t value = 0;

    constexpr bool valid() const noexcept { return value != 0; }

    friend constexpr bool operator==(tab_id a, tab_id b) noexcept {
        return a.value == b.value;
    }
    friend constexpr bool operator!=(tab_id a, tab_id b) noexcept {
        return a.value != b.value;
    }
};

// ----------------------------------------------------------------------------
// Manager: owner of tabs + connection config + EasyViewer lifetime.
// GUI must NOT parse per-tab internals nor access EasyViewer directly.
// ----------------------------------------------------------------------------
class c_manager final {
public:
    struct TabUiModel {
        tab_id id{};
        std::string label;  // "Empty" или "ip:port"
        bool has_viewer = false;
        bool connect_pending = false;
    };

    c_manager();
    ~c_manager();

    c_manager(const c_manager&) = delete;
    c_manager& operator=(const c_manager&) = delete;
    c_manager(c_manager&&) noexcept = default;
    c_manager& operator=(c_manager&&) noexcept = default;

    // ---------------- Tabs ----------------
    tab_id CreateTab();
    tab_id CreateTabAndSelectStored();  // удобно для кнопки "+"
    bool CloseTab(tab_id id);

    // Старый интерфейс "list_tabs()" оставляем (для совместимости).
    std::vector<tab_id> GetTabIds() const;
    std::vector<TabUiModel> GetTabsForUi() const;

    bool MoveTab(tab_id moving, tab_id target, bool after);

    // ---------------- Session helpers ----------------
    // Эти методы работают с var->session.* и гарантируют безопасные значения.
    void SelectStoredTab(tab_id id);
    void SelectActiveTab(tab_id id);
    void EnsureSessionValid();

    // ---------------- Connection / lifecycle ----------------
    bool ConfigureAndConnect(tab_id id, const std::string& ip, uint16_t port,
        const std::string& password);
    void Update();  // вызывать из main thread 1 раз за кадр.

    void ShutdownAllViewers();

    // ---------------- Safe wrappers for ACTIVE viewer ----------------
    // Никаких EasyViewer* наружу.
    ID3D11ShaderResourceView* GetActiveSRV(int* out_w, int* out_h);
    void EndActiveGuiFrame();

    bool GetActiveStats(ViewerStats* out_stats) const;
    void SetActiveDrawRect(float x0, float y0, float x1, float y1);
    void SetActiveUV(float u0, float v0, float u1, float v1);
    void SetActiveInputEnabled(bool enabled);
    void OnWndProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam);

    // ---------------------------------------------------------------------------
    // Backward-compatible API (поддержка старых вызовов).
    // ---------------------------------------------------------------------------
    tab_id create_tab() { return CreateTab(); }
    bool close_tab(tab_id id) { return CloseTab(id); }
    std::vector<tab_id> list_tabs() const { return GetTabIds(); }
    std::vector<TabUiModel> list_tabs_ui() const { return GetTabsForUi(); }
    bool move_tab(tab_id moving, tab_id target, bool after) {
        return MoveTab(moving, target, after);
    }
    bool configure_and_connect(tab_id id, const std::string& ip, uint16_t port,
        const std::string& pass) {
        return ConfigureAndConnect(id, ip, port, pass);
    }
    void update() { Update(); }
    void shutdown_all() { ShutdownAllViewers(); }

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

extern std::unique_ptr<c_manager> mgr;
