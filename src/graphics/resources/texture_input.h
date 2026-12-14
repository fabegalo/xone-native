// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include "../../era/memory/era_memory.h"
#include <d3d11.h>

namespace xboxone::era::graphics {
HRESULT initialize_texture(ID3D12Device*,const TitleTextureLayout&,const D3D11_SUBRESOURCE_DATA*,void*);
}
