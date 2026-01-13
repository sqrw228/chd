#include "../headers/includes.h"

struct zoom_system_state_t
{
    ImVec2 zoom_min = { 0, 0 };
    ImVec2 zoom_max = { 1, 1 };
    float zoom_factor = 1.0f;
    bool is_panning = false;
    ImVec2 pan_start_pos;
    ImVec2 pan_start_min;
    ImVec2 pan_start_max;
    float last_zoom_time = 0.0f;
    float last_pan_time = 0.0f;
    ImVec2 zoom_min_anim = { 0, 0 };
    ImVec2 zoom_max_anim = { 1, 1 };
};

void c_widgets::init_zoom_system(std::string name, c_vec2 canvas_min, c_vec2 canvas_max, c_vec2* uv_min, c_vec2* uv_max, bool* is_panning, bool plus_pressed, bool minus_pressed)
{
    c_window* window = gui->get_window();
    if (window->SkipItems)
    {
        return;
    }

    c_id id = window->GetID(name.data());

    zoom_system_state_t* state = gui->anim_container<zoom_system_state_t>(id);

    c_rect canvas_rect = { canvas_min, canvas_max };
    ImVec2 canvas_size = canvas_rect.GetSize();

    static const float operation_cooldown = 0.01f;

    const float zoom_speed = 0.1f;
    float current_time = ImGui::GetTime();

    ImVec2 mouse_pos = gui->mouse_pos();
    bool mouse_over_canvas = canvas_rect.Contains(mouse_pos);

    bool allow = false;

    if (mouse_over_canvas && !ImGui::IsAnyItemActive())
        allow = true;
    if (plus_pressed || minus_pressed)
        allow = true;

    if (allow) {

        float wheel = ImGui::GetIO().MouseWheel;

        if (plus_pressed || minus_pressed)
        {
            mouse_pos = canvas_rect.GetCenter();
            wheel = plus_pressed ? 0.5f : -0.5f;
        }

        if (wheel != 0.0f && !state->is_panning &&
            (current_time - state->last_zoom_time > operation_cooldown))
        {
            state->last_zoom_time = current_time;

            float old_zoom = state->zoom_factor;

            state->zoom_factor += wheel * zoom_speed * state->zoom_factor;
            state->zoom_factor = ImClamp(state->zoom_factor, 1.0f, 4.0f);

            if (fabsf(old_zoom - state->zoom_factor) > 0.001f)
            {
                float mouse_uv_x = (mouse_pos.x - canvas_rect.Min.x) / canvas_size.x;
                float mouse_uv_y = (mouse_pos.y - canvas_rect.Min.y) / canvas_size.y;

                mouse_uv_x = ImClamp(state->zoom_min.x + mouse_uv_x * (state->zoom_max.x - state->zoom_min.x), 0.0f, 1.0f);
                mouse_uv_y = ImClamp(state->zoom_min.y + mouse_uv_y * (state->zoom_max.y - state->zoom_min.y), 0.0f, 1.0f);

                float scale_change = state->zoom_factor / old_zoom;

                state->zoom_min.x = mouse_uv_x - (mouse_uv_x - state->zoom_min.x) / scale_change;
                state->zoom_min.y = mouse_uv_y - (mouse_uv_y - state->zoom_min.y) / scale_change;
                state->zoom_max.x = mouse_uv_x + (state->zoom_max.x - mouse_uv_x) / scale_change;
                state->zoom_max.y = mouse_uv_y + (state->zoom_max.y - mouse_uv_y) / scale_change;

                ImVec2 zoom_range = {
                    state->zoom_max.x - state->zoom_min.x,
                    state->zoom_max.y - state->zoom_min.y
                };

                if (state->zoom_min.x < 0.0f)
                {
                    state->zoom_min.x = 0.0f;
                    state->zoom_max.x = zoom_range.x;
                }
                if (state->zoom_max.x > 1.0f)
                {
                    state->zoom_max.x = 1.0f;
                    state->zoom_min.x = 1.0f - zoom_range.x;
                }
                if (state->zoom_min.y < 0.0f)
                {
                    state->zoom_min.y = 0.0f;
                    state->zoom_max.y = zoom_range.y;
                }
                if (state->zoom_max.y > 1.0f)
                {
                    state->zoom_max.y = 1.0f;
                    state->zoom_min.y = 1.0f - zoom_range.y;
                }

                state->zoom_max.x = ImMax(state->zoom_max.x, state->zoom_min.x + 0.01f);
                state->zoom_max.y = ImMax(state->zoom_max.y, state->zoom_min.y + 0.01f);
            }
        }

        if (gui->mouse_clicked(mouse_button_right, false) &&
            (current_time - state->last_zoom_time > operation_cooldown * 2))
        {
            state->is_panning = true;
            state->pan_start_pos = mouse_pos;
            state->pan_start_min = state->zoom_min;
            state->pan_start_max = state->zoom_max;
            state->last_pan_time = current_time;
        }

        if (state->is_panning && gui->mouse_down(mouse_button_right) &&
            (current_time - state->last_pan_time > operation_cooldown))
        {
            state->last_pan_time = current_time;

            ImVec2 mouse_delta = { mouse_pos.x - state->pan_start_pos.x,
                                 mouse_pos.y - state->pan_start_pos.y };

            if (fabsf(mouse_delta.x) > 0.1f || fabsf(mouse_delta.y) > 0.1f)
            {
                float delta_uv_x = mouse_delta.x / canvas_size.x * (state->pan_start_max.x - state->pan_start_min.x);
                float delta_uv_y = mouse_delta.y / canvas_size.y * (state->pan_start_max.y - state->pan_start_min.y);

                ImVec2 new_min = { state->pan_start_min.x - delta_uv_x, state->pan_start_min.y - delta_uv_y };
                ImVec2 new_max = { state->pan_start_max.x - delta_uv_x, state->pan_start_max.y - delta_uv_y };

                ImVec2 zoom_range = { new_max.x - new_min.x, new_max.y - new_min.y };

                if (new_min.x < 0.0f)
                {
                    new_min.x = 0.0f;
                    new_max.x = zoom_range.x;
                }
                else if (new_max.x > 1.0f)
                {
                    new_max.x = 1.0f;
                    new_min.x = 1.0f - zoom_range.x;
                }

                if (new_min.y < 0.0f)
                {
                    new_min.y = 0.0f;
                    new_max.y = zoom_range.y;
                }
                else if (new_max.y > 1.0f)
                {
                    new_max.y = 1.0f;
                    new_min.y = 1.0f - zoom_range.y;
                }

                state->zoom_min = new_min;
                state->zoom_max = new_max;
            }
        }

        if (!gui->mouse_down(mouse_button_right))
        {
            state->is_panning = false;
        }

        if (gui->mouse_double_clicked(mouse_button_right) && !state->is_panning)
        {
            state->zoom_min = { 0, 0 };
            state->zoom_max = { 1, 1 };
            state->zoom_factor = 1.0f;
        }
    }

    state->zoom_min.x = ImClamp(state->zoom_min.x, 0.f, 0.99f);
    state->zoom_min.y = ImClamp(state->zoom_min.y, 0.f, 0.99f);
    state->zoom_max.x = ImClamp(state->zoom_max.x, state->zoom_min.x + 0.01f, 1.f);
    state->zoom_max.y = ImClamp(state->zoom_max.y, state->zoom_min.y + 0.01f, 1.f);

    float actual_zoom_x = 1.0f / (state->zoom_max.x - state->zoom_min.x);
    float actual_zoom_y = 1.0f / (state->zoom_max.y - state->zoom_min.y);
    state->zoom_factor = (actual_zoom_x + actual_zoom_y) * 0.5f;

    gui->easing(state->zoom_min_anim.x, state->zoom_min.x, 24.f, dynamic_easing);
    gui->easing(state->zoom_min_anim.y, state->zoom_min.y, 24.f, dynamic_easing);
    gui->easing(state->zoom_max_anim.x, state->zoom_max.x, 24.f, dynamic_easing);
    gui->easing(state->zoom_max_anim.y, state->zoom_max.y, 24.f, dynamic_easing);

    *uv_min = state->zoom_min_anim;
    *uv_max = state->zoom_max_anim;
    *is_panning = state->is_panning;
}