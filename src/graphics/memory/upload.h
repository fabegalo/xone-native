// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <memory>
#include <mutex>
#include <vector>
#include <d3d12.h>
#include <wrl/client.h>

namespace xboxone::era::graphics {
// Constant window snapshots are carved from large mapped upload pages; a page is reused once no
// retained submission references it (a committed resource per window cost ~0.1 ms per draw slot).
// Reference 1401cdef0 and 1401ced10. CBVs and direct IA snapshots require
// 256-byte alignment. Four size classes per doubling follow the first KiB.
constexpr UINT upload_block_limit=4u<<20,upload_page_bytes=16u<<20,upload_classes=52;
struct UploadClass {UINT index,bytes;};
constexpr UploadClass upload_class(UINT bytes) {
    if(bytes>upload_block_limit)return {upload_classes,bytes};
    if(bytes<=1024) {
        const auto index=bytes ? (bytes-1)/256:0;
        return {index,(index+1)*256};
    }
    const UINT base=std::bit_floor(bytes-1),step=base/4,quarter=(bytes-1-base)/step;
    return {4u*(UINT(std::bit_width(base))-10u)+quarter,base+(quarter+1)*step};
}
static_assert(upload_class(256).index==0 && upload_class(1024).index==3 &&
    upload_class(1025).bytes==1280 && upload_class(2048).index==7 &&
    upload_class(65537).bytes==81920 && upload_class(upload_block_limit).index==51 &&
    upload_class(upload_block_limit+256).index==upload_classes);
struct ConstantPage {
    Microsoft::WRL::ComPtr<ID3D12Resource> resource;
    BYTE* mapped=nullptr;UINT64 address=0;
    UINT capacity=0,used=0,live=0;
    struct Slot {UINT offset,next;};
    std::vector<Slot> slots;
    std::array<UINT,upload_classes> free_heads{}; // One-based indices. Never read back from UPLOAD memory.
};
struct ConstantArena {
    std::mutex mutex;
    std::vector<std::unique_ptr<ConstantPage>> pages;
    ConstantPage* spare=nullptr;
};
// Weak ownership prevents a producer from pinning retired blocks or a prior device.
struct SmallConstantImage {
    static constexpr UINT capacity=512;
    std::weak_ptr<ConstantArena> arena;
    std::weak_ptr<ConstantPage> block;
    D3D12_CONSTANT_BUFFER_VIEW_DESC view{};
    UINT length=0;
    BYTE data[capacity];
    std::shared_ptr<ConstantPage> find(const std::shared_ptr<ConstantArena>& owner,const BYTE* source,
                                      UINT bytes,D3D12_CONSTANT_BUFFER_VIEW_DESC& result) const {
        if(bytes!=length || std::memcmp(source,data,bytes) || arena.lock()!=owner)return {};
        auto retained=block.lock();
        if(retained)result=view;
        return retained;
    }
    void store(const std::shared_ptr<ConstantArena>& owner,const BYTE* source,UINT bytes,
               D3D12_CONSTANT_BUFFER_VIEW_DESC desc,const std::shared_ptr<ConstantPage>& lease) {
        if(bytes>capacity)return;
        arena=owner;block=lease;view=desc;length=bytes;
        std::memcpy(data,source,bytes);
    }
};
struct ConstantCursor {std::shared_ptr<ConstantPage> page;UINT64 at=0,remaining=0;};
struct ConstantWindow {std::shared_ptr<ConstantPage> page;UINT64 size=0;};

// The returned alias pins its block through the last submission using it.
HRESULT allocate_upload_window(ID3D12Device* device,const std::shared_ptr<ConstantArena>& owner,UINT64 aligned,std::shared_ptr<ConstantPage>& retained,UINT64& offset);
}
