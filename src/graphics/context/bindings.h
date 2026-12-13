// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include <wrl/client.h>
#include <cstdint>

namespace xboxone::era::graphics {
struct DeferredBuffer {
    Microsoft::WRL::ComPtr<IUnknown> original,version;
    bool mapped = false;
};
template<class BufferType> struct ConstantBindingKey {
    BufferType* buffer=nullptr;
    UINT64 first=0,bytes=0;
    bool operator==(const ConstantBindingKey&) const=default;
};
struct ConstantCacheKeyHash {
    template<class BufferType> SIZE_T operator()(const ConstantBindingKey<BufferType>& k) const noexcept {
        UINT64 h=reinterpret_cast<std::uintptr_t>(k.buffer)*0x9e3779b97f4a7c15ull;
        h^=(k.first+0x517cc1b727220a95ull)+(h<<6)+(h>>2);
        h^=(k.bytes+0x94d049bb133111ebull)+(h<<6)+(h>>2);
        return SIZE_T(h^(h>>33));
    }
};
}
