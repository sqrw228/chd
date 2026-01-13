#pragma once
#include <string>
#include <vector>
#include "imgui.h"
#include "../headers/flags.h"
#include "../rdx/easy_viewer.h"
#include "../headers/manager.h"
#include <D3DX11.h>
#include <Windows.h>

class c_variables
{
public:

	struct
	{
		float dpi = 1.f;
		int stored_dpi = 100;
		bool dpi_changed = true;

		bool logging = false;
		bool logging_stored = false;
		float logging_alpha;

		bool statistic = true;

	} gui;

	struct
	{
		bool enabled;
		bool fix;
	} zoom;

	struct
	{
		tab_id active{};
		tab_id stored{};
		float alpha;
	} session;

	struct
	{
		HWND hwnd;
		RECT rc;
		ID3D11Device* device = nullptr;
		ID3D11DeviceContext* ctx = nullptr;
		IDXGISwapChain* swap_chain = nullptr;
	} winapi;

	struct
	{
		ID3D11ShaderResourceView* desktop_screenshot = nullptr;
	} texture;

	gui_style style;

};

inline std::unique_ptr<c_variables> var = std::make_unique<c_variables>();
