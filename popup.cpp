#include "../headers/includes.h"

bool c_widgets::is_popup_open(std::string name)
{
	bool open = false;

	for (auto& popup : widgets->popup_storage)
	{
		if (popup.name == name) 
		{
			open = popup.alpha > 0;
			break;
		}
	}

	return open;
}

void c_widgets::open_popup(std::string name) 
{
	bool exists = false;

	for (auto& popup : widgets->popup_storage)
	{
		if (popup.name == name) 
		{
			popup.open = true;
			exists = true;
			break;
		}
	}

	if (!exists)
	{
		widgets->popup_storage.push_back({ name, true, 0.f });
	}
}

void c_widgets::close_popup(std::string name) 
{
	for (auto& popup : widgets->popup_storage)
	{
		if (popup.name == name) 
		{
			popup.open = false;
			break;
		}
	}
}

bool c_widgets::popup(std::string name, c_vec2 pos, bool always) 
{
	int i = -1;
	bool find = false;

	for (int k = 0; k < widgets->popup_storage.size(); ++k)
	{
		if (widgets->popup_storage[k].name == name)
		{
			i = k;
			find = true;
			break;
		}
	}

	if (!find)
	{
		return false;
	}

	gui->easing(widgets->popup_storage[i].alpha, widgets->popup_storage[i].open ? 1.f : 0.f, 7.f, static_easing);

	if (widgets->popup_storage[i].alpha < 0.01f)
	{
		return false;
	}

	gui->push_var(style_var_alpha, widgets->popup_storage[i].alpha);
    gui->push_var(style_var_window_padding, SCALE(0, 0));
    gui->push_var(style_var_item_spacing, SCALE(0, 0));
	
	gui->set_next_window_pos(gui->adjust_window_pos(pos + SCALE(0, 10 * (1.f - widgets->popup_storage[i].alpha)), widgets->popup_storage[i].size));
	gui->set_next_window_size(SCALE(150, 0));

	gui->begin(name, nullptr, window_flags_always_auto_resize | window_flags_no_focus_on_appearing | window_flags_no_move | window_flags_no_background | window_flags_no_decoration | window_flags_no_scrollbar | window_flags_no_scroll_with_mouse | window_flags_no_nav);
	widgets->popup_storage[i].size = gui->window_size();
	
    draw->rect_filled(gui->window_drawlist(), gui->get_window()->Rect().Min, gui->get_window()->Rect().Max, draw->get_clr(clr->popup, 0.95f), SCALE(elements->popup.rounding));
    draw->rect(gui->window_drawlist(), gui->get_window()->Rect().Min, gui->get_window()->Rect().Max, draw->get_clr(clr->border), SCALE(elements->popup.rounding));

	if (!always)
	{
		gui->set_window_focus();

		if (!ImRect(gui->window_pos(), gui->window_pos() + gui->window_size()).Contains(GetMousePos()) && (gui->mouse_clicked(0) || gui->mouse_clicked(1) || IsKeyPressed(ImGuiKey_MouseWheelY))) 
		{
			widgets->popup_storage[i].open = false;
		}
	}

	return true;
}

void c_widgets::end_popup() {
	gui->end();
	gui->pop_var(3);
}