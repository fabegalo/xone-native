// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <windows.h>
#include <cstdint>
#include <string>

namespace xboxone::era {
// Captures are local title data, never portable runtime assets or gameplay certification.
HRESULT configure_graphics_capture(const std::wstring& path,UINT minimum_frame_draws=4000,UINT minimum_commands=16,const std::string& title_sha256={},const std::wstring& original_combase={},bool whole_frame=false);
HRESULT replay_graphics_capture(const std::wstring& path,const std::wstring& system_modules,UINT passes,bool warp,const std::wstring& report);
}
