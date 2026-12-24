// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <d3d12.h>
namespace xboxone::era::graphics {
HRESULT create_native_device(ID3D12Device** out); // the host's GPU, with the session's diagnostic options
void describe_lost_device(ID3D12Device* device); // once, to the log: why the GPU stopped and on what; nothing while it works
}
