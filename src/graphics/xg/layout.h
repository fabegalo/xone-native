// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include "../../era/memory/era_memory.h"
#include <array>

namespace xboxone::era::graphics {
HRESULT typed_buffer_format(DXGI_FORMAT format,UINT& element,UINT& encoding);
// Where the first texels of a level are, from the title library itself.
HRESULT texture_level_offset(const TitleTextureLayout& layout,UINT mip,UINT64& offset);
HRESULT rebase_texture_uav_descriptor(const TitleTextureLayout& layout,bool volume,UINT mip,UINT first,UINT count,std::array<UINT32,8>& descriptor);
bool display_abi_bound(bool modern);
bool diagnostics_enabled();
}
