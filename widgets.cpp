#include "../headers/includes.h"

void notify_item_ex(int idx, std::string text, std::string status, std::string time) {
    
    struct notify_item_state {
        bool init_val;
        float alpha;
        c_vec2 pos;
    };

    c_window* window = gui->get_window();
    if (window->SkipItems) {
        return;
    }

    c_vec2 text_size = gui->text_size(font->get(inter, 16), text.data());
    c_vec2 status_size = gui->text_size(font->get(inter, 16), status.data());
    c_vec2 time_size = gui->text_size(font->get(inter, 12), time.data());

    float calc_width = text_size.x + time_size.x + SCALE(elements->notify_item.padding.x) * 3;

    c_id id = window->GetID(std::string(text + "##" + std::to_string(idx)).data());
    notify_item_state* state = gui->anim_container<notify_item_state>(id);

    if (!state->init_val) {
        state->pos = window->DC.CursorPos - window->Pos + window->Scroll;
        state->init_val = true;
    }

    gui->easing(state->pos.x, window->DC.CursorPos.x - window->Pos.x + window->Scroll.x, 24.f, dynamic_easing);
    gui->easing(state->pos.y, window->DC.CursorPos.y - window->Pos.y + window->Scroll.y, 24.f, dynamic_easing);
    gui->easing(state->alpha, 1.f, 7.f, static_easing);

    c_vec2 pos = state->pos + window->Pos - window->Scroll;
    c_vec2 size = { calc_width, text_size.y + SCALE(elements->notify_item.padding.y) * 2 };
    c_rect header_rect = { pos, pos + size };
    c_rect bottom_rect = { header_rect.GetBL(), header_rect.GetBL() + SCALE(elements->notify_item.status_padding) * 2 + status_size };
    c_rect rect = { header_rect.Min, bottom_rect.Max };

    gui->item_size(rect);
    if (!gui->item_add(rect, id)) {
        return;
    }

    gui->push_var(style_var_alpha, state->alpha);

    draw->rect_filled(window->DrawList, header_rect.Min, header_rect.Max, draw->get_clr(clr->layout), SCALE(elements->notify_item.rounding), draw_flags_round_corners_top_left | draw_flags_round_corners_top_right | draw_flags_round_corners_bottom_right);
    draw->rect_filled(window->DrawList, bottom_rect.Min, bottom_rect.Max, draw->get_clr(clr->accent), SCALE(elements->notify_item.rounding), draw_flags_round_corners_bottom);

    draw->text_clipped(window->DrawList, font->get(inter, 16), header_rect.Min + SCALE(elements->notify_item.padding.x, 0), header_rect.Max, draw->get_clr(clr->text), text.data(), 0, 0, {0, 0.5});
    draw->text_clipped(window->DrawList, font->get(inter, 12), header_rect.Min, header_rect.Max - SCALE(elements->notify_item.padding), draw->get_clr(clr->text_inactive), time.data(), 0, 0, {1, 1});

    draw->text_clipped(window->DrawList, font->get(inter, 16), bottom_rect.Min, bottom_rect.Max, draw->get_clr(clr->white), status.data(), 0, 0, {0.5, 0.5});

    gui->pop_var();
}

void c_widgets::notify_item(int id, std::string text, std::string status, std::string time) {
    return notify_item_ex(id, text, status, time);
}

void text_ex(std::string text) {
    c_vec2 text_size = gui->text_size(font->get(inter, 18), text.data());
    gui->dummy({ text_size.x + SCALE(elements->header.padding.x * 2), SCALE(elements->header.height) });
    c_rect rect = { GetItemRectMin(), GetItemRectMax() };
    draw->text_clipped(gui->window_drawlist(), font->get(inter, 18), rect.Min - SCALE(0, 3), rect.Max + SCALE(0, 3), draw->get_clr(clr->text), text.data(), 0, 0, {0.5, 0.5});
}

void c_widgets::text(std::string text) {
    return text_ex(text);
}

void statistic_item_ex(std::string name, std::string result) {

    struct statistic_item_state {
        float bg_alpha;
    };

    c_window* window = gui->get_window();
    if (window->SkipItems) {
        return;
    }

    c_id id = window->GetID(name.data());
    statistic_item_state* state = gui->anim_container<statistic_item_state>(id);

    c_vec2 pos = window->DC.CursorPos;
    c_vec2 size = { elements->statistic_item.width, SCALE(elements->statistic_item.height) };
    c_rect rect = { pos, pos + size };
    c_rect inner = { rect.Min + SCALE(elements->statistic_item.padding), rect.Max - SCALE(elements->statistic_item.padding) };

    gui->item_size(rect);
    if (!gui->item_add(rect, id)) {
        return;
    }

    gui->easing(state->bg_alpha, gui->is_item_hovered(0) ? 0.2f : 0.f, 24.f, dynamic_easing);

    draw->rect_filled(window->DrawList, rect.Min, rect.Max, draw->get_clr(clr->accent, state->bg_alpha), SCALE(elements->statistic_item.rounding));
    draw->rect(window->DrawList, rect.Min, rect.Max, draw->get_clr(clr->accent), SCALE(elements->statistic_item.rounding), 0, SCALE(elements->statistic_item.border_size));

    draw->text_clipped(window->DrawList, font->get(inter, 16), inner.Min, inner.Max, draw->get_clr(clr->text_inactive), name.data(), 0, 0, {0, 0});
    draw->text_clipped(window->DrawList, font->get(inter, 22), inner.Min, inner.Max, draw->get_clr(clr->text), result.data(), 0, 0, {0, 1});

}

void c_widgets::statistic_item(std::string name, std::string result) {
    return statistic_item_ex(name, result);
}

bool text_scroll_slider_ex(std::string name, int* callback, int vmin, int vmax) {

    struct text_scroll_slider_ex_state {
        c_vec4 text;
        float alpha;
        float pos;
    };

    c_window* window = gui->get_window();
    if (window->SkipItems) {
        return false;
    }

    c_id id = window->GetID(name.data());
    text_scroll_slider_ex_state* state = gui->anim_container<text_scroll_slider_ex_state>(id);

    c_vec2 pos = window->DC.CursorPos;
    c_vec2 size = gui->text_size(font->get(inter, 18), name.data()) + SCALE(elements->header.padding.x * 2, 0);
    c_rect rect = { pos, pos + c_vec2{ gui->content_avail().x, SCALE(elements->header.height) } };

    gui->item_size(rect);
    if (!gui->item_add(rect, id)) {
        return false;
    }

    bool held, hovered, pressed = gui->button_behavior(rect, id, &hovered, &held);

    float normalized = ImSaturate((gui->mouse_pos().x - rect.Min.x) / rect.GetWidth());

    if (held) {
        *callback = vmin + (vmax - vmin) * normalized;
        *callback = ImClamp(*callback, vmin, vmax);
    }

    gui->easing(state->pos, 1.f - ImSaturate(static_cast<float>(vmax - *callback) / static_cast<float>(vmax - vmin)), 24.f, dynamic_easing);
    gui->easing(state->text, hovered ? clr->text.Value : clr->text_inactive.Value, 24.f, dynamic_easing);
    gui->easing(state->alpha, hovered ? 1.f : 0.f, 24.f, dynamic_easing);

    c_rect line_orig = c_rect{ c_vec2{ rect.GetBL() + SCALE(10, 0) }, c_vec2{ rect.GetBR() - SCALE(10, 0) } };

    draw->line(window->DrawList, line_orig.Min, line_orig.Max, draw->get_clr(clr->border));

    draw->push_clip_rect(window->DrawList, rect.Min, rect.Min + c_vec2{ rect.GetWidth() * state->pos, rect.GetHeight() }, true);
    draw->rect_filled(window->DrawList, rect.Min, rect.Max, draw->get_clr(clr->accent_dark, state->alpha), SCALE(elements->popup.rounding));
    draw->pop_clip_rect(window->DrawList);

    draw->rect(window->DrawList, rect.Min, rect.Max, draw->get_clr(clr->accent, state->alpha), SCALE(elements->popup.rounding));
    
    char value_buf[64];
    gui->get_fmt(value_buf, callback, "%d");
    draw->text_clipped(window->DrawList, font->get(inter, 18), rect.Min - SCALE(-elements->header.padding.x, 3), rect.Max + SCALE(0, 3), draw->get_clr(state->text), std::string(std::string(value_buf) + "%").data(), 0, 0, {0, 0.5});    

    return pressed;
}

bool c_widgets::text_scroll_slider(std::string name, int* callback, int vmin, int vmax) {
    return text_scroll_slider_ex(name, callback, vmin, vmax);
}