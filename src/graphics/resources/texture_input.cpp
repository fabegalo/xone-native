// SPDX-License-Identifier: BSD-3-Clause
#define WIN32_LEAN_AND_MEAN
#include "texture_input.h"
#include <vector>

namespace xboxone::era::graphics {
HRESULT initialize_texture(ID3D12Device* device,const TitleTextureLayout& layout,const D3D11_SUBRESOURCE_DATA* initial,void* canonical) {
    const auto& d=layout.resource_desc;
    const UINT count=d.MipLevels*(d.Dimension==D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1 : d.DepthOrArraySize);
    std::vector<D3D11_SUBRESOURCE_DATA> inputs(count); SIZE_T read=0;
    if (!ReadProcessMemory(GetCurrentProcess(),initial,inputs.data(),inputs.size()*sizeof inputs[0],&read) || read!=inputs.size()*sizeof inputs[0]) return E_INVALIDARG;
    std::vector<unsigned char> linear;
    for (UINT subresource=0;subresource<count;++subresource) {
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{}; UINT rows=0; UINT64 row_bytes=0;
        device->GetCopyableFootprints(&d,subresource,1,0,&footprint,&rows,&row_bytes,nullptr);
        const auto& source=inputs[subresource];
        const UINT depth=footprint.Footprint.Depth;
        const UINT64 slice=row_bytes*rows,total=slice*depth;
        const UINT64 source_span=UINT64(depth ? depth-1 : 0)*source.SysMemSlicePitch+UINT64(rows ? rows-1 : 0)*source.SysMemPitch+row_bytes;
        if (!source.pSysMem || !row_bytes || !rows || !depth || row_bytes>UINT_MAX || slice>UINT_MAX || total>layout.bytes ||
            source.SysMemPitch<row_bytes || (depth>1 && source.SysMemSlicePitch<UINT64(source.SysMemPitch)*rows) ||
            source_span>UINTPTR_MAX-reinterpret_cast<std::uintptr_t>(source.pSysMem)) return E_INVALIDARG;
        // Coalesce only contiguous guest bytes. Never touch padding or a gap between slices.
        linear.resize(SIZE_T(total));
        const bool packed=source.SysMemPitch==row_bytes;
        const UINT spans=packed ? 1:rows;
        const SIZE_T span_bytes=SIZE_T(packed ? slice:row_bytes);
        if(packed && (depth==1 || source.SysMemSlicePitch==slice)) {
            if(!ReadProcessMemory(GetCurrentProcess(),source.pSysMem,linear.data(),SIZE_T(total),&read) ||
                read!=total)return E_INVALIDARG;
        } else for (UINT z=0;z<depth;++z) for (UINT row=0;row<spans;++row) {
            const auto* address=static_cast<const unsigned char*>(source.pSysMem)+SIZE_T(z)*source.SysMemSlicePitch+SIZE_T(row)*source.SysMemPitch;
            if (!ReadProcessMemory(GetCurrentProcess(),address,linear.data()+SIZE_T(z)*SIZE_T(slice)+SIZE_T(row)*SIZE_T(row_bytes),span_bytes,&read) || read!=span_bytes) return E_INVALIDARG;
        }
        const HRESULT hr=layout.copy(layout.context.get(),true,linear.data(),canonical,subresource,UINT(row_bytes),UINT(slice),nullptr);
        if (FAILED(hr)) return hr;
    }
    return S_OK;
}
}
