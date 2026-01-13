#include "../headers/includes.h"

struct button_state_t
{
	float alpha;
	float size;
	c_vec4 line;
	c_vec4 text;
};

bool c_widgets::button(std::string name)
{
	c_window* window = gui->get_window();
	if (window->SkipItems)
	{
		return false;
	}

	c_id id = window->GetID(name.data());
	button_state_t* state = gui->anim_container<button_state_t>(id);

	c_vec2 pos = window->DC.CursorPos;
	c_vec2 size = { gui->content_avail().x, SCALE(40) };
	c_rect rect = { pos, pos + size };

	gui->item_add(rect, id);
	gui->item_size(rect);

	bool held, hovered, pressed = gui->button_behavior(rect, id, &hovered, &held);

	gui->easing(state->alpha, hovered ? 1.f : 0.f, 7.f, static_easing);
	gui->easing(state->size, hovered ? 1.f : 0.f, 24.f, dynamic_easing);
	gui->easing(state->line, hovered ? clr->accent.Value : clr->border.Value, 24.f, dynamic_easing);
	gui->easing(state->text, hovered ? clr->text.Value : clr->text_inactive.Value, 24.f, dynamic_easing);

	c_rect line_orig = c_rect{ c_vec2{ rect.GetBL() + SCALE(10, 0) }, c_vec2{ rect.GetBR() - SCALE(10, 0) } };

	draw->rect_filled(window->DrawList, rect.Min, rect.Max, draw->get_clr(clr->accent, 0.3f * state->alpha), SCALE(elements->popup.rounding));
	draw->line(window->DrawList, line_orig.Min, line_orig.Max, draw->get_clr(clr->border));
	draw->rect(window->DrawList, rect.Min, rect.Max, draw->get_clr(clr->accent, state->alpha), SCALE(elements->popup.rounding));
	draw->text_clipped(window->DrawList, font->get(inter, 16), rect.Min + SCALE(15, 0), rect.Max, draw->get_clr(state->text), name.data(), 0, 0, { 0, 0.5 });

	return pressed;
}

session_button_t c_widgets::session_button(std::string title, tab_id tid, bool active, float width)
{
	struct session_button_state_t 
	{
		float alpha;
		c_vec2 pos;
		bool init_val;
		bool held;
		bool drag;
		float hov;
		float drag_timer;
		float width;
		c_vec4 close;
		float close_alpha;
	};

	session_button_t b;

	c_window* window = gui->get_window();
	if (window->SkipItems)
	{
		return b;
	}

	c_id id = window->GetID((void*)(uintptr_t)tid.value);
	session_button_state_t* state = gui->anim_container<session_button_state_t>(id);

	if (!state->init_val)
	{
		state->pos = window->DC.CursorPos - window->Pos;
		state->width = width;
		state->init_val = true;
	}

	gui->easing(state->pos.x, state->drag ? gui->mouse_pos().x - window->Pos.x - state->width / 2 : window->DC.CursorPos.x - window->Pos.x, 24.f, dynamic_easing);
	state->pos.x = ImClamp(state->pos.x, SCALE(32), window->Size.x - width);
	gui->easing(state->pos.y, window->DC.CursorPos.y - window->Pos.y, 24.f, dynamic_easing);
	gui->easing(state->width, width, 24.f, dynamic_easing);

	c_vec2 pos = window->DC.CursorPos;
	c_vec2 size = { state->width, SCALE(32) };
	c_rect no_anim_rect = { pos, pos + size };
	c_rect rect = { state->pos + window->Pos, state->pos + window->Pos + size };
	c_rect close_rect = { rect.GetTR() - SCALE(35, 0), rect.Max };
	c_rect button = { rect.Min, close_rect.GetBL() };

	gui->item_add(no_anim_rect, id);
	gui->item_size(no_anim_rect);

	bool hovered = gui->is_item_hovered(0);
	b.pressed = gui->button_behavior(button, id, nullptr, &state->held);
	b.close = !state->held && !state->drag
		&& close_rect.Contains(gui->mouse_pos())
		&& gui->is_window_hovered(0)
		&& gui->mouse_clicked(0);

	if (state->held && !state->drag)
	{
		state->drag_timer += gui->fixed_speed(4.f);
		if (state->drag_timer > 0.75f)
			state->drag = true;
	}

	if (!state->held && state->drag)
	{
		state->drag_timer = 0;
		state->drag = false;
	}

	gui->easing(state->alpha, active ? 1.f : 0.f, 7.f, static_easing);
	gui->easing(state->hov, !active && (hovered || state->drag || state->held) ? 1.f : 0.f, 7.f, static_easing);
	gui->easing(state->close, close_rect.Contains(gui->mouse_pos()) && gui->is_window_hovered(0) ? clr->text.Value : clr->text_inactive.Value, 24.f, dynamic_easing);
	gui->easing(state->close_alpha, close_rect.Contains(gui->mouse_pos()) && gui->is_window_hovered(0) ? 1.f : 0.f, 7.f, static_easing);

	c_draw_list* draw_list = state->held ? gui->foreground_drawlist() : gui->window_drawlist();

	if (!state->held)
		draw->line(window->DrawList, rect.GetTL() + SCALE(0, 8), rect.GetBL() - SCALE(0, 8), draw->get_clr(clr->border));
	
	draw->rect_filled(draw_list, rect.Min, rect.Max, draw->get_clr(clr->layout, state->hov), SCALE(elements->screen.rounding), draw_flags_round_corners_top);
	draw->rect_filled(draw_list, rect.Min, rect.Max, draw->get_clr(clr->accent_dark, state->alpha), SCALE(elements->screen.rounding), draw_flags_round_corners_top);
	draw->rect(draw_list, rect.Min, rect.Max, draw->get_clr(clr->accent, state->alpha), SCALE(elements->screen.rounding), draw_flags_round_corners_top);
	draw->text_clipped(draw_list, font->get(inter, 15), rect.Min + SCALE(10, 0), rect.Max, draw->get_clr(clr->text), title.data(), 0, 0, { 0, 0.5 });
	
	draw->circle_filled(draw_list, close_rect.GetCenter(), SCALE(9), draw->get_clr(clr->white, 0.1f * state->close_alpha));
	draw->text_clipped(draw_list, font->get(icon_font, 10), close_rect.Min, close_rect.Max, draw->get_clr(state->close), "E", 0, 0, {0.5, 0.5});

	b.held = state->held;
	b.drag = state->drag;

	return b;
}

void c_widgets::session_button_order(std::vector<tab_slot_t> slots, tab_id dragging, tab_id* s_last_target, bool* s_last_after)
{
	if (dragging.valid() && slots.size() >= 2)
	{
		const float mx = gui->mouse_pos().x;

		// строим список кандидатов (все кроме dragging) в текущем порядке слотов
		tab_id first_id{}, last_id{};
		float first_cx = 0.f, last_cx = 0.f;

		bool have_any = false;
		for (const auto& s : slots)
		{
			if (s.id == dragging) continue;
			float cx = (s.rect.Min.x + s.rect.Max.x) * 0.5f;
			if (!have_any)
			{
				have_any = true;
				first_id = last_id = s.id;
				first_cx = last_cx = cx;
			}
			else
			{
				last_id = s.id;
				last_cx = cx;
			}
		}

		if (have_any)
		{
			tab_id target{};
			bool after = false;

			if (mx < first_cx)
			{
				target = first_id;
				after = false; // перед первой
			}
			else if (mx > last_cx)
			{
				target = last_id;
				after = true; // после последней
			}
			else
			{
				// найти первую вкладку (кроме dragging), центр которой правее мыши -> вставить перед ней
				for (const auto& s : slots)
				{
					if (s.id == dragging) continue;
					float cx = (s.rect.Min.x + s.rect.Max.x) * 0.5f;
					if (mx < cx)
					{
						target = s.id;
						after = false;
						break;
					}
				}

				// если не нашли (редко из-за float/границ) -> в конец
				if (!target.valid())
				{
					target = last_id;
					after = true;
				}
			}

			// анти-спам (и чуть меньше дерганий)
			if (target.valid() && (target != *s_last_target || after != *s_last_after))
			{
				mgr->move_tab(dragging, target, after);
				*s_last_target = target;
				*s_last_after = after;
			}
		}
	}
	else
	{
		// drag закончился — сбросим
		*s_last_target = tab_id{};
		*s_last_after = false;
	}
}