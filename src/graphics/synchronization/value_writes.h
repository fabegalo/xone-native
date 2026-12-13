// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include <deque>
#include <tuple>
#include <memory>
#include <mutex>
#include <d3d12.h>
#include <wrl/client.h>

namespace xboxone::era::graphics {
struct ValueWrites;
// Caller serializes queue submission. The callback holds the fence until publication.
HRESULT signal_value_write(std::shared_ptr<ValueWrites>& writes,ID3D12Device* device,ID3D12CommandQueue* queue,void* destination,UINT value);
}
