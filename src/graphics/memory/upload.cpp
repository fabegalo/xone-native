// SPDX-License-Identifier: BSD-3-Clause
#define NOMINMAX
#include "upload.h"

namespace xboxone::era::graphics {
// The shared_ptr carried by a snapshot aliases its page but owns this block.
// Captures, cached views, IA and submissions all keep exactly the same lease.
struct ConstantBlock {
    std::shared_ptr<ConstantArena> arena;
    ConstantPage* page=nullptr;
    UINT bucket=0,slot=0;
    ~ConstantBlock() {
        if(!page)return;
        std::unique_ptr<ConstantPage> retired;
        std::lock_guard lock(arena->mutex);
        if(--page->live) {
            // The slot was provisioned when carved. Returning it cannot allocate.
            auto& head=page->free_heads[bucket];
            page->slots[slot].next=head;head=slot+1;
        } else if(bucket<upload_classes && !arena->spare) {
            page->used=0;page->slots.clear();page->free_heads.fill(0);
            arena->spare=page;
        } else {
            auto& pages=arena->pages;
            auto found=std::find_if(pages.begin(),pages.end(),[&](const auto& p){return p.get()==page;});
            retired=std::move(*found);pages.erase(found);
        }
    }
};
HRESULT allocate_upload_window(ID3D12Device* device,const std::shared_ptr<ConstantArena>& owner,UINT64 aligned,std::shared_ptr<ConstantPage>& retained,UINT64& offset) try {
    if(!aligned || aligned>UINT_MAX || (aligned&255))return E_INVALIDARG;
    const auto size=upload_class(UINT(aligned));
    auto lease=std::make_shared<ConstantBlock>();
    lease->arena=owner;
    auto& arena=*lease->arena;
    std::unique_ptr<ConstantPage> fresh;
    std::unique_lock lock(arena.mutex);
    // Reference 1401ce9c0. Reuse a retired block of this class even while
    // adjacent blocks are still in flight. Otherwise carve a contiguous tail.
    const auto select=[&]() -> ConstantPage* {
        if(size.index==upload_classes)return nullptr;
        ConstantPage* tail=nullptr;
        for(const auto& page:arena.pages) {
            if(page->free_heads[size.index])return page.get();
            if(!tail && page->live && size.bytes<=page->capacity-page->used)tail=page.get();
        }
        return tail ? tail:arena.spare;
    };
    auto* page=select();
    if(!page) {
        // Reference 1401cfd60/1401ce5b0. Map outside the allocator lock,
        // then retry the free lists in case a submission retired meanwhile.
        lock.unlock();
        fresh=std::make_unique<ConstantPage>();
        fresh->capacity=size.index==upload_classes ? size.bytes:upload_page_bytes;
        D3D12_HEAP_PROPERTIES heap{};heap.Type=D3D12_HEAP_TYPE_UPLOAD;heap.CreationNodeMask=heap.VisibleNodeMask=1;
        D3D12_RESOURCE_DESC desc{};desc.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;desc.Width=fresh->capacity;
        desc.Height=1;desc.DepthOrArraySize=1;desc.MipLevels=1;desc.SampleDesc.Count=1;desc.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        HRESULT hr=device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&desc,D3D12_RESOURCE_STATE_GENERIC_READ,nullptr,IID_PPV_ARGS(&fresh->resource));
        const D3D12_RANGE empty{};void* mapped=nullptr;
        if(SUCCEEDED(hr))hr=fresh->resource->Map(0,&empty,&mapped);
        if(FAILED(hr))return hr;
        fresh->mapped=static_cast<BYTE*>(mapped);fresh->address=fresh->resource->GetGPUVirtualAddress();
        fresh->slots.reserve(1);
        lock.lock();
        page=select();
        if(!page) {
            page=fresh.get();
            arena.pages.push_back(std::move(fresh));
        }
    }
    if(size.index<upload_classes && page->free_heads[size.index]) {
        lease->slot=page->free_heads[size.index]-1;
        page->free_heads[size.index]=page->slots[lease->slot].next;
    } else {
        lease->slot=UINT(page->slots.size());
        page->slots.push_back({page->used,0});
        page->used+=size.bytes;
    }
    if(arena.spare==page)arena.spare=nullptr;
    ++page->live;
    lease->bucket=size.index;lease->page=page;
    offset=page->slots[lease->slot].offset;
    lock.unlock();
    retained=std::shared_ptr<ConstantPage>(std::move(lease),page);
    return S_OK;
} catch(const std::bad_alloc&) {return E_OUTOFMEMORY;}
}
