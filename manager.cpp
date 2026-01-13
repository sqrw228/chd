#include "headers/manager.h"
#include "headers/includes.h"

#include <algorithm>
#include <cstddef>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "settings/variables.h"     // var->session + var->winapi (implementation-only)

std::unique_ptr<c_manager> mgr = std::make_unique<c_manager>();

namespace {

    constexpr std::size_t kInvalidIndex = static_cast<std::size_t>(-1);

    inline bool IsWindowHandleValid(HWND hwnd) {
        return hwnd != nullptr && ::IsWindow(hwnd);
    }

}  // namespace

// ============================================================================
// c_manager::Impl (Pimpl).
// ============================================================================
struct c_manager::Impl final {
    struct TabRecord final {
        explicit TabRecord(tab_id in_id) : id(in_id) {}

        tab_id id{};

        std::string ip;
        uint16_t port = 0;
        std::string password;

        bool connect_pending = false;

        std::shared_ptr<EasyViewer> viewer;

        std::string UiLabel() const {
            // Поведение оставлено максимально близким к текущему GUI:
            // если ip пустой или port==0 -> "Empty".
            if (ip.empty() || port == 0) {
                return "Empty";
            }
            return ip + ":" + std::to_string(port);
        }
    };

    // -------- Tabs storage --------
    std::vector<std::unique_ptr<TabRecord>> tabs;
    uint64_t next_id = 1;

    // -------- Helpers --------
    tab_id NewTabId() {
        tab_id id{};
        id.value = next_id++;
        return id;
    }

    std::size_t FindIndex(tab_id id) const {
        if (!id.valid()) {
            return kInvalidIndex;
        }
        for (std::size_t i = 0; i < tabs.size(); ++i) {
            if (tabs[i] && tabs[i]->id == id) {
                return i;
            }
        }
        return kInvalidIndex;
    }

    TabRecord* Find(tab_id id) {
        const std::size_t idx = FindIndex(id);
        if (idx == kInvalidIndex) {
            return nullptr;
        }
        return tabs[idx].get();
    }

    const TabRecord* Find(tab_id id) const {
        const std::size_t idx = FindIndex(id);
        if (idx == kInvalidIndex) {
            return nullptr;
        }
        return tabs[idx].get();
    }

    tab_id FallbackTabId() const {
        if (tabs.empty()) {
            return tab_id{};
        }
        return tabs.back()->id;
    }

    bool HasTab(tab_id id) const {
        return FindIndex(id) != kInvalidIndex;
    }

    // Синхронизация session-state (active/stored) с реальными вкладками.
    void EnsureSessionValid() {
        if (!var) {
            return;
        }

        // Ничего нет — обнуляем.
        if (tabs.empty()) {
            var->session.active = tab_id{};
            var->session.stored = tab_id{};
            return;
        }

        auto is_alive = [&](tab_id id) -> bool {
            return id.valid() && HasTab(id);
            };

        const tab_id fallback = FallbackTabId();

        // Если stored указывает в никуда — предпочитаем active (если живой), иначе fallback.
        if (!is_alive(var->session.stored)) {
            if (is_alive(var->session.active)) {
                var->session.stored = var->session.active;
            }
            else {
                var->session.stored = fallback;
            }
        }

        // Если active указывает в никуда — предпочитаем stored (если живой), иначе fallback.
        if (!is_alive(var->session.active)) {
            if (is_alive(var->session.stored)) {
                var->session.active = var->session.stored;
            }
            else {
                var->session.active = fallback;
            }
        }
    }

    // Безопасно остановить viewer (если он есть) и очистить shared_ptr.
    static void ShutdownViewer(std::shared_ptr<EasyViewer>* viewer) {
        if (!viewer) {
            return;
        }
        if (*viewer) {
            (*viewer)->Shutdown();
            viewer->reset();
        }
    }

    // -------- Core operations --------
    tab_id CreateTab() {
        const tab_id id = NewTabId();
        tabs.push_back(std::make_unique<TabRecord>(id));
        return id;
    }

    tab_id CreateTabAndSelectStored() {
        const tab_id id = CreateTab();
        if (var) {
            var->session.stored = id;
            // Если active ещё не установлен — ставим сразу, чтобы система была валидной.
            if (!var->session.active.valid()) {
                var->session.active = id;
            }
        }
        return id;
    }

    bool CloseTab(tab_id id) {
        const std::size_t idx = FindIndex(id);
        if (idx == kInvalidIndex) {
            return false;
        }

        // Shutdown viewer before removing tab.
        ShutdownViewer(&tabs[idx]->viewer);

        tabs.erase(tabs.begin() + static_cast<std::ptrdiff_t>(idx));

        // Fix session ids if they pointed to this tab (or became invalid).
        EnsureSessionValid();
        return true;
    }

    std::vector<tab_id> GetTabIds() const {
        std::vector<tab_id> out;
        out.reserve(tabs.size());
        for (const auto& t : tabs) {
            out.push_back(t->id);
        }
        return out;
    }

    std::vector<c_manager::TabUiModel> GetTabsForUi() const {
        std::vector<c_manager::TabUiModel> out;
        out.reserve(tabs.size());
        for (const auto& t : tabs) {
            c_manager::TabUiModel m;
            m.id = t->id;
            m.label = t->UiLabel();
            m.has_viewer = (t->viewer != nullptr);
            m.connect_pending = t->connect_pending;
            out.push_back(std::move(m));
        }
        return out;
    }

    bool MoveTab(tab_id moving, tab_id target, bool after) {
        if (!moving.valid() || !target.valid() || moving == target) {
            return false;
        }

        std::size_t from = kInvalidIndex;
        std::size_t to = kInvalidIndex;

        for (std::size_t i = 0; i < tabs.size(); ++i) {
            if (tabs[i]->id == moving) {
                from = i;
            }
            if (tabs[i]->id == target) {
                to = i;
            }
        }

        if (from == kInvalidIndex || to == kInvalidIndex) {
            return false;
        }

        // No-op guards (same logic as your original).
        if (!after && from + 1 == to) {
            return false;
        }
        if (after && to + 1 == from) {
            return false;
        }

        auto tmp = std::move(tabs[from]);
        tabs.erase(tabs.begin() + static_cast<std::ptrdiff_t>(from));

        if (from < to) {
            --to;  // target сдвинулся после erase
        }
        if (after) {
            ++to;  // вставка после target
        }
        if (to > tabs.size()) {
            to = tabs.size();
        }

        tabs.insert(tabs.begin() + static_cast<std::ptrdiff_t>(to), std::move(tmp));
        return true;
    }

    void SelectStoredTab(tab_id id) {
        if (!var) {
            return;
        }
        if (!HasTab(id)) {
            EnsureSessionValid();
            return;
        }
        var->session.stored = id;
    }

    void SelectActiveTab(tab_id id) {
        if (!var) {
            return;
        }
        if (!HasTab(id)) {
            EnsureSessionValid();
            return;
        }
        var->session.active = id;
    }

    bool ConfigureAndConnect(tab_id id, const std::string& ip, uint16_t port,
        const std::string& password) {
        TabRecord* t = Find(id);
        if (!t) {
            return false;
        }

        t->ip = ip;
        t->port = port;
        t->password = password;

        t->connect_pending = true;
        return true;
    }

    void Update() {
        EnsureSessionValid();

        if (!var) {
            return;
        }

        // Не можем стартовать viewer без валидного D3D/окна.
        const bool can_init =
            (var->winapi.device != nullptr) &&
            (var->winapi.ctx != nullptr) &&
            IsWindowHandleValid(var->winapi.hwnd);

        for (auto& t : tabs) {
            if (!t->connect_pending) {
                continue;
            }

            if (!can_init) {
                // Оставляем pending, чтобы попытаться позже.
                continue;
            }

            // Сбрасываем флаг — дальнейшие попытки только по новому запросу.
            t->connect_pending = false;

            // Останавливаем прошлый viewer, если был.
            ShutdownViewer(&t->viewer);

            // Создаём новый.
            auto viewer = std::make_shared<EasyViewer>();

            // IMPORTANT:
            // Если ip пустой, передаём nullptr — EasyViewerImpl возьмёт "127.0.0.1".
            const char* ip_ptr = t->ip.empty() ? nullptr : t->ip.c_str();
            const char* pass_ptr = t->password.empty() ? nullptr : t->password.c_str();

            const bool ok = viewer->Init(
                var->winapi.device,
                var->winapi.ctx,
                var->winapi.hwnd,
                ip_ptr,
                t->port,
                pass_ptr);

            if (ok) {
                t->viewer = std::move(viewer);
            }
            else {
                // Инициализация не удалась — viewer не сохраняем.
                // Можно позже добавить поле last_error / ui-status.
                t->viewer.reset();
            }
        }
    }

    void ShutdownAllViewers() {
        for (auto& t : tabs) {
            t->connect_pending = false;
            ShutdownViewer(&t->viewer);
        }
    }

    // -------- Active viewer wrappers --------
    std::shared_ptr<EasyViewer> GetActiveViewerShared() const {
        if (!var) {
            return nullptr;
        }
        const tab_id active = var->session.active;
        const TabRecord* t = Find(active);
        if (!t) {
            return nullptr;
        }
        return t->viewer;
    }

    ID3D11ShaderResourceView* GetActiveSRV(int* out_w, int* out_h) {
        if (out_w) {
            *out_w = 0;
        }
        if (out_h) {
            *out_h = 0;
        }

        std::shared_ptr<EasyViewer> v = GetActiveViewerShared();
        if (!v) {
            return nullptr;
        }
        return v->GetSRV(out_w, out_h);
    }

    void EndActiveGuiFrame() {
        std::shared_ptr<EasyViewer> v = GetActiveViewerShared();
        if (!v) {
            return;
        }
        return v->EndGuiFrame();
    }

    bool GetActiveStats(ViewerStats* out_stats) const {
        std::shared_ptr<EasyViewer> v = GetActiveViewerShared();
        if (!v) {
            return false;
        }
        return v->GetStats(out_stats);
    }

    void SetActiveDrawRect(float x0, float y0, float x1, float y1) {
        std::shared_ptr<EasyViewer> v = GetActiveViewerShared();
        if (!v) {
            return;
        }
        v->SetDrawRect(x0, y0, x1, y1);
    }

    void SetActiveUV(float u0, float v0, float u1, float v1) {
        std::shared_ptr<EasyViewer> v = GetActiveViewerShared();
        if (!v) {
            return;
        }
        v->SetUV(u0, v0, u1, v1);
    }

    void SetActiveInputEnabled(bool enabled) {
        std::shared_ptr<EasyViewer> v = GetActiveViewerShared();
        if (!v) {
            return;
        }
        v->SetInputEnabled(enabled);
    }

    void OnWndProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
        std::shared_ptr<EasyViewer> v = GetActiveViewerShared();
        if (!v) {
            return;
        }
        v->OnWndProc(hwnd, msg, wparam, lparam);
    }
};

// ============================================================================
// c_manager public wrapper (delegates to Impl).
// ============================================================================
c_manager::c_manager() : impl_(std::make_unique<Impl>()) {}

c_manager::~c_manager() = default;

tab_id c_manager::CreateTab() {
    return impl_->CreateTab();
}

tab_id c_manager::CreateTabAndSelectStored() {
    return impl_->CreateTabAndSelectStored();
}

bool c_manager::CloseTab(tab_id id) {
    const bool ok = impl_->CloseTab(id);
    return ok;
}

std::vector<tab_id> c_manager::GetTabIds() const {
    return impl_->GetTabIds();
}

std::vector<c_manager::TabUiModel> c_manager::GetTabsForUi() const {
    return impl_->GetTabsForUi();
}

bool c_manager::MoveTab(tab_id moving, tab_id target, bool after) {
    return impl_->MoveTab(moving, target, after);
}

void c_manager::SelectStoredTab(tab_id id) {
    impl_->SelectStoredTab(id);
}

void c_manager::SelectActiveTab(tab_id id) {
    impl_->SelectActiveTab(id);
}

void c_manager::EnsureSessionValid() {
    impl_->EnsureSessionValid();
}

bool c_manager::ConfigureAndConnect(tab_id id, const std::string& ip,
    uint16_t port, const std::string& password) {
    return impl_->ConfigureAndConnect(id, ip, port, password);
}

void c_manager::Update() {
    impl_->Update();
}

void c_manager::ShutdownAllViewers() {
    impl_->ShutdownAllViewers();
}

ID3D11ShaderResourceView* c_manager::GetActiveSRV(int* out_w, int* out_h) {
    return impl_->GetActiveSRV(out_w, out_h);
}

void c_manager::EndActiveGuiFrame() {
    return impl_->EndActiveGuiFrame();
}

bool c_manager::GetActiveStats(ViewerStats* out_stats) const {
    return impl_->GetActiveStats(out_stats);
}

void c_manager::SetActiveDrawRect(float x0, float y0, float x1, float y1) {
    impl_->SetActiveDrawRect(x0, y0, x1, y1);
}

void c_manager::SetActiveUV(float u0, float v0, float u1, float v1) {
    impl_->SetActiveUV(u0, v0, u1, v1);
}

void c_manager::SetActiveInputEnabled(bool enabled) {
    impl_->SetActiveInputEnabled(enabled);
}

void c_manager::OnWndProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    impl_->OnWndProc(hwnd, msg, wparam, lparam);
}
