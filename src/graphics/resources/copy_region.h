// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include <d3d11.h>

namespace xboxone::era::graphics {
struct ResourceCopyRegion {
    UINT destination_subresource=0,x=0,y=0,z=0,source_subresource=0;
    D3D11_BOX box{};
    bool has_box=false;
};
}
