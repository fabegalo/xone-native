// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <d3d12.h>
#include <wrl/client.h>
#include <map>
#include <iterator>
#include <utility>

namespace xboxone::era::memory {
struct RetiredBuffer {
    Microsoft::WRL::ComPtr<ID3D12Resource> resource;
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    UINT64 value=0;
};

// Protected by the backing registry lock. A submission retains its own references
// until retirement. Evicting a cache entry must never retire that submission.
template<class Key> class BufferPool {
    struct Entry {
        RetiredBuffer buffer;
        UINT64 charge;
        ID3D12Device* owner; // resource pins the owner
    };
    using Entries=std::multimap<Key,Entry>;
    Entries entries;
    static constexpr UINT64 capacity=64u<<20;
    UINT64 used=0;
    auto erase(typename Entries::iterator it) {
        used-=it->second.charge;
        return entries.erase(it);
    }
public:
    void keep(const Key& key,RetiredBuffer buffer) {
        const auto desc=buffer.resource->GetDesc();
        const UINT64 alignment=desc.Alignment ? desc.Alignment:D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
        if(desc.Width>capacity || alignment>capacity)return;
        const UINT64 bytes=(desc.Width+alignment-1)&~(alignment-1);
        Microsoft::WRL::ComPtr<ID3D12Device> device;
        if(!bytes || FAILED(buffer.resource->GetDevice(IID_PPV_ARGS(&device))))return;
        while(used+bytes>capacity)erase(std::prev(entries.end()));
        entries.emplace(key,Entry{std::move(buffer),bytes,device.Get()});
        used+=bytes;
    }
    void forget(ID3D12Device* device) {
        for(auto it=entries.begin();it!=entries.end();)
            if(it->second.owner==device)it=erase(it);
            else ++it;
    }
    // Prefer the newest completed entry. Other devices retain their own leases.
    Microsoft::WRL::ComPtr<ID3D12Resource> take(const Key& key,ID3D12Device* device,bool* busy=nullptr) {
        if(busy)*busy=false;
        auto [first,end]=entries.equal_range(key);
        while(first!=end) {
            const auto it=std::prev(end);
            if(it->second.owner!=device){end=it;continue;}
            auto& buffer=it->second.buffer;
            const auto done=buffer.fence ? buffer.fence->GetCompletedValue():UINT64(0);
            if(done==UINT64_MAX) {
                const bool last=it==first;
                end=erase(it);
                if(last)break;
                continue;
            }
            if(!buffer.fence || done>=buffer.value) {
                auto result=std::move(buffer.resource);
                erase(it);
                return result;
            }
            if(busy)*busy=true;
            end=it;
        }
        return nullptr;
    }
};
}
