#include "headers/includes.h"
#include <chrono>
#include <cstdio>

#include "rdx/easy_viewer.h"

static bool g_remote_has_kb_focus = false;

c_vec2 get_popup_pos_fast_2()
{
    return c_rect{ GetItemRectMin(), GetItemRectMax() }.GetTR() + SCALE(10, 0);
}

struct fast_notify_t {
    std::string text, status, time;
};

void c_gui::render()
{
    bool connected = false;

    static auto fps_t0 = std::chrono::steady_clock::now();
    static uint64_t fps_frames = 0;

    ++fps_frames;
    const auto fps_now = std::chrono::steady_clock::now();
    const double fps_dt = std::chrono::duration<double>(fps_now - fps_t0).count();

    if (fps_dt >= 1.0) {
        const double fps = (double)fps_frames / fps_dt;
        std::printf("[render] FPS: %.1f\n", fps);
        fps_frames = 0;
        fps_t0 = fps_now;
    }

    static std::vector<fast_notify_t> fast_notify;

    if (mgr)
        mgr->EnsureSessionValid();

    gui->set_style();

    gui->easing(var->gui.logging_alpha, var->gui.logging_stored != var->gui.logging ? 0.f : 1.f, 7.f, static_easing);
    if (var->gui.logging_alpha == 0)
        var->gui.logging = var->gui.logging_stored;

    gui->easing(var->session.alpha, var->session.active != var->session.stored ? 0.f : 1.f, 7.f, static_easing);
    if (var->session.alpha == 0)
        var->session.active = var->session.stored;

    gui->easing(elements->window.size.y, var->gui.statistic ? 143 : elements->header.height, 24.f, dynamic_easing);
    gui->easing(elements->logger_window.size.y, var->gui.statistic ? elements->window.size.y + 15 + elements->window.remote_size.y : elements->window.remote_size.y + 15 + elements->header.height, 24.f, dynamic_easing);


    widgets->update_lightnings({ 0, SCALE(elements->window.size.y)}, { SCALE(elements->window.size) + SCALE(0, 15) }, lightning_axis_t::vertical);

    if (var->gui.logging)
    {
        widgets->update_lightnings({ SCALE(elements->window.size.x, 0) }, { SCALE(elements->window.size.x + 15), SCALE(elements->total_size.y) }, lightning_axis_t::horizontal);
    }

    gui->set_next_window_pos({ 0, 0 });
    gui->set_next_window_size(SCALE(elements->window.size));
    gui->begin(elements->window.name, nullptr,
        window_flags_no_scrollbar | window_flags_no_scroll_with_mouse |
        window_flags_no_bring_to_front_on_focus | window_flags_no_focus_on_appearing |
        window_flags_no_background | window_flags_no_decoration);
    {
        gui->draw_decorations(clr->layout);

        gui->begin_content("Header",
            { gui->content_avail().x, SCALE(elements->header.height) },
            SCALE(0, 0), SCALE(0, 0),
            window_flags_no_scroll_with_mouse | window_flags_no_scrollbar);
        {
            draw->rect_filled(gui->window_drawlist(),
                gui->get_window()->Rect().Min,
                gui->get_window()->Rect().Max,
                draw->get_clr(clr->child),
                SCALE(elements->window.rounding),
                var->gui.statistic ? draw_flags_round_corners_top : 0);

            widgets->text(elements->window.name);

            gui->sameline();

            if (widgets->nav_button("Session", "D"))
            {
                static char ip[64];
                static char port_str[6];
                static char pass[256];
                static int port = 0;

                widgets->text_field("IP", ip, sizeof(ip));

                if (widgets->text_field("Port", port_str, sizeof(port_str))) {
                    if (port_str[0] != '\0') {
                        const int port_parsed = atoi(port_str);
                        if (port_parsed >= 0 && port_parsed <= 65535) {
                            port = port_parsed;
                        }
                    }
                }

                widgets->text_field("Pass", pass, sizeof(pass));

                // Connect на текущую stored-вкладку.
                tab_id sel = var->session.stored;
                if (sel.valid())
                {
                    if (widgets->button("Connect"))
                    {
                        if (mgr)
                            mgr->ConfigureAndConnect(sel, ip, static_cast<uint16_t>(port), pass);
                    }
                }

                widgets->end_popup();
            }

            gui->sameline();

            if (widgets->nav_button("View", "A"))
            {
                widgets->button("Connection");
                widgets->button("Close");
                widgets->end_popup();
            }

            gui->sameline();

            if (widgets->nav_button("Logging", "C"))
            {
                if (widgets->button("Show"))
                    var->gui.logging_stored = true;
                if (widgets->button("Hide"))
                    var->gui.logging_stored = false;

                widgets->end_popup();
            }

            gui->sameline();

            if (widgets->nav_button("Scale", "B"))
            {
                widgets->text_scroll_slider("Dpi", &var->gui.stored_dpi, 50, 200);
                if (widgets->button("Apply")) {
                    var->gui.dpi_changed = true;
                }

                widgets->end_popup();
            }

            gui->sameline();

            if (widgets->nav_button("Stats", "F"))
            {
                if (widgets->button("Show"))
                    var->gui.statistic = true;
                if (widgets->button("Hide"))
                    var->gui.statistic = false;

                widgets->end_popup();
            }

            gui->sameline();

            if (widgets->nav_button("Zoom", "G"))
            {
                if (var->zoom.enabled)
                {
                    if (widgets->button("Disable"))
                    {
                        var->zoom.fix = false;
                        var->zoom.enabled = false;
                    }
                    if (!var->zoom.fix)
                    {
                        if (widgets->button("Apply"))
                        {
                            var->zoom.fix = true;
                        }
                    }
                }
                else
                {
                    var->zoom.fix = false;
                    if (widgets->button("Enable"))
                    {
                        var->zoom.enabled = true;
                    }
                }
                widgets->end_popup();
            }

            gui->sameline();

            bool browsers_popup_always_on =
                widgets->is_popup_open("Chrome##popup") ||
                widgets->is_popup_open("Edge##popup") ||
                widgets->is_popup_open("Firefox##popup") ||
                widgets->is_popup_open("Brave##popup");

            if (widgets->nav_button("Browsers", "F", browsers_popup_always_on))
            {
                if (widgets->button("Chrome"))
                    widgets->open_popup("Chrome##popup");

                if (widgets->popup("Chrome##popup", get_popup_pos_fast_2()))
                {
                    widgets->button("Synchronize");
                    widgets->button("Start cloned");
                    widgets->button("Start default");
                    widgets->button("Start empty");
                    widgets->end_popup();
                }

                if (widgets->button("Edge"))
                    widgets->open_popup("Edge##popup");

                if (widgets->popup("Edge##popup", get_popup_pos_fast_2()))
                {
                    widgets->button("Synchronize");
                    widgets->button("Start cloned");
                    widgets->button("Start default");
                    widgets->button("Start empty");
                    widgets->end_popup();
                }

                if (widgets->button("Firefox"))
                    widgets->open_popup("Firefox##popup");

                if (widgets->popup("Firefox##popup", get_popup_pos_fast_2()))
                {
                    widgets->button("Synchronize");
                    widgets->button("Start cloned");
                    widgets->button("Start default");
                    widgets->button("Start empty");
                    widgets->end_popup();
                }

                if (widgets->button("Brave"))
                    widgets->open_popup("Brave##popup");

                if (widgets->popup("Brave##popup", get_popup_pos_fast_2()))
                {
                    widgets->button("Synchronize");
                    widgets->button("Start cloned");
                    widgets->button("Start default");
                    widgets->button("Start empty");
                    widgets->end_popup();
                }

                widgets->end_popup();
            }

            gui->sameline();

            static c_vec4 hide_clr;
            static c_vec4 close_clr;

            gui->dummy({ gui->content_avail().x, SCALE(elements->header.height) });
            c_rect close_rect = { GetItemRectMax() - SCALE(elements->header.height, elements->header.height),
                                  GetItemRectMax() };
            c_rect hide_rect = { close_rect.GetTL() - SCALE(elements->header.height, 0),
                                 close_rect.GetBL() };

            gui->easing(hide_clr, hide_rect.Contains(gui->mouse_pos()) ? clr->text.Value : clr->text_inactive.Value, 24.f, dynamic_easing);
            gui->easing(close_clr, close_rect.Contains(gui->mouse_pos()) ? clr->text.Value : clr->text_inactive.Value, 24.f, dynamic_easing);

            draw->text_clipped(gui->window_drawlist(), font->get(icon_font, 14),
                close_rect.Min, close_rect.Max,
                draw->get_clr(close_clr), "E", 0, 0, { 0.5f, 0.5f });
            draw->text_clipped(gui->window_drawlist(), font->get(inter, 14),
                hide_rect.Min, hide_rect.Max,
                draw->get_clr(hide_clr), "/", 0, 0, { 0.5f, 0.5f });

            if (hide_rect.Contains(gui->mouse_pos()) &&
                gui->is_window_hovered(0) && gui->mouse_clicked(0))
            {
                ShowWindow(var->winapi.hwnd, SW_MINIMIZE);
            }
            else if (close_rect.Contains(gui->mouse_pos()) &&
                gui->is_window_hovered(0) && gui->mouse_clicked(0))
            {
                if (mgr)
                    mgr->ShutdownAllViewers();
                exit(-1);
            }
            else
            {
                widgets->move_window(var->winapi.hwnd, var->winapi.rc);
            }
        }
        gui->end_content();

        // ---------- Stats content ----------
        gui->begin_content("Content", gui->content_avail(),
            SCALE(elements->content.padding), SCALE(elements->content.padding),
            window_flags_no_scroll_with_mouse | window_flags_no_scrollbar | window_flags_no_move);
        {
            elements->statistic_item.width =
                (gui->content_avail().x - SCALE(elements->content.padding.x * 3)) / 4;

            ViewerStats stats{};
            const bool have_stats = (mgr != nullptr) ? mgr->GetActiveStats(&stats) : false;

            auto fmt_f = [](double v, const char* fmt) -> std::string {
                char buf[64];
                std::snprintf(buf, sizeof(buf), fmt, v);
                return std::string(buf);
                };

            static float avg_fps;
            static float avg_mb_s;
            static float mb_sent;
            static float mb_got;

            gui->easing(avg_fps, (float)stats.avg_fps, 12.f, dynamic_easing);
            gui->easing(avg_mb_s, (float)stats.avg_mb_s, 12.f, dynamic_easing);
            gui->easing(mb_sent, (float)stats.mb_sent, 12.f, dynamic_easing);
            gui->easing(mb_got, (float)stats.mb_got, 12.f, dynamic_easing);

            connected = mb_got > 0.0f;

            std::string fps_str = have_stats ? fmt_f(avg_fps, "%.1f") : "–";
            std::string mbs_str = have_stats ? fmt_f(avg_mb_s, "%.2f") + " MB/s" : "–";
            std::string sent_str = have_stats ? fmt_f(mb_sent, "%.1f") + " MB" : "–";
            std::string got_str = have_stats ? fmt_f(mb_got, "%.1f") + " MB" : "–";

            std::vector<statistic_item_t> statistic_item_storage = {
                { "Average FPS",  fps_str },
                { "Average MB/s", mbs_str },
                { "Sent",         sent_str },
                { "Got",          got_str }
            };

            gui->push_var(style_var_alpha, var->session.alpha);
            {
                for (int i = 0; i < (int)statistic_item_storage.size(); ++i) {
                    statistic_item_t current = statistic_item_storage[i];
                    widgets->statistic_item(current.name, current.result);
                    if (i + 1 != statistic_item_storage.size())
                        gui->sameline();
                }
            }
            gui->pop_var();
        }
        gui->end_content();

        elements->window.rect = gui->get_window()->Rect();
    }
    gui->end();

    // ---------- Окно Remote ----------
    gui->set_next_window_pos(elements->window.rect.GetBL() + SCALE(0, 15));
    gui->set_next_window_size(SCALE(elements->window.remote_size));

    const auto remote_flags =
        window_flags_no_scrollbar |
        window_flags_no_scroll_with_mouse |
        window_flags_no_bring_to_front_on_focus |
        window_flags_no_focus_on_appearing |
        window_flags_no_background |
        window_flags_no_decoration;

    gui->begin("Remote", nullptr, remote_flags);
    {
        gui->draw_decorations(clr->child);

        gui->begin_content("Content", gui->content_avail(),
            SCALE(0, 0), SCALE(0, 0),
            window_flags_no_scroll_with_mouse | window_flags_no_scrollbar | window_flags_no_move);
        {
            gui->dummy(SCALE(32, 32));
            {
                c_window* window = gui->get_window();
                c_rect rect = { GetItemRectMin(), GetItemRectMax() };
                static c_vec4 plus_clr;
                static float bg_alpha;

                gui->easing(plus_clr,
                    rect.Contains(gui->mouse_pos()) && gui->is_window_hovered(0) ? clr->text.Value : clr->text_inactive.Value,
                    24.f, dynamic_easing);
                gui->easing(bg_alpha,
                    rect.Contains(gui->mouse_pos()) && gui->is_window_hovered(0) ? 1.f : 0.f,
                    7.f, static_easing);

                draw->rect_filled(window->DrawList, rect.Min, rect.Max,
                    draw->get_clr(clr->popup, bg_alpha),
                    SCALE(elements->window.rounding), draw_flags_round_corners_top_left);

                draw->rotate_start(window->DrawList);
                draw->text_clipped(window->DrawList, font->get(icon_font, 11),
                    rect.Min, rect.Max, draw->get_clr(plus_clr), "E", 0, 0, { 0.5, 0.5 });
                draw->rotate_end(window->DrawList, 45.f, rect.GetCenter());
            }

            if (gui->is_item_clicked(0) && gui->is_window_hovered(0))
            {
                if (mgr)
                    mgr->CreateTabAndSelectStored();
                g_remote_has_kb_focus = false;
            }

            const auto tabs = (mgr != nullptr) ? mgr->GetTabsForUi() : std::vector<c_manager::TabUiModel>{};

            float tabs_width = SCALE(200);
            if (!tabs.empty())
            {
                gui->sameline();
                tabs_width = gui->content_avail().x / (float)tabs.size();
            }
            tabs_width = ImClamp(tabs_width, SCALE(50), SCALE(200));

            std::vector<tab_slot_t> slots;
            slots.reserve(tabs.size());

            tab_id dragging{};
            static tab_id s_last_target{};
            static bool   s_last_after = false;

            for (size_t i = 0; i < tabs.size(); ++i)
            {
                const tab_id id = tabs[i].id;
                const std::string& label = tabs[i].label;

                session_button_t b = widgets->session_button(
                    label, id, (var->session.stored == id), tabs_width
                );

                c_rect slot_rect{ GetItemRectMin(), GetItemRectMax() };
                slots.push_back({ id, slot_rect });

                if (b.pressed && !b.drag)
                {
                    if (mgr)
                        mgr->SelectStoredTab(id);
                    g_remote_has_kb_focus = false;
                }

                if (b.close)
                {
                    if (mgr)
                        mgr->CloseTab(id);
                    g_remote_has_kb_focus = false;
                    break;
                }

                if (b.drag)
                    dragging = id;

                if (i + 1 != tabs.size())
                    gui->sameline();
            }

            // Внутри session_button_order может происходить move_tab.
            widgets->session_button_order(slots, dragging, &s_last_target, &s_last_after);

            bool plus_pressed = false;
            bool minus_pressed = false;

            gui->dummy(gui->content_avail());
            c_rect canvas_rect = { GetItemRectMin(), GetItemRectMax() };
            c_rect plus_rect = { canvas_rect.Min + SCALE(10, 10), canvas_rect.Min + SCALE(40, 30) };
            c_rect minus_rect = { plus_rect.GetTR() + SCALE(10, 0), plus_rect.GetTR() + SCALE(40, 20)};

            if (plus_rect.Contains(gui->mouse_pos()) && gui->is_window_hovered(0) && gui->mouse_clicked(0))
            {
                plus_pressed = true;
            }

            if (minus_rect.Contains(gui->mouse_pos()) && gui->is_window_hovered(0) && gui->mouse_clicked(0))
            {
                minus_pressed = true;
            }

            draw->rect_filled(gui->window_drawlist(), canvas_rect.Min, canvas_rect.Max,
                draw->get_clr(clr->layout),
                SCALE(elements->screen.rounding), draw_flags_round_corners_bottom);

            gui->push_var(style_var_alpha, var->session.alpha);
            {
                int video_w = 0, video_h = 0;
                ID3D11ShaderResourceView* srv =
                    (mgr != nullptr) ? mgr->GetActiveSRV(&video_w, &video_h) : nullptr;

                if (connected && !srv) {
                    printf("got EMPTY SRV!\n");
                    exit(1);
                }

                if (srv && video_w > 0 && video_h > 0)
                {
                    static ImVec2 uv_min, uv_max;
                    bool is_panning;

                    if (var->zoom.enabled && !var->zoom.fix)
                    {
                        widgets->init_zoom_system("Screen##1", canvas_rect.Min, canvas_rect.Max, &uv_min, &uv_max, &is_panning, plus_pressed, minus_pressed);
                    }
                    else if (var->zoom.enabled && var->zoom.fix)
                    {
                        is_panning = false;
                    }
                    else
                    {
                        uv_min = { 0, 0 };
                        uv_max = { 1, 1 };
                        is_panning = false;
                    }

                    draw->image_rounded(
                        gui->window_drawlist(),
                        srv,
                        canvas_rect.Min, canvas_rect.Max,
                        uv_min, uv_max,
                        draw->get_clr(clr->white),
                        SCALE(elements->screen.rounding));

                    if (var->zoom.enabled && !var->zoom.fix)
                    {
                        {
                            static c_vec4 clr_bg;
                            float alpha;
                            gui->easing(alpha, plus_rect.Contains(gui->mouse_pos()) ? 1.f : 0.f, 7.f, static_easing);
                            gui->easing(clr_bg, plus_rect.Contains(gui->mouse_pos()) ? clr->text.Value : clr->text_inactive.Value, 24.f, dynamic_easing);
                            draw->rect_filled(gui->window_drawlist(), plus_rect.Min, plus_rect.Max, draw->get_clr(clr->white, 0.1f + 0.2f * alpha), SCALE(4));
                            draw->text_clipped(gui->window_drawlist(), font->get(inter, 16), plus_rect.Min, plus_rect.Max,
                                draw->get_clr(clr_bg), "+", 0, 0, {0.5, 0.5});
                        }
                        {
                            static c_vec4 clr_bg;
                            float alpha;
                            gui->easing(alpha, minus_rect.Contains(gui->mouse_pos()) ? 1.f : 0.f, 7.f, static_easing);
                            gui->easing(clr_bg, minus_rect.Contains(gui->mouse_pos()) ? clr->text.Value : clr->text_inactive.Value, 24.f, dynamic_easing);
                            draw->rect_filled(gui->window_drawlist(), minus_rect.Min, minus_rect.Max, draw->get_clr(clr->white, 0.1f + 0.2f * alpha), SCALE(4));
                            draw->text_clipped(gui->window_drawlist(), font->get(inter, 16), minus_rect.Min, minus_rect.Max,
                                draw->get_clr(clr_bg), "-", 0, 0, { 0.5, 0.5 });
                        }
                    }

                    if (g_remote_has_kb_focus)
                    {
                        
                        draw->rect(gui->window_drawlist(),
                            canvas_rect.Min - c_vec2{ 0, 1 },
                            canvas_rect.Max,
                            draw->get_clr(clr->accent),
                            SCALE(elements->screen.rounding));
                        

                        //std::string text = "FOCUS";
                        //c_vec2 text_size = gui->text_size(font->get(inter, 10), text.data());
                        //c_vec2 total_size = text_size + SCALE(20, 16);
                        //c_vec2 pos = canvas_rect.Min + SCALE(10, 10);
                        //c_rect frect = { pos, pos + total_size };

                        //draw->rect_filled(gui->window_drawlist(),
                        //    frect.Min, frect.Max, draw->get_clr(clr->accent, 0.2f), SCALE(2));

                        //draw->text_clipped(gui->window_drawlist(), font->get(inter, 10),
                        //    frect.Min, frect.Max, draw->get_clr(clr->accent), text.data(), 0, 0, { 0.5, 0.5 });
                    }

                    if (!var->zoom.enabled || var->zoom.fix)
                    {
                        if (mgr)
                        {
                            mgr->SetActiveUV(uv_min.x, uv_min.y, uv_max.x, uv_max.y);
                            mgr->SetActiveDrawRect(canvas_rect.Min.x, canvas_rect.Min.y,
                                canvas_rect.Max.x, canvas_rect.Max.y);
                        }

                        bool mouse_over_content = canvas_rect.Contains(gui->mouse_pos());

                        if (!is_panning && gui->mouse_clicked(mouse_button_left, false)) {
                            bool covered_by_other = false;
                            ImGuiContext& g = *GImGui;
                            ImGuiWindow* hovered_window = g.HoveredWindow;
                            ImGuiWindow* this_window = g.CurrentWindow;
                            ImGuiWindow* remote_root = this_window ? this_window->RootWindow : nullptr;

                            if (hovered_window && remote_root) {
                                ImGuiWindow* hovered_root = hovered_window->RootWindow;
                                if (hovered_root != remote_root)
                                    covered_by_other = true;
                            }

                            if (mouse_over_content && !covered_by_other) {
                                g_remote_has_kb_focus = true;
                            }
                            else {
                                g_remote_has_kb_focus = false;
                            }
                        }

                        const bool allow_input = g_remote_has_kb_focus && !is_panning;
                        if (mgr)
                            mgr->SetActiveInputEnabled(allow_input);
                    }
                }
                else
                {
                    draw->text_clipped(gui->window_drawlist(),
                        font->get(inter, 18),
                        canvas_rect.Min, canvas_rect.Max,
                        draw->get_clr(clr->text),
                        "Waiting for connection", 0, 0, { 0.5f, 0.47f });

                    draw->text_clipped(gui->window_drawlist(),
                        font->get(inter, 16),
                        canvas_rect.Min, canvas_rect.Max,
                        draw->get_clr(clr->text_inactive),
                        "or maybe it's dropped", 0, 0, { 0.5f, 0.53f });

                    if (mgr)
                    {
                        mgr->SetActiveDrawRect(0, 0, 0, 0);
                        mgr->SetActiveInputEnabled(false);
                    }

                    g_remote_has_kb_focus = false;
                }
            }
            gui->pop_var();
        }
        gui->end_content();
    }
    gui->end();

    // ---------- Logger ----------
    if (var->gui.logging) {
        gui->push_var(style_var_alpha, var->gui.logging_alpha);

        gui->set_next_window_pos(elements->window.rect.GetTR() + SCALE(elements->header.padding.x, 0));
        gui->set_next_window_size(SCALE(elements->logger_window.size));
        gui->begin(elements->logger_window.name, nullptr,
            window_flags_no_scrollbar | window_flags_no_scroll_with_mouse |
            window_flags_no_bring_to_front_on_focus | window_flags_no_focus_on_appearing |
            window_flags_no_background | window_flags_no_decoration);
        {
            gui->set_style();
            gui->draw_decorations(clr->layout);

            gui->begin_content("Header",
                { gui->content_avail().x, SCALE(elements->header.height) },
                SCALE(0, 0), SCALE(0, 0),
                window_flags_no_scroll_with_mouse | window_flags_no_scrollbar);
            {
                draw->rect_filled(gui->window_drawlist(),
                    gui->get_window()->Rect().Min,
                    gui->get_window()->Rect().Max,
                    draw->get_clr(clr->child),
                    SCALE(elements->window.rounding),
                    draw_flags_round_corners_top);
                widgets->text(elements->logger_window.name);
            }
            gui->end_content();

            gui->begin_content("Content", gui->content_avail(),
                SCALE(elements->content.padding),
                SCALE(elements->content.padding));
            {
                for (int i = (int)fast_notify.size() - 1; i > -1; --i) {
                    fast_notify_t current = fast_notify[i];
                    widgets->notify_item(i, current.text, current.status, current.time);
                }
            }
            gui->end_content();
        }
        gui->end();

        gui->pop_var();
    }
}
