// SPDX-License-Identifier: BSD-3-Clause
// The console GPU's data and number formats as DXGI formats.
#pragma once
#include "gpu_state.h"

#include <dxgiformat.h>

namespace xboxone::era::graphics::original {
enum Number : Word { number_unorm = 0, number_snorm = 1, number_uint = 4, number_sint = 5, number_float = 7, number_srgb = 9 };
struct Format { DXGI_FORMAT typeless = DXGI_FORMAT_UNKNOWN, view = DXGI_FORMAT_UNKNOWN; Word bytes = 0, block = 1; }; // bytes per element or 4x4 block

inline Format format_of(Word data, Word number) {
    const auto pick = [&](DXGI_FORMAT typeless, Word bytes, DXGI_FORMAT unorm, DXGI_FORMAT snorm, DXGI_FORMAT u, DXGI_FORMAT s, DXGI_FORMAT f, DXGI_FORMAT srgb = DXGI_FORMAT_UNKNOWN) {
        const DXGI_FORMAT view = number == number_unorm ? unorm : number == number_snorm || number == 6 ? snorm : number == number_uint ? u : number == number_sint ? s :
                                 number == number_float ? f : number == number_srgb ? srgb : DXGI_FORMAT_UNKNOWN;
        return Format{typeless, view, bytes, 1};
    };
    const auto none = DXGI_FORMAT_UNKNOWN;
    const auto block = [&](DXGI_FORMAT typeless, Word bytes, DXGI_FORMAT unorm, DXGI_FORMAT other) { return Format{typeless, number == number_unorm ? unorm : other, bytes, 4}; };
    switch (data) {
    case 1: return pick(DXGI_FORMAT_R8_TYPELESS, 1, DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_R8_SNORM, DXGI_FORMAT_R8_UINT, DXGI_FORMAT_R8_SINT, none);
    case 2: return pick(DXGI_FORMAT_R16_TYPELESS, 2, DXGI_FORMAT_R16_UNORM, DXGI_FORMAT_R16_SNORM, DXGI_FORMAT_R16_UINT, DXGI_FORMAT_R16_SINT, DXGI_FORMAT_R16_FLOAT);
    case 3: return pick(DXGI_FORMAT_R8G8_TYPELESS, 2, DXGI_FORMAT_R8G8_UNORM, DXGI_FORMAT_R8G8_SNORM, DXGI_FORMAT_R8G8_UINT, DXGI_FORMAT_R8G8_SINT, none);
    case 4: return pick(DXGI_FORMAT_R32_TYPELESS, 4, none, none, DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R32_SINT, DXGI_FORMAT_R32_FLOAT);
    case 5: return pick(DXGI_FORMAT_R16G16_TYPELESS, 4, DXGI_FORMAT_R16G16_UNORM, DXGI_FORMAT_R16G16_SNORM, DXGI_FORMAT_R16G16_UINT, DXGI_FORMAT_R16G16_SINT, DXGI_FORMAT_R16G16_FLOAT);
    case 6: return pick(DXGI_FORMAT_R11G11B10_FLOAT, 4, none, none, none, none, DXGI_FORMAT_R11G11B10_FLOAT);
    case 9: return pick(DXGI_FORMAT_R10G10B10A2_TYPELESS, 4, DXGI_FORMAT_R10G10B10A2_UNORM, none, DXGI_FORMAT_R10G10B10A2_UINT, none, none);
    case 10: return pick(DXGI_FORMAT_R8G8B8A8_TYPELESS, 4, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_SNORM, DXGI_FORMAT_R8G8B8A8_UINT, DXGI_FORMAT_R8G8B8A8_SINT, none, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB);
    case 11: return pick(DXGI_FORMAT_R32G32_TYPELESS, 8, none, none, DXGI_FORMAT_R32G32_UINT, DXGI_FORMAT_R32G32_SINT, DXGI_FORMAT_R32G32_FLOAT);
    case 12: return pick(DXGI_FORMAT_R16G16B16A16_TYPELESS, 8, DXGI_FORMAT_R16G16B16A16_UNORM, DXGI_FORMAT_R16G16B16A16_SNORM, DXGI_FORMAT_R16G16B16A16_UINT, DXGI_FORMAT_R16G16B16A16_SINT, DXGI_FORMAT_R16G16B16A16_FLOAT);
    case 13: return pick(DXGI_FORMAT_R32G32B32_TYPELESS, 12, none, none, DXGI_FORMAT_R32G32B32_UINT, DXGI_FORMAT_R32G32B32_SINT, DXGI_FORMAT_R32G32B32_FLOAT);
    case 14: return pick(DXGI_FORMAT_R32G32B32A32_TYPELESS, 16, none, none, DXGI_FORMAT_R32G32B32A32_UINT, DXGI_FORMAT_R32G32B32A32_SINT, DXGI_FORMAT_R32G32B32A32_FLOAT);
    case 16: return pick(DXGI_FORMAT_B5G6R5_UNORM, 2, DXGI_FORMAT_B5G6R5_UNORM, none, none, none, none);
    case 17: return pick(DXGI_FORMAT_B5G5R5A1_UNORM, 2, DXGI_FORMAT_B5G5R5A1_UNORM, none, none, none, none);
    case 19: return pick(DXGI_FORMAT_B4G4R4A4_UNORM, 2, DXGI_FORMAT_B4G4R4A4_UNORM, none, none, none, none);
    case 34: return pick(DXGI_FORMAT_R9G9B9E5_SHAREDEXP, 4, none, none, none, none, DXGI_FORMAT_R9G9B9E5_SHAREDEXP);
    case 35: return block(DXGI_FORMAT_BC1_TYPELESS, 8, DXGI_FORMAT_BC1_UNORM, DXGI_FORMAT_BC1_UNORM_SRGB);
    case 36: return block(DXGI_FORMAT_BC2_TYPELESS, 16, DXGI_FORMAT_BC2_UNORM, DXGI_FORMAT_BC2_UNORM_SRGB);
    case 37: return block(DXGI_FORMAT_BC3_TYPELESS, 16, DXGI_FORMAT_BC3_UNORM, DXGI_FORMAT_BC3_UNORM_SRGB);
    case 38: return block(DXGI_FORMAT_BC4_TYPELESS, 8, DXGI_FORMAT_BC4_UNORM, DXGI_FORMAT_BC4_SNORM);
    case 39: return block(DXGI_FORMAT_BC5_TYPELESS, 16, DXGI_FORMAT_BC5_UNORM, DXGI_FORMAT_BC5_SNORM);
    case 40: return block(DXGI_FORMAT_BC6H_TYPELESS, 16, DXGI_FORMAT_BC6H_UF16, DXGI_FORMAT_BC6H_SF16);
    case 41: return block(DXGI_FORMAT_BC7_TYPELESS, 16, DXGI_FORMAT_BC7_UNORM, DXGI_FORMAT_BC7_UNORM_SRGB);
    default: return {};
    }
}
inline Word color_number(Word number) { return number == 6 ? Word{number_srgb} : number; } // color targets number sRGB differently
} // namespace xboxone::era::graphics::original
