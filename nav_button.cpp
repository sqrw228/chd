#include "../headers/includes.h"

c_vec2 get_popup_pos_fast()
{
	return c_rect{ GetItemRectMin(), GetItemRectMax() }.GetBL() + SCALE(0, 10);
}

struct nav_button_state_t
{
	float alpha;
	c_vec4 icon;
};

bool c_widgets::nav_button(std::string name, std::string icon, bool popup_always)
{
	c_window* window = gui->get_window();
	if (window->SkipItems)
	{
		return false;
	}

	c_id id = window->GetID(name.data());
	nav_button_state_t* state = gui->anim_container<nav_button_state_t>(id);

	c_vec2 pos = window->DC.CursorPos;
	c_vec2 size = SCALE({ elements->header.height, elements->header.height });
	c_rect rect = { pos, pos + size };

	gui->item_add(rect, id);
	gui->item_size(rect);

	bool held, hovered, pressed = gui->button_behavior(rect, id, &hovered, &held);

	if (pressed)
	{
		widgets->open_popup(name + "##popup");
	}

	bool is_popup_open = widgets->is_popup_open(name + "##popup");

	gui->easing(state->icon, hovered || is_popup_open ? clr->accent.Value : clr->text.Value, 24.f, dynamic_easing);
	gui->easing(state->alpha, hovered || is_popup_open ? 1.f : 0.f, 7.f, static_easing);

	draw->circle(window->DrawList, rect.GetCenter(), SCALE(17) * state->alpha, draw->get_clr(clr->accent), SCALE(100));

	draw->text_clipped(window->DrawList, font->get(icon_font, 16), rect.Min, rect.Max, draw->get_clr(state->icon), icon.data(), 0, 0, { 0.5, 0.5 });

	if (widgets->popup(name + "##popup", get_popup_pos_fast(), popup_always))
		return true;
	else
		return false;
}