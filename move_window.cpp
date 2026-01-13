#include "../headers/includes.h"

void c_widgets::move_window(HWND hwnd, RECT rc)
{
    c_vec2 size = SCALE(elements->total_size);

    bool hovered = gui->is_window_hovered(0) &&
        IsMouseHoveringRect(GetWindowPos(),
            GetWindowPos() + c_vec2{ SCALE(elements->window.size.x, elements->header.height) });

    static bool clicked = false;

    bool any_imgui_hovered = ImGui::IsWindowHovered(ImGuiHoveredFlags_AnyWindow);

    if (hovered && GetIO().MouseClicked[0])
        clicked = true;

    if (!GetIO().MouseDown[0])
        clicked = false;

    if (clicked)
    {
        GetWindowRect(hwnd, &rc);
        MoveWindow(hwnd, rc.left + GetMouseDragDelta().x,
            rc.top + GetMouseDragDelta().y, size.x, size.y, FALSE);
    }

    GetWindowRect(hwnd, &rc);
    if (rc.right - rc.left != size.x || rc.bottom - rc.top != size.y)
    {
        MoveWindow(hwnd, rc.left, rc.top, size.x, size.y, FALSE);
    }

    if (!any_imgui_hovered)
    {
        SetWindowLongPtr(hwnd, GWL_EXSTYLE,
            GetWindowLongPtr(hwnd, GWL_EXSTYLE) | WS_EX_LAYERED | WS_EX_TRANSPARENT);
    }
    else
    {
        SetWindowLongPtr(hwnd, GWL_EXSTYLE,
            GetWindowLongPtr(hwnd, GWL_EXSTYLE) & ~WS_EX_TRANSPARENT);
    }
}