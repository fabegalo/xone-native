// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <Windows.h>
#include <d3d11shader.h>
#include <cstdint>
#include <vector>

namespace xboxone::era {
// Reference 1405a07a0 / 140494bc0: arithmetic compatibility before native submission.
HRESULT translate_reference_shader(std::vector<std::uint8_t>& code, const char* creator);
// Adds cb/t/s/u registers declared in SHDR/SHEX but absent from reflection (stripped RDEF).
// S_FALSE: nothing added; DXGI_ERROR_UNSUPPORTED: SM5.1 register ranges.
HRESULT add_declared_bindings(const std::vector<std::uint8_t>& code, std::vector<D3D11_SHADER_INPUT_BIND_DESC>& bindings);
// The console links stages at the draw and gives a pixel shader zeroes for what the stage before it leaves out;
// Direct3D 12 refuses such a pair. The first takes inputs that are declared but never read out of a pixel shader's
// signature, the second adds outputs that are zero to a vertex shader.
void drop_unread_inputs(std::vector<std::uint8_t>& code);
HRESULT add_zero_outputs(std::vector<std::uint8_t>& code, const std::vector<D3D11_SIGNATURE_PARAMETER_DESC>& missing);
}
