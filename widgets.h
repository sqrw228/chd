#pragma once
#include "includes.h"

#define IMGUI_DEFINE_MATH_OPERATORS

struct statistic_item_t {
    std::string name;
    std::string result;
};

struct popup_storage_t
{
    std::string name;
    bool open;
    float alpha;
    ImVec2 size;
};

struct session_button_t {
    bool pressed;
    bool close;
    bool held;
    bool drag;
};

struct tab_slot_t { 
    tab_id id; 
    c_rect rect; 
};

class c_widgets
{
public:

    std::vector<popup_storage_t> popup_storage;

    bool is_popup_open(std::string name);
    void open_popup(std::string name);
    void close_popup(std::string name);
    bool popup(std::string name, c_vec2 pos, bool always = false);
    void end_popup();
    
    void text(std::string text);
    bool text_scroll_slider(std::string name, int* callback, int vmin, int vmax);
    void statistic_item(std::string name, std::string result);
    void notify_item(int id, std::string text, std::string status, std::string time);

    void move_window(HWND hwnd, RECT rc);

    void update_lightnings(c_vec2 area_a, c_vec2 area_b, lightning_axis_t axis);

    bool nav_button(std::string name, std::string icon, bool popup_always = false);

    bool button(std::string name);

    void init_zoom_system(std::string name, c_vec2 canvas_min, c_vec2 canvas_max, c_vec2* uv_min, c_vec2* uv_max, bool* is_panning, bool plus_pressed, bool minus_pressed);

    bool text_field(std::string name, char* buf, int buf_size);

    session_button_t session_button(std::string title, tab_id tid, bool active, float width);

    void session_button_order(std::vector<tab_slot_t> slots, tab_id dragging, tab_id* s_last_target, bool* s_last_after);
};

inline std::unique_ptr<c_widgets> widgets = std::make_unique<c_widgets>();
