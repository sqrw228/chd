#pragma once
#include "../headers/includes.h"
#include "../headers/flags.h"
#include <memory>

class c_colors
{
public:
    c_col layout{ 35, 35, 33 };
    c_col child{ 40, 40, 38 };
    c_col border{ 60, 60, 58 };
    c_col popup{ 42, 42, 40 };
    c_col accent{ 203, 124, 94 };
    c_col accent_dark{ 68, 52, 44 };
    c_col text{ 210, 210, 210 };
    c_col text_inactive{ 140, 140, 140 };
    c_col white{ 255, 255, 255 };
    c_col black{ 0, 0, 0 };
};

inline std::unique_ptr<c_colors> clr = std::make_unique<c_colors>();
