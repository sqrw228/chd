#pragma once
#include <string>
#include "imgui.h"

class c_elements
{
public:

    c_vec2 total_size = { 1275, 654 };

    struct 
    {
        c_text name{ "Connection Manager" };
        c_vec2 size{ 960, 143 };
        c_vec2 remote_size{ 960, 496 };
        float rounding{ 10 };
        c_rect rect;
    } window;

    struct {
        float height = 42;
        c_vec2 padding = { 15, 15 };
    } header;

    struct {
        c_vec2 padding = { 15, 15 };
    } content;

    struct {
        float height = 12;
    } text_button;

    struct {
        float width;
        float height = 71;
        c_vec2 padding = { 15, 13 };
        float border_size = 2;
        float rounding = 8;
    } statistic_item;

    struct {
        float rounding = 8;
    } screen;

    struct {
        std::string name = "Logging";
        c_vec2 size = { 300, 654 };
    } logger_window;

    struct {
        c_vec2 padding = { 10, 10 };
        c_vec2 status_padding = { 10, 7 };
        float rounding = 8;
    } notify_item;

    struct {
        c_vec2 padding = { 15, 15 };
        float rounding = 8;
    } popup;

};

inline std::unique_ptr<c_elements> elements = std::make_unique<c_elements>();
