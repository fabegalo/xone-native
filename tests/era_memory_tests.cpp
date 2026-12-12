// SPDX-License-Identifier: BSD-3-Clause
#include "xboxone_native/era_loader.h"
#include "../src/era_memory.h"
#include "../src/era_display.h"
#include "../src/era_shader_translation.h"
#include <dxgi1_4.h>
#include <d3dcompiler.h>
#include <d3d11.h>
#include <d3d12sdklayers.h>
#include <d3d11shader.h>
#include <wrl/client.h>
#include <cstring>
#include <iostream>
#include <algorithm>
#include <vector>
#include <filesystem>
#include <cmath>
#include <thread>
#include <future>
#include <chrono>

using Microsoft::WRL::ComPtr;
using namespace xboxone::era;
namespace {
int failures = 0;
void check(bool ok, const char* text) {
    if (!ok) { ++failures; std::cerr << "FAIL: " << text << '\n'; }
}
struct AllocationHookCycle {
    BYTE* address=nullptr;
    HANDLE entered=nullptr,retired=nullptr;
    HRESULT copied=E_PENDING;
};
AllocationHookCycle* allocation_hook_cycle=nullptr;
BYTE* queued_free_metadata=nullptr;
UINT queued_free_calls=0;
void WINAPI queued_metadata_free(void*,ULONGLONG) {
    *queued_free_metadata=0x79;++queued_free_calls;
}
struct SynchronousCaptureCallback {
    TitleGpuResource* resource=nullptr;
    std::shared_ptr<void> owner;
    TitleGpuCaptureWatch* watch=nullptr;
    std::vector<TitleGpuCaptureSpan>* spans=nullptr;
    UINT64 generation=0;
    BYTE* write_after=nullptr;
    HRESULT read=E_PENDING,write=E_PENDING,observed=E_PENDING,snapshot=E_PENDING,rearmed=E_PENDING,copied=E_PENDING;
    TitleGpuQueuedFallback read_reason{},write_reason{};
};
SynchronousCaptureCallback* synchronous_capture_callback=nullptr;
void WINAPI synchronous_capture_free(void*,ULONGLONG) {
    auto& f=*synchronous_capture_callback;std::shared_ptr<void> lease;
    const TitleGpuQueuedAccess read[]{ {f.resource,false} },write[]{ {f.resource,true} };
    f.read=reserve_title_gpu_access(read,f.owner,[](void*){},nullptr,lease,&f.read_reason);
    f.write=reserve_title_gpu_access(write,f.owner,[](void*){},nullptr,lease,&f.write_reason);
    f.observed=f.watch->state ? S_OK:observe_title_gpu_capture(*f.resource,0,f.owner,*f.watch);
    if(f.observed!=S_OK)return;
    f.snapshot=snapshot_title_gpu_capture_observed(*f.watch,*f.spans,f.resource->size,f.generation);
    f.rearmed=rearm_title_gpu_capture(*f.watch);
    if(f.write_after){const BYTE value=0x7a;f.copied=copy_title_cpu_memory(f.write_after,&value,1);}
}
void* WINAPI cycle_allocate(SIZE_T,ULONGLONG) {
    auto& state=*allocation_hook_cycle;
    SetEvent(state.entered);
    const BYTE value=0x79;
    state.copied=copy_title_cpu_memory(state.address,&value,1);
    return state.copied==S_OK ? state.address:nullptr;
}
void WINAPI cycle_release(void*,ULONGLONG) {SetEvent(allocation_hook_cycle->retired);}
void barrier(ID3D12GraphicsCommandList* list, ID3D12Resource* resource,
             D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
    list->ResourceBarrier(1, &b);
}
bool shader_arithmetic(ID3D12Device* device,ID3D12CommandQueue* queue,ID3D12CommandAllocator* allocator,
                       ID3D12GraphicsCommandList* list,ID3D12Resource* readback) {
    const HMODULE compiler=LoadLibraryExW(L"d3dcompiler_47.dll",nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32);
    if(!compiler)return false;
    const auto compile=reinterpret_cast<decltype(&D3DCompile)>(GetProcAddress(compiler,"D3DCompile"));
    const auto reflect=reinterpret_cast<decltype(&D3DReflect)>(GetProcAddress(compiler,"D3DReflect"));
    constexpr char fixture[]="cbuffer Inputs:register(b0){float4 a;float4 b;} RWByteAddressBuffer output:register(u0);"
        "Texture2D<float4> empty0:register(t0);Texture2D<float4> empty1:register(t1);SamplerState border:register(s0);"
        "[numthreads(1,1,1)] void main(){output.Store4(0,asuint(a*b));output.Store4(16,asuint(a/b));"
        "output.Store4(32,asuint(mad(a,b,3.0)));output.Store(48,asuint(dot(a.xy,b.xy)));"
        "output.Store(52,asuint(dot(a.xyw,b.xyw)));output.Store(56,asuint(dot(a.xyww,b.xyww)));"
        "output.Store4(64,asuint(empty0.SampleLevel(border,float2(1,1),0)));"
        "output.Store4(80,asuint(empty1.SampleLevel(border,float2(1,1),0)));}";
    ComPtr<ID3DBlob> original,errors,signature;
    HRESULT hr=compile?compile(fixture,sizeof fixture-1,nullptr,nullptr,nullptr,"main","cs_5_0",D3DCOMPILE_SKIP_OPTIMIZATION,0,&original,&errors):E_NOINTERFACE;
    std::vector<std::uint8_t> translated;
    if(SUCCEEDED(hr)) {
        const auto* begin=static_cast<const std::uint8_t*>(original->GetBufferPointer());
        translated.assign(begin,begin+original->GetBufferSize());
        auto unchanged=translated;
        check(translate_reference_shader(unchanged,"Microsoft (R) HLSL Shader Compiler 9.30.9821.0")==S_FALSE && unchanged==translated,
              "the reference's modern compiler exception preserves the complete original shader");
        auto malformed=translated;malformed.resize(31);const auto preimage=malformed;
        check(translate_reference_shader(malformed,nullptr)==E_INVALIDARG && malformed==preimage,
              "malformed translation input is rejected without changing caller bytes");
        std::vector<D3D11_SHADER_INPUT_BIND_DESC> declared;
        const auto has=[&](D3D_SHADER_INPUT_TYPE type,UINT slot,D3D_SRV_DIMENSION dimension) {
            for(const auto& b:declared)if(b.Type==type && b.BindPoint==slot && b.BindCount==1 && b.Dimension==dimension)return true;
            return false;
        };
        check(add_declared_bindings(translated,declared)==S_OK && declared.size()==5 && has(D3D_SIT_CBUFFER,0,D3D_SRV_DIMENSION_UNKNOWN) &&
              has(D3D_SIT_UAV_RWBYTEADDRESS,0,D3D_SRV_DIMENSION_BUFFER) && has(D3D_SIT_TEXTURE,0,D3D_SRV_DIMENSION_TEXTURE2D) &&
              has(D3D_SIT_TEXTURE,1,D3D_SRV_DIMENSION_TEXTURE2D) && has(D3D_SIT_SAMPLER,0,D3D_SRV_DIMENSION_UNKNOWN),
              "stripped-reflection shaders recover every declared cb/t/s/u register");
        check(add_declared_bindings(translated,declared)==S_FALSE && declared.size()==5,"declared registers already reflected are not duplicated");
        hr=translate_reference_shader(translated,"Microsoft (R) HLSL Shader Compiler 9.30.9200.16384");
        check(hr==S_OK,"owned arithmetic fixture exercises the reference shader rewrite");
        const auto set_part=reinterpret_cast<decltype(&D3DSetBlobPart)>(GetProcAddress(compiler,"D3DSetBlobPart"));
        const auto get_part=reinterpret_cast<decltype(&D3DGetBlobPart)>(GetProcAddress(compiler,"D3DGetBlobPart"));
        ComPtr<ID3DBlob> tagged,retained,verified;constexpr BYTE metadata[]{7,8,9};
        HRESULT tagged_hr=set_part?set_part(original->GetBufferPointer(),original->GetBufferSize(),D3D_BLOB_PRIVATE_DATA,0,metadata,sizeof metadata,&tagged):E_NOINTERFACE;
        if(SUCCEEDED(tagged_hr)) {
            const auto* bytes=static_cast<const BYTE*>(tagged->GetBufferPointer());std::vector<BYTE> tagged_code(bytes,bytes+tagged->GetBufferSize());
            tagged_hr=translate_reference_shader(tagged_code,nullptr);
            if(SUCCEEDED(tagged_hr))tagged_hr=get_part?get_part(tagged_code.data(),tagged_code.size(),D3D_BLOB_PRIVATE_DATA,0,&retained):E_NOINTERFACE;
            if(SUCCEEDED(tagged_hr))tagged_hr=set_part(tagged_code.data(),tagged_code.size(),D3D_BLOB_PRIVATE_DATA,0,metadata,sizeof metadata,&verified);
        }
        check(SUCCEEDED(tagged_hr)&&retained&&retained->GetBufferSize()==sizeof metadata&&
              std::memcmp(retained->GetBufferPointer(),metadata,sizeof metadata)==0,
              "the native compiler verifies rewritten checksums and retains non-word-sized private metadata");
    }
    ComPtr<ID3D11ShaderReflection> reflection;
    if(SUCCEEDED(hr))hr=reflect?reflect(translated.data(),translated.size(),IID_PPV_ARGS(&reflection)):E_NOINTERFACE;
    D3D11_SHADER_DESC shader_desc{};
    if(SUCCEEDED(hr))hr=reflection->GetDesc(&shader_desc);
    check(SUCCEEDED(hr)&&shader_desc.BoundResources==5,"rewritten DXBC retains real resource reflection");
    D3D12_ROOT_PARAMETER parameters[3]{};
    parameters[0].ParameterType=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;parameters[0].Constants={0,0,8};
    parameters[1].ParameterType=D3D12_ROOT_PARAMETER_TYPE_UAV;parameters[1].Descriptor={0,0};
    D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV,2,0,0,0};
    parameters[2].ParameterType=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;parameters[2].DescriptorTable={1,&range};
    D3D12_STATIC_SAMPLER_DESC border{};border.Filter=D3D12_FILTER_MIN_MAG_MIP_POINT;
    border.AddressU=border.AddressV=border.AddressW=D3D12_TEXTURE_ADDRESS_MODE_BORDER;
    border.BorderColor=D3D12_STATIC_BORDER_COLOR_OPAQUE_WHITE;border.ComparisonFunc=D3D12_COMPARISON_FUNC_ALWAYS;border.MaxLOD=FLT_MAX;
    const D3D12_ROOT_SIGNATURE_DESC root_desc{3,parameters,1,&border,D3D12_ROOT_SIGNATURE_FLAG_NONE};
    if(SUCCEEDED(hr))hr=D3D12SerializeRootSignature(&root_desc,D3D_ROOT_SIGNATURE_VERSION_1,&signature,&errors);
    ComPtr<ID3D12RootSignature> root;
    if(SUCCEEDED(hr))hr=device->CreateRootSignature(0,signature->GetBufferPointer(),signature->GetBufferSize(),IID_PPV_ARGS(&root));
    ComPtr<ID3D12Resource> output;
    ComPtr<ID3D12DescriptorHeap> descriptors;
    const D3D12_DESCRIPTOR_HEAP_DESC heap_desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,2,D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,0};
    if(SUCCEEDED(hr))hr=device->CreateDescriptorHeap(&heap_desc,IID_PPV_ARGS(&descriptors));
    if(SUCCEEDED(hr))for(UINT mip=0;mip<2;++mip) {
        D3D12_SHADER_RESOURCE_VIEW_DESC view{};view.Format=DXGI_FORMAT_R8G8B8A8_UNORM;
        view.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;view.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;view.Texture2D.MipLevels=mip;
        auto handle=descriptors->GetCPUDescriptorHandleForHeapStart();handle.ptr+=mip*device->GetDescriptorHandleIncrementSize(heap_desc.Type);
        device->CreateShaderResourceView(nullptr,&view,handle);
    }
    D3D12_HEAP_PROPERTIES heap{};heap.Type=D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC desc{};desc.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;desc.Width=256;desc.Height=1;
    desc.DepthOrArraySize=desc.MipLevels=1;desc.SampleDesc.Count=1;desc.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;desc.Flags=D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if(SUCCEEDED(hr))hr=device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&desc,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,nullptr,IID_PPV_ARGS(&output));
    ComPtr<ID3D12Fence> fence;
    if(SUCCEEDED(hr))hr=device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&fence));
    if(SUCCEEDED(hr))hr=list->Close();
    const UINT inputs[]{0,0,0x40000000,0x40000000,0x7f800000,0,0x7fc01234,0x40400000};
    for(UINT pass=0;SUCCEEDED(hr)&&pass<2;++pass) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC pipeline{};pipeline.pRootSignature=root.Get();
        pipeline.CS=pass?D3D12_SHADER_BYTECODE{translated.data(),translated.size()}:D3D12_SHADER_BYTECODE{original->GetBufferPointer(),original->GetBufferSize()};
        ComPtr<ID3D12PipelineState> state;
        hr=device->CreateComputePipelineState(&pipeline,IID_PPV_ARGS(&state));
        if(SUCCEEDED(hr))hr=allocator->Reset();if(SUCCEEDED(hr))hr=list->Reset(allocator,state.Get());
        if(FAILED(hr))break;
        if(pass)barrier(list,output.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        list->SetComputeRootSignature(root.Get());list->SetComputeRoot32BitConstants(0,8,inputs,0);
        ID3D12DescriptorHeap* heaps[]{descriptors.Get()};list->SetDescriptorHeaps(1,heaps);
        list->SetComputeRootDescriptorTable(2,descriptors->GetGPUDescriptorHandleForHeapStart());
        list->SetComputeRootUnorderedAccessView(1,output->GetGPUVirtualAddress());list->Dispatch(1,1,1);
        barrier(list,output.Get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->CopyBufferRegion(readback,1024+pass*128,output.Get(),0,96);hr=list->Close();
        if(FAILED(hr))break;
        ID3D12CommandList* lists[]{list};queue->ExecuteCommandLists(1,lists);
        hr=queue->Signal(fence.Get(),pass+1);const HANDLE event=CreateEventW(nullptr,FALSE,FALSE,nullptr);
        if(!event){hr=HRESULT_FROM_WIN32(GetLastError());break;}
        if(SUCCEEDED(hr))hr=fence->SetEventOnCompletion(pass+1,event);
        if(SUCCEEDED(hr)&&WaitForSingleObject(event,3000)!=WAIT_OBJECT_0)hr=HRESULT_FROM_WIN32(ERROR_TIMEOUT);
        CloseHandle(event);
    }
    if(SUCCEEDED(hr)) {
        void* data=nullptr;hr=readback->Map(0,nullptr,&data);
        if(SUCCEEDED(hr)) {
            const auto* raw=reinterpret_cast<const float*>(static_cast<const BYTE*>(data)+1024);const auto* actual=raw+32;
            check(std::isnan(raw[0])&&std::isnan(raw[5])&&std::isnan(raw[12]),"untranslated native arithmetic is a reproducible negative control");
            check(actual[0]==0&&actual[1]==0&&std::isnan(actual[2])&&actual[3]==6,
                  "legacy multiplication zeroes zero products and preserves other NaNs and finite products");
            check(actual[4]==0&&actual[5]==0&&std::isnan(actual[6])&&std::abs(actual[7]-2.f/3)<0.000001f,
                  "legacy division handles zero over zero without hiding unrelated NaNs");
            check(actual[8]==3&&actual[9]==3&&std::isnan(actual[10])&&actual[11]==9,
                  "legacy MAD preserves its addend after a zero product");
            check(actual[12]==0&&actual[13]==6&&actual[14]==12,"legacy DP2/DP3/DP4 reduce the same zero-preserving products");
            check(actual[19]==0&&actual[23]==0,"native null texture reads retain zero alpha at the reference and host mip counts");
            readback->Unmap(0,nullptr);
        }
    }
    if(SUCCEEDED(hr))hr=allocator->Reset();if(SUCCEEDED(hr))hr=list->Reset(allocator,nullptr);
    if(FAILED(hr))std::cerr<<"arithmetic fixture HRESULT 0x"<<std::hex<<hr<<std::dec<<'\n';
    reflection.Reset();original.Reset();errors.Reset();signature.Reset();FreeLibrary(compiler);return SUCCEEDED(hr);
}
bool shader_vertex_ids(ID3D12Device* device,ID3D12CommandQueue* queue,ID3D12CommandAllocator* allocator,
                       ID3D12GraphicsCommandList* list,ID3D12Resource* readback,ID3D12Resource* upload) {
    struct Compiler {HMODULE value=LoadLibraryExW(L"d3dcompiler_47.dll",nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32);~Compiler(){if(value)FreeLibrary(value);}} compiler;
    const auto compile=compiler.value ? reinterpret_cast<decltype(&D3DCompile)>(GetProcAddress(compiler.value,"D3DCompile")):nullptr;
    if(!compile)return false;
    constexpr char source[]="struct V{float4 p:SV_Position;nointerpolation float r:COLOR;};"
        "V vs(float r:COLOR,uint v:SV_VertexID){uint n=(v+1)%3;float2 uv=float2((n<<1)&2,n&2);V o;o.p=float4(uv*float2(2,-2)+float2(-1,1),0,1);"
        "if(CHECK_ID && (v<5||v>7))o.p.x+=100;o.r=r;return o;} float ps(V v):SV_Target{return v.r;}";
    ComPtr<ID3DBlob> signature,ps;const D3D12_ROOT_SIGNATURE_DESC root_desc{0,nullptr,0,nullptr,D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT};
    HRESULT hr=D3D12SerializeRootSignature(&root_desc,D3D_ROOT_SIGNATURE_VERSION_1,&signature,nullptr);
    ComPtr<ID3D12RootSignature> root;ComPtr<ID3D12Resource> target;ComPtr<ID3D12DescriptorHeap> views;ComPtr<ID3D12Fence> fence;
    if(SUCCEEDED(hr))hr=device->CreateRootSignature(0,signature->GetBufferPointer(),signature->GetBufferSize(),IID_PPV_ARGS(&root));
    D3D12_HEAP_PROPERTIES heap{};heap.Type=D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC desc{};desc.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;desc.Width=32;desc.Height=16;desc.DepthOrArraySize=desc.MipLevels=1;
    desc.Format=DXGI_FORMAT_R32_FLOAT;desc.SampleDesc.Count=1;desc.Flags=D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    if(SUCCEEDED(hr))hr=device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&desc,D3D12_RESOURCE_STATE_RENDER_TARGET,nullptr,IID_PPV_ARGS(&target));
    const D3D12_DESCRIPTOR_HEAP_DESC view_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV,1,D3D12_DESCRIPTOR_HEAP_FLAG_NONE,0};
    if(SUCCEEDED(hr))hr=device->CreateDescriptorHeap(&view_desc,IID_PPV_ARGS(&views));
    if(SUCCEEDED(hr))device->CreateRenderTargetView(target.Get(),nullptr,views->GetCPUDescriptorHandleForHeapStart());
    if(SUCCEEDED(hr))hr=device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&fence));
    const FLOAT colors[]{1,1,1,.125f,.25f,.5f,.75f,1};void* mapped=nullptr;const D3D12_RANGE no_read{0,0};
    if(SUCCEEDED(hr))hr=upload->Map(0,&no_read,&mapped);
    if(SUCCEEDED(hr)){std::memcpy(mapped,colors,sizeof colors);upload->Unmap(0,nullptr);}
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};device->GetCopyableFootprints(&desc,0,1,0,&footprint,nullptr,nullptr,nullptr);
    if(SUCCEEDED(hr))hr=list->Close();UINT64 submission=0;
    for(UINT clipped=0;SUCCEEDED(hr)&&clipped<2;++clipped) {
        const D3D_SHADER_MACRO defines[]{{"CHECK_ID",clipped ? "1":"0"},{nullptr,nullptr}};
        ComPtr<ID3DBlob> vs;
        hr=compile(source,sizeof source-1,nullptr,defines,nullptr,"vs","vs_4_0",0,0,&vs,nullptr);
        if(SUCCEEDED(hr))hr=compile(source,sizeof source-1,nullptr,defines,nullptr,"ps","ps_4_0",0,0,&ps,nullptr);
        std::vector<BYTE> rewritten;
        if(SUCCEEDED(hr)){const auto* data=static_cast<const BYTE*>(vs->GetBufferPointer());rewritten.assign(data,data+vs->GetBufferSize());hr=translate_reference_shader(rewritten,nullptr);}
        std::array<float,512> expected{};
        for(UINT translated=0;SUCCEEDED(hr)&&translated<2;++translated) {
            D3D12_GRAPHICS_PIPELINE_STATE_DESC pipeline{};pipeline.pRootSignature=root.Get();
            pipeline.VS=translated ? D3D12_SHADER_BYTECODE{rewritten.data(),rewritten.size()}:D3D12_SHADER_BYTECODE{vs->GetBufferPointer(),vs->GetBufferSize()};
            pipeline.PS={ps->GetBufferPointer(),ps->GetBufferSize()};
            const D3D12_INPUT_ELEMENT_DESC input{"COLOR",0,DXGI_FORMAT_R32_FLOAT,0,0,D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA,1};pipeline.InputLayout={&input,1};
            pipeline.SampleMask=UINT_MAX;pipeline.SampleDesc.Count=1;pipeline.PrimitiveTopologyType=D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            pipeline.RasterizerState.FillMode=D3D12_FILL_MODE_SOLID;pipeline.RasterizerState.CullMode=D3D12_CULL_MODE_NONE;pipeline.RasterizerState.DepthClipEnable=TRUE;
            pipeline.BlendState.RenderTarget[0]={FALSE,FALSE,D3D12_BLEND_ONE,D3D12_BLEND_ZERO,D3D12_BLEND_OP_ADD,D3D12_BLEND_ONE,D3D12_BLEND_ZERO,D3D12_BLEND_OP_ADD,D3D12_LOGIC_OP_NOOP,D3D12_COLOR_WRITE_ENABLE_ALL};
            pipeline.NumRenderTargets=1;pipeline.RTVFormats[0]=desc.Format;
            ComPtr<ID3D12PipelineState> state;hr=device->CreateGraphicsPipelineState(&pipeline,IID_PPV_ARGS(&state));
            if(SUCCEEDED(hr))hr=allocator->Reset();if(SUCCEEDED(hr))hr=list->Reset(allocator,state.Get());if(FAILED(hr))break;
            if(submission)barrier(list,target.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_RENDER_TARGET);
            const auto view=views->GetCPUDescriptorHandleForHeapStart();const FLOAT black[4]{};list->ClearRenderTargetView(view,black,0,nullptr);list->OMSetRenderTargets(1,&view,FALSE,nullptr);
            const D3D12_VIEWPORT viewport{0,0,32,16,0,1};const D3D12_RECT scissor{0,0,32,16};list->RSSetViewports(1,&viewport);list->RSSetScissorRects(1,&scissor);
            list->SetGraphicsRootSignature(root.Get());list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            const D3D12_VERTEX_BUFFER_VIEW vertices{upload->GetGPUVirtualAddress(),sizeof colors,4};list->IASetVertexBuffers(0,1,&vertices);list->DrawInstanced(3,2,5,3);
            barrier(list,target.Get(),D3D12_RESOURCE_STATE_RENDER_TARGET,D3D12_RESOURCE_STATE_COPY_SOURCE);
            D3D12_TEXTURE_COPY_LOCATION from{},to{};from.pResource=target.Get();from.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            to.pResource=readback;to.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;to.PlacedFootprint=footprint;list->CopyTextureRegion(&to,0,0,0,&from,nullptr);
            hr=list->Close();if(FAILED(hr))break;ID3D12CommandList* lists[]{list};queue->ExecuteCommandLists(1,lists);
            hr=queue->Signal(fence.Get(),++submission);const HANDLE event=CreateEventW(nullptr,FALSE,FALSE,nullptr);
            if(!event){hr=HRESULT_FROM_WIN32(GetLastError());break;}
            if(SUCCEEDED(hr))hr=fence->SetEventOnCompletion(submission,event);
            if(SUCCEEDED(hr)&&WaitForSingleObject(event,3000)!=WAIT_OBJECT_0)hr=HRESULT_FROM_WIN32(ERROR_TIMEOUT);CloseHandle(event);
            if(FAILED(hr))break;
            const D3D12_RANGE read{0,SIZE_T(footprint.Footprint.RowPitch)*16};mapped=nullptr;hr=readback->Map(0,&read,&mapped);
            if(SUCCEEDED(hr)) {
                std::array<float,512> actual{};for(UINT y=0;y<16;++y)std::memcpy(actual.data()+y*32,static_cast<const BYTE*>(mapped)+y*footprint.Footprint.RowPitch,128);
                const D3D12_RANGE no_write{0,0};readback->Unmap(0,&no_write);
                const auto bounds=std::minmax_element(actual.begin(),actual.end());std::cerr<<"vertex-ID control clipped="<<clipped<<" translated="<<translated<<" first="<<actual[0]<<" range="<<*bounds.first<<'/'<<*bounds.second<<'\n';
                if(!translated){expected=actual;if(!clipped)check(std::all_of(actual.begin(),actual.end(),[](float value){return value==.25f;}),"native nonzero vertex/instance starts cover every control pixel");}
                else check(actual==expected,"reference vertex arithmetic preserves native modulo, finite position math and vertex-ID clipping at nonzero starts");
            }
        }
    }
    if(SUCCEEDED(hr))hr=allocator->Reset();if(SUCCEEDED(hr))hr=list->Reset(allocator,nullptr);
    if(FAILED(hr))std::cerr<<"vertex-ID control HRESULT 0x"<<std::hex<<hr<<std::dec<<'\n';return SUCCEEDED(hr);
}
bool native_resolve_rounding(ID3D12Device* device,ID3D12CommandQueue* queue,ID3D12CommandAllocator* allocator,
                             ID3D12GraphicsCommandList* list,ID3D12Resource* readback) {
    struct Compiler {HMODULE value=LoadLibraryExW(L"d3dcompiler_47.dll",nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32);~Compiler(){if(value)FreeLibrary(value);}} compiler;
    const auto compile=compiler.value ? reinterpret_cast<decltype(&D3DCompile)>(GetProcAddress(compiler.value,"D3DCompile")):nullptr;
    if(!compile)return false;
    const char source[]="float4 vs(uint id:SV_VertexID):SV_Position{float2 p=float2((id<<1)&2,id&2);return float4(p*float2(2,-2)+float2(-1,1),0,1);}float4 ps():SV_Target{return 1;}";
    ComPtr<ID3DBlob> vs,ps,serialized;HRESULT hr=compile(source,sizeof source-1,nullptr,nullptr,nullptr,"vs","vs_4_0",0,0,&vs,nullptr);
    if(SUCCEEDED(hr))hr=compile(source,sizeof source-1,nullptr,nullptr,nullptr,"ps","ps_4_0",0,0,&ps,nullptr);
    const D3D12_ROOT_SIGNATURE_DESC root_desc{0,nullptr,0,nullptr,D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT};
    if(SUCCEEDED(hr))hr=D3D12SerializeRootSignature(&root_desc,D3D_ROOT_SIGNATURE_VERSION_1,&serialized,nullptr);
    ComPtr<ID3D12RootSignature> root;ComPtr<ID3D12Fence> fence;
    if(SUCCEEDED(hr))hr=device->CreateRootSignature(0,serialized->GetBufferPointer(),serialized->GetBufferSize(),IID_PPV_ARGS(&root));
    if(SUCCEEDED(hr))hr=device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&fence));
    if(SUCCEEDED(hr))hr=list->Close();UINT64 value=0;
    for(const auto format:{DXGI_FORMAT_R8G8B8A8_UNORM,DXGI_FORMAT_R10G10B10A2_UNORM}) {
        if(FAILED(hr))break;
        ComPtr<ID3D12Resource> samples,target;ComPtr<ID3D12DescriptorHeap> views;ComPtr<ID3D12PipelineState> pipeline;
        const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC desc{};desc.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;desc.Width=32;desc.Height=16;
        desc.DepthOrArraySize=desc.MipLevels=1;desc.SampleDesc.Count=4;desc.Format=format;desc.Flags=D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        hr=device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&desc,D3D12_RESOURCE_STATE_RENDER_TARGET,nullptr,IID_PPV_ARGS(&samples));
        desc.SampleDesc.Count=1;desc.Flags=D3D12_RESOURCE_FLAG_NONE;
        if(SUCCEEDED(hr))hr=device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&desc,D3D12_RESOURCE_STATE_RESOLVE_DEST,nullptr,IID_PPV_ARGS(&target));
        const D3D12_DESCRIPTOR_HEAP_DESC view_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV,1,D3D12_DESCRIPTOR_HEAP_FLAG_NONE,0};
        if(SUCCEEDED(hr))hr=device->CreateDescriptorHeap(&view_desc,IID_PPV_ARGS(&views));
        if(SUCCEEDED(hr))device->CreateRenderTargetView(samples.Get(),nullptr,views->GetCPUDescriptorHandleForHeapStart());
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pso{};pso.pRootSignature=root.Get();pso.VS={vs->GetBufferPointer(),vs->GetBufferSize()};pso.PS={ps->GetBufferPointer(),ps->GetBufferSize()};
        pso.SampleMask=0xc;pso.SampleDesc.Count=4;pso.PrimitiveTopologyType=D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;pso.NumRenderTargets=1;pso.RTVFormats[0]=format;
        pso.RasterizerState.FillMode=D3D12_FILL_MODE_SOLID;pso.RasterizerState.CullMode=D3D12_CULL_MODE_NONE;pso.RasterizerState.DepthClipEnable=TRUE;
        pso.BlendState.RenderTarget[0]={FALSE,FALSE,D3D12_BLEND_ONE,D3D12_BLEND_ZERO,D3D12_BLEND_OP_ADD,D3D12_BLEND_ONE,D3D12_BLEND_ZERO,D3D12_BLEND_OP_ADD,D3D12_LOGIC_OP_NOOP,D3D12_COLOR_WRITE_ENABLE_ALL};
        if(SUCCEEDED(hr))hr=device->CreateGraphicsPipelineState(&pso,IID_PPV_ARGS(&pipeline));
        if(SUCCEEDED(hr))hr=allocator->Reset();if(SUCCEEDED(hr))hr=list->Reset(allocator,pipeline.Get());if(FAILED(hr))break;
        const auto view=views->GetCPUDescriptorHandleForHeapStart();const FLOAT black[4]{};list->ClearRenderTargetView(view,black,0,nullptr);list->OMSetRenderTargets(1,&view,FALSE,nullptr);
        const D3D12_VIEWPORT viewport{0,0,32,16,0,1};const D3D12_RECT scissor{0,0,32,16};list->RSSetViewports(1,&viewport);list->RSSetScissorRects(1,&scissor);
        list->SetGraphicsRootSignature(root.Get());list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);list->DrawInstanced(3,1,0,0);
        barrier(list,samples.Get(),D3D12_RESOURCE_STATE_RENDER_TARGET,D3D12_RESOURCE_STATE_RESOLVE_SOURCE);list->ResolveSubresource(target.Get(),0,samples.Get(),0,format);
        barrier(list,target.Get(),D3D12_RESOURCE_STATE_RESOLVE_DEST,D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};device->GetCopyableFootprints(&desc,0,1,0,&footprint,nullptr,nullptr,nullptr);
        D3D12_TEXTURE_COPY_LOCATION from{},to{};from.pResource=target.Get();from.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        to.pResource=readback;to.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;to.PlacedFootprint=footprint;list->CopyTextureRegion(&to,0,0,0,&from,nullptr);
        hr=list->Close();if(FAILED(hr))break;ID3D12CommandList* lists[]{list};queue->ExecuteCommandLists(1,lists);
        hr=queue->Signal(fence.Get(),++value);const HANDLE event=CreateEventW(nullptr,FALSE,FALSE,nullptr);if(!event){hr=HRESULT_FROM_WIN32(GetLastError());break;}
        if(SUCCEEDED(hr))hr=fence->SetEventOnCompletion(value,event);if(SUCCEEDED(hr)&&WaitForSingleObject(event,3000)!=WAIT_OBJECT_0)hr=HRESULT_FROM_WIN32(ERROR_TIMEOUT);CloseHandle(event);
        void* mapped=nullptr;const D3D12_RANGE read{0,SIZE_T(footprint.Footprint.RowPitch)*16};if(SUCCEEDED(hr))hr=readback->Map(0,&read,&mapped);
        if(SUCCEEDED(hr)) {
            UINT pixel=0;std::memcpy(&pixel,mapped,4);bool uniform=true;for(UINT y=0;y<16;++y)for(UINT x=0;x<32;++x){UINT actual=0;std::memcpy(&actual,static_cast<BYTE*>(mapped)+y*footprint.Footprint.RowPitch+x*4,4);uniform=uniform && actual==pixel;}
            const D3D12_RANGE no_write{0,0};readback->Unmap(0,&no_write);
            const UINT low=format==DXGI_FORMAT_R8G8B8A8_UNORM ? 0x7f7f7f7f:511u|(511u<<10)|(511u<<20)|(1u<<30);
            const UINT high=format==DXGI_FORMAT_R8G8B8A8_UNORM ? 0x80808080:512u|(512u<<10)|(512u<<20)|(2u<<30);
            std::cerr<<"native resolve control format="<<format<<" pixel=0x"<<std::hex<<pixel<<std::dec<<'\n';
            check(uniform && (pixel==low || pixel==high),"native resolve exposes a uniform UNORM half-step result without HLE or shader translation");
        }
    }
    if(SUCCEEDED(hr))hr=allocator->Reset();if(SUCCEEDED(hr))hr=list->Reset(allocator,nullptr);return SUCCEEDED(hr);
}
struct LinearTextureFixture { bool fail_writeback = false, fail_upload=false; UINT uploads=0,publications=0,width=8,height=4; std::vector<UINT32> offsets; };
HRESULT linear_texture_offsets(void* opaque,const UINT32** offsets,std::size_t* count) {
    auto& fixture=*static_cast<LinearTextureFixture*>(opaque);
    *offsets=fixture.offsets.data();*count=fixture.offsets.size();return fixture.offsets.empty() ? S_FALSE:S_OK;
}
HRESULT linear_texture_copy(void* opaque, bool into_tiled, void* linear, void* canonical, UINT subresource, UINT pitch, UINT slice,const TitleGpuClearState*) {
    if (!opaque || !linear || !canonical || subresource >= 3) return E_INVALIDARG;
    auto* fixture = static_cast<LinearTextureFixture*>(opaque);
    if(into_tiled)++fixture->publications;else ++fixture->uploads;
    if(!into_tiled && fixture->fail_upload)return E_FAIL;
    if (into_tiled && fixture->fail_writeback && subresource == 1) return E_FAIL;
    UINT offset = 0;
    for (UINT mip = 0; mip < subresource; ++mip) offset += (std::max)(1u, fixture->width >> mip) * (std::max)(1u, fixture->height >> mip) * 4;
    const UINT row_bytes = (std::max)(1u, fixture->width >> subresource) * 4, rows = (std::max)(1u, fixture->height >> subresource);
    if (pitch < row_bytes || UINT64(pitch) * rows > slice) return E_INVALIDARG;
    if(!subresource && !fixture->offsets.empty()) {
        if(fixture->offsets.size()!=SIZE_T(fixture->width)*rows)return E_INVALIDARG;
        for(UINT y=0;y<rows;++y)for(UINT x=0;x<fixture->width;++x) {
            auto* a=static_cast<BYTE*>(canonical)+fixture->offsets[y*fixture->width+x];
            auto* b=static_cast<BYTE*>(linear)+y*pitch+x*4;
            std::memcpy(into_tiled ? a:b,into_tiled ? b:a,4);
        }
        return S_OK;
    }
    for (UINT row = 0; row < rows; ++row) {
        auto* a = static_cast<unsigned char*>(canonical) + offset + row * row_bytes;
        auto* b = static_cast<unsigned char*>(linear) + row * pitch;
        std::memcpy(into_tiled ? a : b, into_tiled ? b : a, row_bytes);
    }
    return S_OK;
}
HRESULT linear_sample_copy(void*, bool into, void* linear, void* canonical, UINT subresource, UINT pitch, UINT slice,const TitleGpuClearState*) {
    if (!linear || !canonical || subresource || pitch < 512 || UINT64(pitch) * 16 > slice) return E_INVALIDARG;
    for (UINT y = 0; y < 16; ++y) {
        auto* a = static_cast<unsigned char*>(canonical) + y * 512;
        auto* b = static_cast<unsigned char*>(linear) + y * pitch;
        std::memcpy(into ? a : b, into ? b : a, 512);
    }
    return S_OK;
}
}
int large_buffer_ingress(ID3D12Device* device) {
    // Exact byte count and 16-byte placement from the slow FH2 raw SRV; independently generated contents.
    constexpr SIZE_T bytes=62128404,timestamp_offset=(bytes+255)&~SIZE_T(255);
    constexpr UINT64 attributes=0x04034000; // Ordinary DDR exercises the fallback when graphics page tracking is unavailable.
    const auto allocate=reinterpret_cast<void*(WINAPI*)(SIZE_T,UINT64)>(resolve_kernelx({"kernelx.dll","XMemAllocDefault",0}));
    const auto release=reinterpret_cast<void(WINAPI*)(void*,UINT64)>(resolve_kernelx({"kernelx.dll","XMemFreeDefault",0}));
    auto* allocation=static_cast<BYTE*>(allocate(bytes+32,attributes));if(!allocation)return 1;
    std::memset(allocation,0x5a,bytes+32);auto* canonical=allocation+16;
    for(SIZE_T i=0;i<bytes;++i)canonical[i]=BYTE(i*17+i/4096);
    TitleGpuResource input;ComPtr<ID3D12CommandQueue> queue;ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;ComPtr<ID3D12Fence> fence;ComPtr<ID3D12QueryHeap> query;ComPtr<ID3D12Resource> output;
    D3D12_COMMAND_QUEUE_DESC queue_desc{};D3D12_HEAP_PROPERTIES heap{};heap.Type=D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC desc{};desc.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;desc.Width=timestamp_offset+16;
    desc.Height=desc.DepthOrArraySize=desc.MipLevels=1;desc.SampleDesc.Count=1;desc.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    const D3D12_QUERY_HEAP_DESC query_desc{D3D12_QUERY_HEAP_TYPE_TIMESTAMP,2,0};
    if(acquire_title_gpu_buffer(canonical,bytes,device,input,D3D12_RESOURCE_FLAG_NONE,true)!=S_OK ||
        FAILED(device->CreateCommandQueue(&queue_desc,IID_PPV_ARGS(&queue))) ||
        FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(&allocator))) ||
        FAILED(device->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,allocator.Get(),nullptr,IID_PPV_ARGS(&list))) ||
        FAILED(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&fence))) ||
        FAILED(device->CreateQueryHeap(&query_desc,IID_PPV_ARGS(&query))) ||
        FAILED(device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&desc,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&output))))return 1;
    check(!input.composite,"large borrowed DDR input exercises byte proofs rather than graphics page tracking");
    UINT64 frequency=0;if(FAILED(queue->GetTimestampFrequency(&frequency)) || !frequency)return 1;
    const auto thread_cpu=[] {
        FILETIME created{},exited{},kernel{},user{};
        if(!GetThreadTimes(GetCurrentThread(),&created,&exited,&kernel,&user))return UINT64{0};
        return (UINT64(kernel.dwHighDateTime)<<32)+kernel.dwLowDateTime+(UINT64(user.dwHighDateTime)<<32)+user.dwLowDateTime;
    };
    const auto ms=[](auto start){return std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count();};
    for(UINT pass=0;pass<9;++pass) {
        if(pass && (FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(),nullptr))))return 1;
        if(pass==4){canonical[17]^=0x7f;canonical[bytes/2]^=0x3f;canonical[bytes-1]^=0xff;}
        const bool cache=pass!=6,reused=pass==1 || pass==2 || pass==3 || pass==5 || pass==8;
        const auto started=std::chrono::steady_clock::now();const auto cpu_start=thread_cpu();UINT64 uploaded=UINT64_MAX,cpu_cycles=0,cpu_cycle_end=0;
        if(!QueryThreadCycleTime(GetCurrentThread(),&cpu_cycles))return 1;
        list->EndQuery(query.Get(),D3D12_QUERY_TYPE_TIMESTAMP,0);
        if(begin_title_gpu_buffer(input,list.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,true,queue.Get(),cache,&uploaded)!=S_OK)return 1;
        list->CopyBufferRegion(output.Get(),0,input.resource,0,bytes);
        if(end_title_gpu_buffer(input,list.Get())!=S_OK)return 1;
        list->EndQuery(query.Get(),D3D12_QUERY_TYPE_TIMESTAMP,1);
        list->ResolveQueryData(query.Get(),D3D12_QUERY_TYPE_TIMESTAMP,0,2,output.Get(),timestamp_offset);
        std::shared_ptr<void> lease;TitleGpuResource* resources[]{&input};
        if(FAILED(list->Close()) || prepare_title_gpu_submission(resources,lease)!=S_OK)return 1;
        const double producer_ms=ms(started),cpu_ms=double(thread_cpu()-cpu_start)/10000;
        if(!QueryThreadCycleTime(GetCurrentThread(),&cpu_cycle_end))return 1;
        ID3D12CommandList* commands[]{list.Get()};queue->ExecuteCommandLists(1,commands);
        if(FAILED(queue->Signal(fence.Get(),pass+1)) || publish_title_gpu_submission(lease,queue.Get(),fence.Get(),pass+1)!=S_OK)return 1;
        HANDLE event=CreateEventW(nullptr,FALSE,FALSE,nullptr);if(!event || FAILED(fence->SetEventOnCompletion(pass+1,event)))return 1;
        const auto waiting=std::chrono::steady_clock::now();const auto done=WaitForSingleObject(event,5000);const double wait_ms=ms(waiting);CloseHandle(event);
        if(done!=WAIT_OBJECT_0)return 1;
        const double wall_ms=ms(started);void* mapped=nullptr;const D3D12_RANGE range{0,timestamp_offset+16};
        if(FAILED(output->Map(0,&range,&mapped)))return 1;
        const bool exact=!std::memcmp(mapped,canonical,bytes);UINT64 ticks[2];std::memcpy(ticks,static_cast<BYTE*>(mapped)+timestamp_offset,16);
        const D3D12_RANGE no_write{0,0};output->Unmap(0,&no_write);lease.reset();
        check(exact && ticks[1]>=ticks[0],"large input preserves every native GPU byte, including CPU edits near both ends and the middle");
        check(uploaded==(reused ? 0:bytes),"large byte proof reuses unchanged input; raw CPU writes and disabled caching force complete uploads");
        std::cout<<"large-buffer pass="<<pass<<" uploaded="<<uploaded<<" producer_ms="<<producer_ms<<" cpu_ms="<<cpu_ms<<" cpu_cycles="<<cpu_cycle_end-cpu_cycles
            <<" gpu_submission_ms="<<double(ticks[1]-ticks[0])*1000/double(frequency)<<" fence_wait_ms="<<wait_ms<<" wall_ms="<<wall_ms<<" exact="<<exact<<'\n';
    }
    check(std::all_of(allocation,allocation+16,[](BYTE b){return b==0x5a;}) &&
        std::all_of(canonical+bytes,canonical+bytes+16,[](BYTE b){return b==0x5a;}),"large input preserves placement guards");
    if(release_title_gpu_resource(input,fence.Get(),9)!=S_OK)return 1;
    release(allocation,attributes);
    {
        // Capture 19 places this SRV in graphics XMem, read through queued leases. The retained guard's page
        // generation proves an unchanged native image; represented writes still pay one comparison or upload.
        constexpr UINT64 graphics_attributes=0x64804000;
        auto* storage=static_cast<BYTE*>(allocate(bytes+32,graphics_attributes));if(!storage)return 1;
        std::memset(storage,0x5a,bytes+32);auto* guarded=storage+16;
        for(SIZE_T i=0;i<bytes;++i)guarded[i]=BYTE(i*13+i/4096);
        TitleGpuResource srv;
        if(acquire_title_gpu_buffer(guarded,bytes,device,srv,D3D12_RESOURCE_FLAG_NONE,true)!=S_OK)return 1;
        check(srv.composite,"graphics XMem input exercises queued guard proofs");
        const auto owner=std::make_shared<int>(19);const TitleGpuQueuedAccess access[]{ {&srv,false} };
        double compare_ms=0,guarded_ms=0;UINT guarded_passes=0;
        TitleGpuBufferToken token;
        for(UINT pass=0;pass<10;++pass) {
            if(FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(),nullptr)))return 1;
            if(pass==3)guarded[bytes/2]^=0x3f; // A title write faults on the guard kept after the last lease.
            if(pass==5)storage[8]=0x77; // Allocator metadata on the shared first page: compare once, no upload.
            if(pass==7) { // Host I/O preparation, then a write the guard no longer faults on.
                if(prepare_title_cpu_access(guarded+12288,64,true)!=S_OK)return 1;
                guarded[12300]^=0x55;
            }
            if(pass)check(token.unchanged()==(pass!=3 && pass!=5 && pass!=7 && pass!=9),
                "only a leased read with unchanged pages retains its batch token");
            // A synchronous read between queued packets must neither replace the guard nor borrow its lease.
            std::shared_ptr<void> reservation;
            if(pass!=8 && reserve_title_gpu_access(access,owner,[](void*){},nullptr,reservation)!=S_OK)return 1;
            UINT64 uploaded=UINT64_MAX,cycles=0,cycle_end=0;const auto started=std::chrono::steady_clock::now();
            if(!QueryThreadCycleTime(GetCurrentThread(),&cycles))return 1;
            if(begin_title_gpu_buffer(srv,list.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,true,queue.Get(),true,&uploaded,&token)!=S_OK)return 1;
            if(pass==8)check(!token.unchanged(),"idle page protection does not grant an open batch");
            else check(token.unchanged() && token.fault_seq,"sealed DDR reads can stay open across draws with a live generation");
            const double begin_ms=ms(started);if(!QueryThreadCycleTime(GetCurrentThread(),&cycle_end))return 1;
            list->CopyBufferRegion(output.Get(),0,srv.resource,0,bytes);
            if(end_title_gpu_buffer(srv,list.Get())!=S_OK)return 1;
            std::shared_ptr<void> lease;TitleGpuResource* resources[]{&srv};const UINT64 value=10+pass;
            if(FAILED(list->Close()) || prepare_title_gpu_submission(resources,lease)!=S_OK)return 1;
            ID3D12CommandList* commands[]{list.Get()};queue->ExecuteCommandLists(1,commands);
            if(FAILED(queue->Signal(fence.Get(),value)) || publish_title_gpu_submission(lease,queue.Get(),fence.Get(),value)!=S_OK)return 1;
            reservation.reset(); // The packet hands CPU exclusion to its fenced interval, as the worker does.
            HANDLE event=CreateEventW(nullptr,FALSE,FALSE,nullptr);if(!event || FAILED(fence->SetEventOnCompletion(value,event)))return 1;
            const auto done=WaitForSingleObject(event,5000);CloseHandle(event);if(done!=WAIT_OBJECT_0)return 1;
            void* mapped=nullptr;const D3D12_RANGE range{0,bytes};if(FAILED(output->Map(0,&range,&mapped)))return 1;
            const bool exact=!std::memcmp(mapped,guarded,bytes);const D3D12_RANGE no_write{0,0};output->Unmap(0,&no_write);lease.reset();
            const bool upload=pass==0 || pass==3 || pass==7;
            check(exact,"guarded large input preserves every native GPU byte across title, neighbour and host writes");
            check(uploaded==(upload ? bytes:0),"the guard proof reuses unchanged input; writes inside it upload exact bytes");
            if(pass==5)compare_ms=begin_ms;else if(!upload){guarded_ms+=begin_ms;++guarded_passes;}
            // Thread cycles exclude preemption by concurrent work; a 62 MB comparison costs tens of millions.
            std::cout<<"guarded-buffer pass="<<pass<<" uploaded="<<uploaded<<" begin_ms="<<begin_ms<<" cpu_cycles="<<cycle_end-cycles<<" exact="<<exact<<'\n';
        }
        std::cout<<"guarded-buffer compare_ms="<<compare_ms<<" guarded_mean_ms="<<guarded_ms/guarded_passes<<'\n';
        check(std::all_of(storage,storage+8,[](BYTE b){return b==0x5a;}) && storage[8]==0x77 &&
            std::all_of(guarded+bytes,guarded+bytes+16,[](BYTE b){return b==0x5a;}),"guarded input preserves neighbouring bytes");
        if(release_title_gpu_resource(srv,fence.Get(),19)!=S_OK)return 1;
        check(!token.unchanged(),"detaching the guard invalidates the last open-buffer token");
        release(storage,graphics_attributes);
    }
    forget_title_gpu_pools(device);return failures ? 1:0;
}
int main(int argc, char** argv) {
    std::cout<<std::unitbuf;
    forget_title_gpu_pools(nullptr); // An absent device keeps the existing no-op cleanup contract.
    wchar_t debug_value[2]{};
    if(GetEnvironmentVariableW(L"XONE_ERA_D3D12_DEBUG",debug_value,2)==1 && debug_value[0]==L'1') {
        ComPtr<ID3D12Debug> debug;
        if(SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug))))debug->EnableDebugLayer();
    }
    const bool warp = argc >= 2 && std::strcmp(argv[1], "warp") == 0;
    const bool bgra_only = argc == 5 && std::strcmp(argv[4],"--bgra") == 0;
    const bool original_xg = argc == 4 || bgra_only;
    if (original_xg) {
        HRESULT hr = bind_d3d11x_abi(std::filesystem::path(argv[2]).wstring());
        if (SUCCEEDED(hr)) hr = bind_xg_module(std::filesystem::path(argv[3]).wstring());
        if (SUCCEEDED(hr)) hr = initialize_xg_module();
        if (FAILED(hr)) return 1;
    }
    ComPtr<IDXGIAdapter> adapter;
    if (warp) {
        ComPtr<IDXGIFactory4> factory;
        if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))) ||
            FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter)))) return 1;
    }
    ComPtr<ID3D12Device> device;
    const HRESULT created = D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device));
    if (FAILED(created)) { std::cout << "D3D12 backend unavailable\n"; return warp ? 1 : 77; }
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter1> actual;
    DXGI_ADAPTER_DESC1 adapter_desc{};
    if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))) ||
        FAILED(factory->EnumAdapterByLuid(device->GetAdapterLuid(), IID_PPV_ARGS(&actual))) ||
        FAILED(actual->GetDesc1(&adapter_desc))) return 1;
    const bool software = (adapter_desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0;
    std::wcout << L"adapter=" << adapter_desc.Description << L" software=" << software << L'\n';
    if (!warp && software) return 77;
    if(argc>=2 && std::strcmp(argv[argc-1],"--large-buffer-ingress")==0)return large_buffer_ingress(device.Get());
    check(!warp || software, "WARP evidence comes from a software adapter");
    using Allocate = void* (WINAPI*)(SIZE_T, ULONGLONG);
    using Release = void (WINAPI*)(void*, ULONGLONG);
    const auto allocate = reinterpret_cast<Allocate>(resolve_kernelx({"kernelx.dll", "XMemAllocDefault", 0}));
    const auto release = reinterpret_cast<Release>(resolve_kernelx({"kernelx.dll", "XMemFreeDefault", 0}));
    if (!allocate || !release) return 1;
    struct MemoryStatus {
        DWORD length = 64, reserved = 0;
        UINT64 total = 0, available = 0, legacy_used = 0, legacy_peak = 0, legacy_available = 0, used = 0, title_available = 0;
    };
    static_assert(sizeof(MemoryStatus) == 64);
    const auto memory_status = reinterpret_cast<BOOL (WINAPI*)(MemoryStatus*)>(resolve_kernelx({"kernelx.dll", "TitleMemoryStatus", 0}));
    if (!memory_status) return 1;
    const auto status = [&] {
        MemoryStatus result;
        check(memory_status(&result) && GetLastError() == ERROR_SUCCESS, "64-byte title memory status succeeds");
        MEMORYSTATUSEX host{}; host.dwLength = sizeof host;
        check(GlobalMemoryStatusEx(&host) && result.total == (std::min)(UINT64{0x140000000}, host.ullTotalPhys) &&
            result.available <= result.total - result.used && result.available == result.title_available &&
            !result.reserved && !result.legacy_used && !result.legacy_peak && !result.legacy_available,
            "old ABI exposes bounded budget and usage with inactive legacy fields");
        return result;
    };
    MemoryStatus bad_length; bad_length.length = 80;
    check(!memory_status(nullptr) && GetLastError() == ERROR_INVALID_PARAMETER &&
        !memory_status(&bad_length) && GetLastError() == ERROR_INVALID_PARAMETER && bad_length.length == 80,
        "null and modern memory status ABI rejected without output");
    const UINT64 initial_used = status().used;
    const auto va = reinterpret_cast<decltype(&VirtualAlloc)>(resolve_kernelx({"kernelx.dll", "VirtualAlloc", 0}));
    const auto vf = reinterpret_cast<decltype(&VirtualFree)>(resolve_kernelx({"kernelx.dll", "VirtualFree", 0}));
    {
        constexpr UINT64 shadow_attributes=0x64804000ull; // Existing graphics-buffer storage attributes.
        auto* shadow=allocate_title_gpu_input_storage(65536,shadow_attributes);
        if(!shadow)return 1;
        check(status().used==initial_used && va(shadow,65536,0x30001000,PAGE_READWRITE)==shadow && status().used==initial_used,
            "adapter input storage and idempotent recommit leave the guest title quota unchanged");
        check(!vf(shadow,65536,MEM_DECOMMIT) && GetLastError()==ERROR_BUSY && status().used==initial_used,
            "private XMem input storage preserves the existing decommit refusal without changing guest accounting");
        TitleGpuResource pinned;
        if(acquire_title_gpu_buffer(shadow,65536,device.Get(),pinned,D3D12_RESOURCE_FLAG_NONE,true)!=S_OK)return 1;
        release(shadow,shadow_attributes);
        MEMORY_BASIC_INFORMATION retained{};VirtualQuery(shadow,&retained,sizeof retained);
        check(retained.State==MEM_COMMIT && status().used==initial_used,
            "a retained input pin defers host storage release while guest memory accounting stays unchanged");
        ComPtr<ID3D12Fence> done;
        if(FAILED(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&done))) || release_title_gpu_resource(pinned,done.Get(),0)!=S_OK)return 1;
        VirtualQuery(shadow,&retained,sizeof retained);
        const bool released=retained.State==MEM_FREE && status().used==initial_used;
        check(released,
            "the last private input pin frees real backing without subtracting any guest allocation");
        if(!released)return 1; // Later budget tests require a valid accounting baseline.
    }
    auto* cpu = static_cast<unsigned char*>(va(nullptr, 65536, MEM_RESERVE, PAGE_READWRITE));
    if (!cpu) return 1;
    check(status().used == initial_used, "virtual reservation costs no physical budget");
    check(va(cpu + 1, 4096, MEM_COMMIT, PAGE_READWRITE) == cpu && status().used == initial_used + 8192,
        "unaligned CPU commit accounts actual pages");
    cpu[0] = 0x42;
    check(va(cpu, 12288, MEM_COMMIT, PAGE_READWRITE) == cpu && cpu[0] == 0x42 && status().used == initial_used + 12288,
        "overlapping CPU recommit counts new pages only and preserves bytes");
    check(!va(cpu, 4096, MEM_COMMIT, 0xffffffff) && status().used == initial_used + 12288 && cpu[0] == 0x42,
        "host commit failure preserves budget and existing bytes");
    check(vf(cpu + 1, 4096, MEM_DECOMMIT) && status().used == initial_used + 4096,
        "partial CPU decommit subtracts rounded committed pages");
    check(vf(cpu, 8192, MEM_DECOMMIT) && status().used == initial_used + 4096,
        "repeated decommit cannot subtract twice");
    check(va(cpu, 4096, MEM_COMMIT, PAGE_READWRITE) == cpu && !cpu[0] && status().used == initial_used + 8192,
        "CPU recommit restores zeroed pages and budget");
    check(vf(cpu, 0, MEM_DECOMMIT) && status().used == initial_used && vf(cpu, 0, MEM_RELEASE),
        "zero-size decommit and release restore physical budget");
    auto* combined = va(nullptr, 1, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    check(combined && status().used == initial_used + 4096 && vf(combined, 0, MEM_RELEASE) && status().used == initial_used,
        "combined CPU reserve/commit/release accounts page rounding");
    auto* address_probe=static_cast<unsigned char*>(VirtualAlloc(nullptr,65536,MEM_RESERVE,PAGE_NOACCESS));
    if(!address_probe) return 1;
    VirtualFree(address_probe,0,MEM_RELEASE);
    auto* fixed_cpu=va(address_probe+4096,1,MEM_RESERVE|MEM_COMMIT,PAGE_READWRITE);
    MEMORY_BASIC_INFORMATION fixed_info{};
    check(fixed_cpu && VirtualQuery(fixed_cpu,&fixed_info,sizeof fixed_info) && fixed_info.State==MEM_COMMIT &&
        status().used==initial_used+fixed_info.RegionSize,"fixed unaligned combined allocation charges every page committed by the host");
    if(fixed_cpu) check(vf(fixed_cpu,0,MEM_RELEASE) && status().used==initial_used,"fixed CPU allocation returns its full commitment");
    constexpr SIZE_T over_budget = 0x140010000ull;
    check(!allocate(over_budget, 0) && GetLastError() == ERROR_NOT_ENOUGH_MEMORY && status().used == initial_used,
        "XMem rejects over-budget commitments transactionally");
    check(!va(nullptr, over_budget, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE) &&
        GetLastError() == ERROR_NOT_ENOUGH_MEMORY && status().used == initial_used,
        "ordinary VirtualAlloc rejects over-budget commitment before host allocation");
    auto* huge = va(nullptr, over_budget, 0x30002000, PAGE_READWRITE);
    if (!huge) return 1;
    check(status().used == initial_used && !va(huge, over_budget, 0x30001000, 0x10004) &&
        GetLastError() == ERROR_NOT_ENOUGH_MEMORY && status().used == initial_used && vf(huge, 0, MEM_RELEASE),
        "graphics reservation exceeds budget but physical commit is refused transactionally");
    constexpr ULONGLONG attributes = 0x64034000;
    auto* memory = static_cast<unsigned char*>(allocate(0x129003, attributes));
    check(memory != nullptr, "observed XMem attributes allocate real CPU backing");
    if (!memory) return 1;
    check(status().used == initial_used + 0x130000, "XMem charges its actual 64-KiB backing");
    check(!allocate(SIZE_T(status().total - status().used + 1), 0) && GetLastError() == ERROR_NOT_ENOUGH_MEMORY &&
        status().used == initial_used + 0x130000, "remaining title budget includes existing CPU/GPU commitments");
    check((reinterpret_cast<std::uintptr_t>(memory) & 65535) == 0 &&
              reinterpret_cast<std::uintptr_t>(memory) >= 0x100000000ull &&
              reinterpret_cast<std::uintptr_t>(memory) < 0x10000000000ull, "graphics alignment and virtual range");
    check(memory[0] == 0 && memory[0x129002] == 0, "new memory is zero initialized");
    auto* unspecified=static_cast<unsigned char*>(allocate(1,attributes | 0x1EE00000000ull | (1ull<<63)));
    check(unspecified && *unspecified==0,"original XMem masks unspecified upper bits in caller attributes");
    if(unspecified)release(unspecified,attributes | (1ull<<63));
    check(!allocate(1, 7ull << 29) && GetLastError() == ERROR_NOT_SUPPORTED, "physical pages remain unsupported");
    std::memset(memory, 0x39, 64);
    TitleGpuResource pin;
    HRESULT hr = acquire_title_gpu_buffer(memory, 64, device.Get(), pin);
    std::cout << (warp ? "WARP" : "hardware") << " shared heap hr=0x" << std::hex << hr << std::dec << '\n';
    check(SUCCEEDED(hr), "CPU allocation binds to a D3D12 heap without a shadow copy");
    if (FAILED(hr)) { release(memory, attributes); return 1; }
    TitleGpuResource second;
    check(release_title_gpu_resource(pin, nullptr, 0) == E_INVALIDARG && pin.resource,
          "missing completion fence cannot release a pin");
    check(FAILED(acquire_title_gpu_buffer(memory, 64, device.Get(), second)), "concurrent GPU acquisition refused");
    check(FAILED(acquire_title_gpu_buffer(memory + 0x130000, 1, device.Get(), second)), "out-of-range binding refused");
    ComPtr<ID3D12CommandQueue> queue;
    D3D12_COMMAND_QUEUE_DESC q{};
    q.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    hr = device->CreateCommandQueue(&q, IID_PPV_ARGS(&queue));
    if (SUCCEEDED(hr)) hr = device->CreateCommandAllocator(q.Type, IID_PPV_ARGS(&allocator));
    if (SUCCEEDED(hr)) hr = device->CreateCommandList(0, q.Type, allocator.Get(), nullptr, IID_PPV_ARGS(&list));
    if (SUCCEEDED(hr)) hr = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
    check(SUCCEEDED(hr), "GPU copy and fence objects created");
    if (FAILED(hr)) return 1;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = 65536; desc.Height = 1; desc.DepthOrArraySize = 1; desc.MipLevels = 1;
    desc.SampleDesc.Count = 1; desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    ComPtr<ID3D12Resource> readback, upload;
    hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
                                        nullptr, IID_PPV_ARGS(&readback));
    heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    if (SUCCEEDED(hr)) hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&upload));
    check(SUCCEEDED(hr), "bounded copy fixtures created");
    if(SUCCEEDED(hr))check(shader_arithmetic(device.Get(),queue.Get(),allocator.Get(),list.Get(),readback.Get()),
                           "reference arithmetic executes through real native compute pipelines");
    if (FAILED(hr)) return 1;
    const bool vertex_control=shader_vertex_ids(device.Get(),queue.Get(),allocator.Get(),list.Get(),readback.Get(),upload.Get());
    check(vertex_control,"native and reference vertex-ID controls complete on the real GPU");if(!vertex_control)return 1;
    const bool resolve_control=native_resolve_rounding(device.Get(),queue.Get(),allocator.Get(),list.Get(),readback.Get());
    check(resolve_control,"native resolve rounding control completes on the selected GPU");if(!resolve_control)return 1;
    void* mapped = nullptr;
    hr = upload->Map(0, nullptr, &mapped);
    if (FAILED(hr)) return 1;
    std::memset(mapped, 0xA7, 64);
    upload->Unmap(0, nullptr);
    // CPU writes precede GPU execution; both copies use the same allocation.
    barrier(list.Get(), pin.resource, pin.initial_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->CopyBufferRegion(readback.Get(), 0, pin.resource, pin.offset, 64);
    barrier(list.Get(), pin.resource, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
    list->CopyBufferRegion(pin.resource, pin.offset, upload.Get(), 0, 64);
    barrier(list.Get(), pin.resource, D3D12_RESOURCE_STATE_COPY_DEST, pin.initial_state);
    if (FAILED(list->Close())) return 1;
    ID3D12CommandList* lists[]{list.Get()};
    queue->ExecuteCommandLists(1, lists);
    check(release_title_gpu_resource(pin, fence.Get(), 1) == E_PENDING && pin.resource,
          "unsignaled fence preserves the memory pin");
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!event) return 1;
    hr = queue->Signal(fence.Get(), 1);
    if (SUCCEEDED(hr)) hr = fence->SetEventOnCompletion(1, event);
    const bool complete = SUCCEEDED(hr) && WaitForSingleObject(event, 3000) == WAIT_OBJECT_0;
    CloseHandle(event);
    check(complete, "GPU copy completes within the deadline");
    if (!complete) return 1;
    check(release_title_gpu_resource(pin, fence.Get(), 1) == S_OK && !pin.resource, "completed GPU pin releases");
    check(acquire_title_gpu_buffer(memory, 64, device.Get(), second, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) == DXGI_ERROR_UNSUPPORTED && !second.resource,
          "cached read/copy resource cannot silently become a UAV alias");
    check(memory[0] == 0xA7 && memory[63] == 0xA7, "GPU writes are visible in the original CPU allocation");
    hr = readback->Map(0, nullptr, &mapped);
    check(SUCCEEDED(hr) && static_cast<unsigned char*>(mapped)[0] == 0x39 &&
          static_cast<unsigned char*>(mapped)[63] == 0x39, "GPU read observes CPU data");
    if (SUCCEEDED(hr)) readback->Unmap(0, nullptr);
    check(acquire_title_gpu_buffer(memory + 16, 32, device.Get(), pin) == S_OK && pin.offset == 16,
          "subranges share the allocation and retain their offset");
    release(memory, attributes);
    MEMORY_BASIC_INFORMATION info{};
    VirtualQuery(memory, &info, sizeof info);
    check(info.State == MEM_COMMIT, "free defers while GPU pin exists");
    check(status().used == initial_used + 0x130000, "retiring allocation remains charged until last pin");
    check(FAILED(acquire_title_gpu_buffer(memory, 1, device.Get(), second)), "retiring allocation cannot be rebound");
    check(release_title_gpu_resource(pin, fence.Get(), 2) == E_PENDING, "deferred free waits for the fence");
    check(SUCCEEDED(fence->Signal(2)), "fixture completion signaled");
    check(release_title_gpu_resource(pin, fence.Get(), 2) == S_OK, "deferred free completes after fence");
    VirtualQuery(memory, &info, sizeof info);
    check(info.State == MEM_FREE, "final pin releases CPU and GPU backing");
    check(status().used == initial_used, "completed free returns the physical budget");

    const auto virtual_allocate = reinterpret_cast<decltype(&VirtualAlloc)>(resolve_kernelx({"kernelx.dll", "VirtualAlloc", 0}));
    const auto virtual_free = reinterpret_cast<decltype(&VirtualFree)>(resolve_kernelx({"kernelx.dll", "VirtualFree", 0}));
    void* dynamic_reservation = virtual_allocate(nullptr, 0x27f8000, 0x30002000, PAGE_READWRITE);
    check(dynamic_reservation && !(reinterpret_cast<std::uintptr_t>(dynamic_reservation) & 65535) &&
        reinterpret_cast<std::uintptr_t>(dynamic_reservation) >= 0x100000000ull &&
        reinterpret_cast<std::uintptr_t>(dynamic_reservation) < 0x10000000000ull,
        "observed null-address graphics reservation chooses a real address in the Xbox range");
    if (!dynamic_reservation) return 1;
    {
        auto* combined = static_cast<unsigned char*>(virtual_allocate(nullptr, 0x924000, 0x30003000, PAGE_READWRITE));
        check(combined && !(reinterpret_cast<std::uintptr_t>(combined) & 65535), "graphics reserve+commit returns an aligned span");
        if (!combined) return 1;
        combined[0] = 0x5a; combined[0x923fff] = 0xa5;
        check(combined[0] == 0x5a && combined[0x923fff] == 0xa5, "graphics reserve+commit pages are writable");
        check(virtual_free(combined, 0, MEM_RELEASE) != FALSE, "graphics reserve+commit releases as one region");
    }
    VirtualQuery(dynamic_reservation, &info, sizeof info);
    check(info.State == MEM_RESERVE && info.RegionSize == 0x2800000,
          "graphics reservation rounds its size without manufacturing committed pages");
    auto* esram_memory = static_cast<unsigned char*>(dynamic_reservation);
    const UINT first_pages[]{3, 5};
    check(map_title_esram(1, esram_memory, 2, first_pages) == S_OK, "ESRAM pages map into an owned graphics reservation");
    check(status().used == initial_used + (32u << 20), "ESRAM pool charges its committed backing once");
    VirtualQuery(esram_memory, &info, sizeof info);
    if (info.State != MEM_COMMIT) return 1;
    esram_memory[0] = 0x33; esram_memory[65536] = 0x55;
    auto* alias_memory = static_cast<unsigned char*>(virtual_allocate(nullptr, 65536, 0x30002000, PAGE_READWRITE));
    if (!alias_memory) return 1;
    check(map_title_esram(1, alias_memory, 1, first_pages) == S_OK && alias_memory[0] == 0x33,
          "two virtual mappings see the same physical ESRAM bytes");
    VirtualQuery(alias_memory, &info, sizeof info);
    if (info.State != MEM_COMMIT) return 1;
    alias_memory[0] = 0x44;
    check(esram_memory[0] == 0x44, "CPU writes are shared immediately across ESRAM aliases");
    check(status().used == initial_used + (32u << 20), "ESRAM alias adds no physical commitment");
    const UINT invalid_page = 512;
    check(map_title_esram(0, esram_memory, 1, first_pages) == E_INVALIDARG &&
        map_title_esram(1, esram_memory, 1, &invalid_page) == E_INVALIDARG && esram_memory[0] == 0x44,
        "invalid ESRAM flags and pages preserve existing mappings");
    check(map_title_esram(1, esram_memory, 1, first_pages + 1) == S_OK && esram_memory[0] == 0x55,
          "ESRAM remapping changes identity without copying disconnected data");
    esram_memory[65536] = 0x66;
    check(esram_memory[0] == 0x66 && alias_memory[0] == 0x44, "repeated physical pages alias while distinct pages stay independent");
    check(map_title_esram(1, esram_memory, 2, nullptr) == S_OK, "ESRAM unmapping restores owned placeholders");
    check(status().used == initial_used + (32u << 20), "unmapped retained ESRAM still owns physical backing");
    VirtualQuery(esram_memory, &info, sizeof info);
    check(info.State == MEM_RESERVE && alias_memory[0] == 0x44, "unmapping one alias preserves physical bytes and other mappings");
    std::array<UINT, 512> all_pages{};
    for (UINT i = 0; i < all_pages.size(); ++i) all_pages[i] = i;
    const HRESULT full_mapping = map_title_esram(1, esram_memory, UINT(all_pages.size()), all_pages.data());
    check(full_mapping == S_OK && esram_memory[3 * 65536] == 0x44,
          "observed 512-page mapping preserves the complete 32-MiB physical pool");
    if (FAILED(full_mapping)) return 1;
    VirtualQuery(esram_memory + (32u << 20), &info, sizeof info);
    check(info.State == MEM_RESERVE, "ESRAM mapping leaves the remaining graphics reservation uncommitted");
    auto* large_reservation = static_cast<unsigned char*>(virtual_allocate(nullptr, 8u << 20, 0x30002000, PAGE_READWRITE));
    if (!large_reservation) return 1;
    auto* large_page = reinterpret_cast<unsigned char*>((reinterpret_cast<std::uintptr_t>(large_reservation) + (4u << 20) - 1) & ~std::uintptr_t((4u << 20) - 1));
    const UINT last_large = 7, last_small = 448;
    check(map_title_esram(2, large_page, 1, &last_large) == S_OK, "4-MiB page mode uses the same ESRAM pool");
    VirtualQuery(large_page, &info, sizeof info);
    if (info.State != MEM_COMMIT) return 1;
    large_page[0] = 0x77;
    check(map_title_esram(1, alias_memory, 1, &last_small) == S_OK && alias_memory[0] == 0x77 && esram_memory[448 * 65536] == 0x77,
          "64-KiB and 4-MiB ESRAM mappings share physical identity");
    check(map_title_esram(2, large_page + 65536, 1, &last_large) == E_INVALIDARG && large_page[0] == 0x77,
          "misaligned large-page mappings cannot replace valid data");
    check(virtual_free(large_reservation, 0, MEM_RELEASE) && virtual_free(alias_memory, 0, MEM_RELEASE) &&
        virtual_free(dynamic_reservation, 0, MEM_RELEASE), "ESRAM reservations release every owned mapping and placeholder");
    constexpr SIZE_T reservation_size = 1u << 21;
    void* probe = VirtualAlloc(nullptr, 2 * reservation_size, MEM_RESERVE, PAGE_NOACCESS);
    if (!probe) return 1;
    const auto base = (reinterpret_cast<std::uintptr_t>(probe) + reservation_size - 1) & ~(reservation_size - 1);
    VirtualFree(probe, 0, MEM_RELEASE);
    void* reservation = virtual_allocate(reinterpret_cast<void*>(base), reservation_size, 0x30002000, PAGE_READWRITE);
    check(reservation != nullptr, "graphics reservation fixture");
    if (!reservation) return 1;
    auto* chunk = static_cast<unsigned char*>(reservation) + 65536;
    check(virtual_allocate(chunk, 65536, 0x30001000, 0x10004) == chunk,
          "observed graphics commitment preserves fixed address");
    VirtualQuery(chunk, &info, sizeof info);
    check(info.State == MEM_COMMIT && info.Protect == PAGE_READWRITE, "committed span has real CPU backing");
    check(status().used == initial_used + (32u << 20) + 65536, "DDR subcommit is charged separately from ESRAM aliases");
    if (info.State != MEM_COMMIT) { virtual_free(reservation, 0, MEM_RELEASE); return 1; }
    std::memset(chunk, 0x41, 64);
    check(!virtual_allocate(chunk, 131072, 0x30001000, 0x10004) && GetLastError() == ERROR_INVALID_ADDRESS && chunk[0] == 0x41,
          "overlapping commitment cannot replace existing bytes");
    check(!virtual_allocate(chunk, 65536, 0x30001000, PAGE_READWRITE) && GetLastError() == ERROR_NOT_SUPPORTED,
          "recommit cannot silently change the guest cache/protection mode");
    auto* neighbor = chunk + 131072;
    check(virtual_allocate(neighbor, 65536, 0x30001000, 0x10004) == neighbor && neighbor[0] == 0,
          "another committed span splits the remaining owned gap");
    neighbor[0] = 0x5B;
    hr = acquire_title_gpu_buffer(chunk, 64, device.Get(), pin);
    std::cout << "graphics subcommit heap hr=0x" << std::hex << hr << std::dec << '\n';
    check(SUCCEEDED(hr), "subcommit binds the same CPU bytes to D3D12");
    if (FAILED(hr)) { virtual_free(reservation, 0, MEM_RELEASE); return 1; }
    check(!virtual_free(reservation, 0, MEM_RELEASE) && GetLastError() == ERROR_BUSY,
          "pinned subcommit prevents releasing parent reservation");
    check(!virtual_free(chunk, 65536, MEM_DECOMMIT) && GetLastError() == ERROR_BUSY,
          "pinned span cannot be decommitted");
    check(FAILED(acquire_title_gpu_buffer(chunk - 65536, 1, device.Get(), second)), "uncommitted GPU pages cannot be bound");
    check(SUCCEEDED(allocator->Reset()) && SUCCEEDED(list->Reset(allocator.Get(), nullptr)), "reuse bounded copy command storage");
    barrier(list.Get(), pin.resource, pin.initial_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->CopyBufferRegion(readback.Get(), 0, pin.resource, pin.offset, 64);
    barrier(list.Get(), pin.resource, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
    list->CopyBufferRegion(pin.resource, pin.offset, upload.Get(), 0, 64);
    barrier(list.Get(), pin.resource, D3D12_RESOURCE_STATE_COPY_DEST, pin.initial_state);
    if (FAILED(list->Close())) return 1;
    queue->ExecuteCommandLists(1, lists);
    event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!event) return 1;
    hr = queue->Signal(fence.Get(), 3);
    if (SUCCEEDED(hr)) hr = fence->SetEventOnCompletion(3, event);
    const bool subcommit_complete = SUCCEEDED(hr) && WaitForSingleObject(event, 3000) == WAIT_OBJECT_0;
    CloseHandle(event);
    check(subcommit_complete, "GPU work over subcommit completes");
    if (!subcommit_complete) return 1;
    check(release_title_gpu_resource(pin, fence.Get(), 3) == S_OK, "subcommit pin retires");
    check(chunk[0] == 0xA7 && chunk[63] == 0xA7, "GPU writes reach committed CPU pages");
    hr = readback->Map(0, nullptr, &mapped);
    check(SUCCEEDED(hr) && static_cast<unsigned char*>(mapped)[0] == 0x41 &&
          static_cast<unsigned char*>(mapped)[63] == 0x41, "GPU reads original subcommit bytes");
    if (SUCCEEDED(hr)) readback->Unmap(0, nullptr);
    {
        TitleGpuResource output,reader;
        D3D12_FEATURE_DATA_EXISTING_HEAPS heap_support{};
        const bool imported=SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_EXISTING_HEAPS,&heap_support,sizeof heap_support)) && heap_support.Supported;
        ComPtr<ID3D12Fence> publication_fence;
        if(FAILED(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&publication_fence))))return 1;
        auto* target=neighbor+16;
        std::memset(neighbor,0x5b,128);
        check(acquire_title_gpu_buffer(target,64,device.Get(),output,D3D12_RESOURCE_FLAG_NONE,true)==S_OK,
            "aligned DDR output retains its parent registry range");
        if(!output.resource || acquire_title_gpu_buffer(target,128,device.Get(),reader,D3D12_RESOURCE_FLAG_NONE,true)!=S_OK)return 1;
        const auto observe=[&](TitleGpuResource& image,const BYTE* expected,UINT64* uploaded=nullptr) {
            if(FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(),nullptr)) ||
                begin_title_gpu_buffer(image,list.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,true,queue.Get(),true,uploaded)!=S_OK)return false;
            list->CopyBufferRegion(readback.Get(),0,image.resource,0,64);
            if(end_title_gpu_buffer(image,list.Get())!=S_OK || FAILED(list->Close()))return false;
            queue->ExecuteCommandLists(1,lists);const UINT64 next=publication_fence->GetCompletedValue()+1;
            HANDLE ready=CreateEventW(nullptr,FALSE,FALSE,nullptr);if(!ready)return false;
            HRESULT copied=queue->Signal(publication_fence.Get(),next);
            if(SUCCEEDED(copied))copied=publication_fence->SetEventOnCompletion(next,ready);
            const bool done=SUCCEEDED(copied) && WaitForSingleObject(ready,3000)==WAIT_OBJECT_0;CloseHandle(ready);
            if(!done || complete_title_gpu_resource(image,publication_fence.Get(),next)!=S_OK)return false;
            void* bytes=nullptr;const D3D12_RANGE range{0,64};
            if(FAILED(readback->Map(0,&range,&bytes)))return false;
            const bool exact=!std::memcmp(bytes,expected,64);readback->Unmap(0,nullptr);return exact;
        };
        std::array<BYTE,64> initial;initial.fill(0x5b);
        if(!observe(reader,initial.data()))return 1;
        MEMORY_BASIC_INFORMATION watched{};
        check(VirtualQuery(target,&watched,sizeof watched) && watched.Protect==PAGE_READONLY,
            "the overlapping DDR input arms real CPU write tracking before GPU publication");
        for(UINT iteration=0;iteration<3;++iteration) {
            if(iteration==2) {
                check(virtual_free(neighbor,65536,MEM_DECOMMIT)!=FALSE,
                    "completed DDR transport permits decommit while the aligned logical owner remains");
                check(virtual_allocate(neighbor,65536,0x30001000,0x10004)==neighbor && neighbor[0]==0,
                    "DDR transport recommit obtains fresh canonical backing");
                std::memset(neighbor,0x5b,128);
            }
            if(iteration==1)target[8]=0x3c;
            std::array<BYTE,64> before{};std::memcpy(before.data(),target,before.size());
            auto expected=before;const UINT offset=iteration==1 ? 20:4;
            std::fill(expected.begin()+offset,expected.begin()+offset+12,0xa7);
            if(FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(),nullptr)) ||
                begin_title_gpu_buffer(output,list.Get(),D3D12_RESOURCE_STATE_COPY_DEST)!=S_OK)return 1;
            list->CopyBufferRegion(output.resource,offset,upload.Get(),0,12);
            if(end_title_gpu_buffer(output,list.Get())!=S_OK || FAILED(list->Close()))return 1;
            const UINT64 next=publication_fence->GetCompletedValue()+1;
            check(complete_title_gpu_resource(output,publication_fence.Get(),next)==E_PENDING && !std::memcmp(target,before.data(),before.size()),
                "DDR publication requires the real submission fence and preserves the canonical preimage");
            check(!virtual_free(neighbor,65536,MEM_DECOMMIT) && GetLastError()==ERROR_BUSY,
                "DDR backing cannot decommit during its active GPU interval");
            queue->ExecuteCommandLists(1,lists);
            HANDLE ready=CreateEventW(nullptr,FALSE,FALSE,nullptr);if(!ready)return 1;
            hr=queue->Signal(publication_fence.Get(),next);if(SUCCEEDED(hr))hr=publication_fence->SetEventOnCompletion(next,ready);
            const bool completed=SUCCEEDED(hr) && WaitForSingleObject(ready,3000)==WAIT_OBJECT_0;CloseHandle(ready);
            if(!completed)return 1;
            check(!std::memcmp(target,before.data(),before.size()),
                "retired GPU rendering does not publish DDR bytes before the existing completion boundary");
            check(complete_title_gpu_resource(output,publication_fence.Get(),next)==S_OK && !std::memcmp(target,expected.data(),expected.size()) &&
                target[-1]==0x5b && target[64]==0x5b && neighbor[0]==0x5b,
                "DDR GPU transport preserves partial writes, CPU edits and neighboring guards across reuse and recommit");
            if(iteration==1){target[48]=0x6d;expected[48]=0x6d;}
            UINT64 uploaded=UINT64_MAX;
            check(observe(output,expected.data(),&uploaded) && (!imported || uploaded==(iteration==1 ? 64u:0u)),
                "a DDR GPU-written image reuses unchanged native bytes and uploads a CPU edit before its first read");
            check(observe(reader,expected.data()),
                "GPU publication invalidates an overlapping cached input even though GPU writes do not cause CPU write faults");
        }
        if(release_title_gpu_resource(reader,publication_fence.Get(),publication_fence->GetCompletedValue())!=S_OK)return 1;
        if(release_title_gpu_resource(output,publication_fence.Get(),publication_fence->GetCompletedValue())!=S_OK)return 1;
        TitleGpuResource raw;
        check(acquire_title_gpu_buffer(target,64,device.Get(),raw,D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)==S_OK,
            "an internal transport heap does not freeze the first guest raw binding's UAV capabilities");
        if(!raw.resource || release_title_gpu_resource(raw,publication_fence.Get(),publication_fence->GetCompletedValue())!=S_OK)return 1;
    }
    {
        constexpr UINT64 graphics_attributes=0x64804000;
        auto* storage=static_cast<BYTE*>(allocate(65536,graphics_attributes));if(!storage)return 1;
        std::memset(storage,0x39,128);TitleGpuResource pending;
        ComPtr<ID3D12Fence> retired;
        if(FAILED(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&retired))) ||
            acquire_title_gpu_buffer(storage+16,64,device.Get(),pending,D3D12_RESOURCE_FLAG_NONE,true)!=S_OK ||
            FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(),nullptr)) ||
            begin_title_gpu_buffer(pending,list.Get(),D3D12_RESOURCE_STATE_COPY_DEST)!=S_OK)return 1;
        list->CopyBufferRegion(pending.resource,4,upload.Get(),0,12);
        if(end_title_gpu_buffer(pending,list.Get())!=S_OK || FAILED(list->Close()))return 1;
        release(storage,graphics_attributes);
        TitleGpuResource denied;
        check(FAILED(acquire_title_gpu_buffer(storage+16,64,device.Get(),denied,D3D12_RESOURCE_FLAG_NONE,true)),
            "a retiring DDR allocation refuses new bindings while preserving its active owner");
        queue->ExecuteCommandLists(1,lists);HANDLE ready=CreateEventW(nullptr,FALSE,FALSE,nullptr);if(!ready)return 1;
        hr=queue->Signal(retired.Get(),1);if(SUCCEEDED(hr))hr=retired->SetEventOnCompletion(1,ready);
        const bool done=SUCCEEDED(hr) && WaitForSingleObject(ready,3000)==WAIT_OBJECT_0;CloseHandle(ready);if(!done)return 1;
        const auto published=complete_title_gpu_resource(pending,retired.Get(),1);
        check(published==S_OK && storage[20]==0xa7 && storage[31]==0xa7 && storage[19]==0x39 && storage[32]==0x39,
            "DDR publication completes a deferred free without rebinding or losing neighboring bytes");
        if(FAILED(published) || release_title_gpu_resource(pending,retired.Get(),1)!=S_OK)return 1;
        MEMORY_BASIC_INFORMATION gone{};
        check(VirtualQuery(storage,&gone,sizeof gone) && gone.State==MEM_FREE,
            "the final DDR GPU owner releases its deferred canonical allocation exactly once");
    }
    check(virtual_free(chunk, 65536, MEM_DECOMMIT), "completed GPU span decommits");
    check(status().used == initial_used + (32u << 20) + 65536, "DDR decommit returns only its physical commitment");
    VirtualQuery(chunk, &info, sizeof info);
    check(info.State == MEM_RESERVE, "decommit preserves parent reservation");
    check(virtual_allocate(chunk, 65536, 0x30001000, 0x10004) == chunk && chunk[0] == 0,
          "recommit resets released page contents");
    check(neighbor[0] == 0x5B, "recommit leaves the other backing intact");
    check(virtual_free(reservation, 0, MEM_RELEASE), "graphics reservation and committed backing released");
    check(status().used == initial_used + (32u << 20), "DDR release leaves only the retained ESRAM pool charged");
    {
        auto* storage = static_cast<UINT32*>(allocate(65536, attributes));
        if (!storage) return 1;
        std::memset(storage, 0, 64);
        hr = acquire_title_gpu_buffer(storage, 64, device.Get(), pin, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        std::cout << "shared UAV heap hr=0x" << std::hex << hr << std::dec << '\n';
        check(SUCCEEDED(hr), "shared title buffer supports actual unordered GPU writes");
        if (FAILED(hr)) { release(storage, attributes); return 1; }
        ComPtr<ID3D12DescriptorHeap> cpu_heap, gpu_heap;
        D3D12_DESCRIPTOR_HEAP_DESC descriptors{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        hr = device->CreateDescriptorHeap(&descriptors, IID_PPV_ARGS(&cpu_heap));
        descriptors.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (SUCCEEDED(hr)) hr = device->CreateDescriptorHeap(&descriptors, IID_PPV_ARGS(&gpu_heap));
        if (FAILED(hr)) return 1;
        D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
        view.Format = DXGI_FORMAT_R32_UINT; view.ViewDimension = D3D12_UAV_DIMENSION_BUFFER; view.Buffer.NumElements = 16;
        const auto cpu = cpu_heap->GetCPUDescriptorHandleForHeapStart();
        device->CreateUnorderedAccessView(pin.resource, nullptr, &view, cpu);
        device->CopyDescriptorsSimple(1, gpu_heap->GetCPUDescriptorHandleForHeapStart(), cpu, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        if (FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(), nullptr))) return 1;
        ID3D12DescriptorHeap* heaps[]{gpu_heap.Get()};
        list->SetDescriptorHeaps(1, heaps);
        barrier(list.Get(), pin.resource, pin.initial_state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        const UINT values[]{0x12345678, 0x12345678, 0x12345678, 0x12345678};
        list->ClearUnorderedAccessViewUint(gpu_heap->GetGPUDescriptorHandleForHeapStart(), cpu, pin.resource, values, 0, nullptr);
        barrier(list.Get(), pin.resource, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->CopyBufferRegion(readback.Get(), 0, pin.resource, pin.offset, 64);
        barrier(list.Get(), pin.resource, D3D12_RESOURCE_STATE_COPY_SOURCE, pin.initial_state);
        if (FAILED(list->Close())) return 1;
        queue->ExecuteCommandLists(1, lists);
        event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!event) return 1;
        hr = queue->Signal(fence.Get(), 4);
        if (SUCCEEDED(hr)) hr = fence->SetEventOnCompletion(4, event);
        const bool cleared = SUCCEEDED(hr) && WaitForSingleObject(event, 3000) == WAIT_OBJECT_0;
        CloseHandle(event);
        check(cleared, "GPU UAV clear completes within deadline");
        if (!cleared) return 1;
        check(release_title_gpu_resource(pin, fence.Get(), 4) == S_OK, "UAV memory pin retires through real fence");
        bool same = true;
        for (UINT i = 0; i < 16; ++i) same = same && storage[i] == values[0];
        check(same, "unordered GPU writes reach original CPU bytes");
        hr = readback->Map(0, nullptr, &mapped);
        same = SUCCEEDED(hr);
        if (same) {
            for (UINT i = 0; i < 16; ++i) same = same && static_cast<UINT32*>(mapped)[i] == values[0];
            readback->Unmap(0, nullptr);
        }
        check(same, "UAV readback matches the shared CPU allocation");
        // Actual title shape: seven DWORDs per record at canonical offset +16.
        // The hidden counter deliberately shares the same parent allocation.
        std::memset(storage + 4, 0x78, 56);
        std::memset(storage + 18, 0x5b, 24);
        auto* counter = storage + 24;
        *counter = 0;
        TitleGpuResource counter_pin, alias, duplicate;
        hr = acquire_title_gpu_buffer(storage + 4, 56, device.Get(), pin, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, true);
        if (SUCCEEDED(hr)) hr = acquire_title_gpu_buffer(counter, 4, device.Get(), counter_pin, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, true);
        if (SUCCEEDED(hr)) hr = acquire_title_gpu_buffer(storage + 4, 28, device.Get(), alias, D3D12_RESOURCE_FLAG_NONE, true);
        if (SUCCEEDED(hr)) hr = acquire_title_gpu_buffer(storage + 4, 56, device.Get(), duplicate, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, true);
        check(SUCCEEDED(hr) && pin.offset == 0 && counter_pin.offset == 0 && pin.resource == duplicate.resource &&
            pin.resource != alias.resource && pin.canonical_offset == 16 && counter_pin.canonical_offset == 96,
            "aligned windows preserve canonical ranges, share exact bindings and retain independent aliases");
        if (FAILED(hr)) return 1;
        check(release_title_gpu_resource(duplicate, fence.Get(), 4) == S_OK, "duplicate storage owner releases without GPU use");
        check(acquire_title_gpu_buffer(storage, 4, device.Get(), second) == HRESULT_FROM_WIN32(ERROR_BUSY),
              "direct GPU pin cannot bypass aligned representation coherence");
        D3D12_COMMAND_QUEUE_DESC copy_desc{};
        copy_desc.Type = D3D12_COMMAND_LIST_TYPE_COPY;
        ComPtr<ID3D12CommandQueue> copy_queue;
        ComPtr<ID3D12CommandAllocator> copy_allocator;
        ComPtr<ID3D12GraphicsCommandList> copy_list;
        ComPtr<ID3D12Fence> copy_fence;
        hr = device->CreateCommandQueue(&copy_desc, IID_PPV_ARGS(&copy_queue));
        if (SUCCEEDED(hr)) hr = device->CreateCommandAllocator(copy_desc.Type, IID_PPV_ARGS(&copy_allocator));
        if (SUCCEEDED(hr)) hr = device->CreateCommandList(0, copy_desc.Type, copy_allocator.Get(), nullptr, IID_PPV_ARGS(&copy_list));
        if (SUCCEEDED(hr)) hr = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&copy_fence));
        if (FAILED(hr)) return 1;
        const HMODULE compiler = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        const auto compile = compiler ? reinterpret_cast<decltype(&D3DCompile)>(GetProcAddress(compiler, "D3DCompile")) : nullptr;
        if (!compile) return 1;
        constexpr char source[] = "struct Record{uint a,b,c,d,e,f,g;}; AppendStructuredBuffer<Record> output:register(u0);"
            "[numthreads(1,1,1)] void main(){Record r={0xCAFEBABEu,2,3,4,5,6,7};output.Append(r);}";
        ComPtr<ID3DBlob> shader, errors, serialized;
        hr = compile(source, sizeof source - 1, nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, &shader, &errors);
        D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0};
        D3D12_ROOT_PARAMETER parameter{};
        parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        parameter.DescriptorTable = {1, &range}; parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_ROOT_SIGNATURE_DESC root_desc{1, &parameter, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        if (SUCCEEDED(hr)) hr = D3D12SerializeRootSignature(&root_desc, D3D_ROOT_SIGNATURE_VERSION_1, &serialized, nullptr);
        ComPtr<ID3D12RootSignature> root;
        if (SUCCEEDED(hr)) hr = device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(), IID_PPV_ARGS(&root));
        ComPtr<ID3D12PipelineState> pipeline;
        if (SUCCEEDED(hr)) {
            D3D12_COMPUTE_PIPELINE_STATE_DESC pipeline_desc{};
            pipeline_desc.pRootSignature = root.Get(); pipeline_desc.CS = {shader->GetBufferPointer(), shader->GetBufferSize()};
            hr = device->CreateComputePipelineState(&pipeline_desc, IID_PPV_ARGS(&pipeline));
        }
        shader.Reset(); errors.Reset(); serialized.Reset(); FreeLibrary(compiler);
        std::cout << "owned append compute pipeline hr=0x" << std::hex << hr << std::dec << '\n';
        check(SUCCEEDED(hr), "owned SM5 shader creates a native compute pipeline");
        if (FAILED(hr)) return 1;
        view.Format = DXGI_FORMAT_UNKNOWN; view.Buffer.StructureByteStride = 28; view.Buffer.NumElements = 2;
        device->CreateUnorderedAccessView(pin.resource, counter_pin.resource, &view, cpu);
        device->CopyDescriptorsSimple(1, gpu_heap->GetCPUDescriptorHandleForHeapStart(), cpu, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        if (FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(), pipeline.Get()))) return 1;
        list->SetDescriptorHeaps(1, heaps); list->SetComputeRootSignature(root.Get());
        list->SetComputeRootDescriptorTable(0, gpu_heap->GetGPUDescriptorHandleForHeapStart());
        check(begin_title_gpu_buffer(pin, list.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS) == S_OK,
              "begin uploads the unaligned payload to its aligned representation");
        void* cpu_address = storage;
        check(map_title_gpu_resource(pin, &cpu_address) == E_PENDING && !cpu_address,
              "CPU mapping cannot race an active GPU representation");
        check(map_title_gpu_resource(pin, &cpu_address,true) == E_PENDING && !cpu_address,
              "blocking maps refuse to wait on their own unsubmitted interval");
        check(begin_title_gpu_buffer(alias, list.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE) == HRESULT_FROM_WIN32(ERROR_BUSY),
              "simultaneous overlapping shader/copy aliases are explicitly refused");
        check(begin_title_gpu_buffer(counter_pin, copy_list.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE) == HRESULT_FROM_WIN32(ERROR_BUSY),
              "another queue cannot transition the canonical parent while a list owns it");
        check(begin_title_gpu_buffer(counter_pin, list.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS) == S_OK,
              "non-overlapping data and counter share one parent in the same command list");
        check(release_title_gpu_resource(pin, fence.Get(), 4) == E_PENDING && pin.resource,
              "unfinished GPU use cannot retire through an older completed fence");
        list->Dispatch(1, 1, 1);
        check(end_title_gpu_buffer(pin, list.Get()) == S_OK && end_title_gpu_buffer(counter_pin, list.Get()) == S_OK,
              "end copies actual append data and counter back before the completion fence");
        check(end_title_gpu_buffer(pin, list.Get()) == E_INVALIDARG, "writeback cannot be recorded twice");
        barrier(list.Get(), pin.resource, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
        barrier(list.Get(), counter_pin.resource, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->CopyBufferRegion(readback.Get(), 0, pin.resource, pin.offset, 56);
        list->CopyBufferRegion(readback.Get(), 64, counter_pin.resource, counter_pin.offset, 4);
        barrier(list.Get(), pin.resource, D3D12_RESOURCE_STATE_COPY_SOURCE, pin.initial_state);
        barrier(list.Get(), counter_pin.resource, D3D12_RESOURCE_STATE_COPY_SOURCE, counter_pin.initial_state);
        if (FAILED(list->Close())) return 1;
        queue->ExecuteCommandLists(1, lists);
        check(complete_title_gpu_resource(pin, fence.Get(), 5) == E_PENDING,
              "aligned use remains active until the actual completion fence");
        check(begin_title_gpu_buffer(alias, copy_list.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE) == HRESULT_FROM_WIN32(ERROR_BUSY),
              "overlapping use stays blocked after recording writeback and before completion");
        auto waiting_map=std::async(std::launch::async,[&] {
            void* address=nullptr;
            const HRESULT result=map_title_gpu_resource(pin,&address,true);
            const bool coherent=SUCCEEDED(result) && static_cast<UINT32*>(address)[0]==0xcafebabe;
            return coherent && unmap_title_gpu_resource(pin)==S_OK;
        });
        check(waiting_map.wait_for(std::chrono::milliseconds(30))==std::future_status::timeout,
              "blocking CPU map stays gated before the producer's real fence and publication");
        event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!event) return 1;
        hr = queue->Signal(fence.Get(), 5);
        if (SUCCEEDED(hr)) hr = fence->SetEventOnCompletion(5, event);
        const bool appended = SUCCEEDED(hr) && WaitForSingleObject(event, 3000) == WAIT_OBJECT_0;
        CloseHandle(event);
        check(appended, "GPU append and counter complete within deadline");
        if (!appended) return 1;
        check(complete_title_gpu_resource(pin, fence.Get(), 5) == S_OK && complete_title_gpu_resource(counter_pin, fence.Get(), 5) == S_OK,
              "storage ownership survives completed GPU use for another dispatch");
        check(waiting_map.get(),"blocking CPU map resumes with coherent bytes after the submission thread retires");
        check(storage[4] == 0xcafebabe && storage[5] == 2 && storage[10] == 7 && storage[11] == 0x78787878 && *counter == 1,
              "native twenty-eight-byte append and hidden counter reach original unaligned CPU bytes");
        bool neighbors = true;
        for (UINT i = 0; i < 4; ++i) neighbors = neighbors && storage[i] == values[0];
        for (UINT i = 18; i < 24; ++i) neighbors = neighbors && storage[i] == 0x5b5b5b5b;
        check(neighbors, "writeback preserves the sixteen-byte allocator header and neighboring suballocations");
        hr = readback->Map(0, nullptr, &mapped);
        check(SUCCEEDED(hr) && static_cast<UINT32*>(mapped)[0] == 0xcafebabe && static_cast<UINT32*>(mapped)[16] == 1,
              "append data and counter readback match CPU-visible bytes");
        if (SUCCEEDED(hr)) readback->Unmap(0, nullptr);
        // A different representation on a real COPY queue must observe both the
        // preceding GPU write and CPU edits made at the completed boundary.
        check(map_title_gpu_resource(alias, &cpu_address) == S_OK && cpu_address == storage + 4,
              "CPU map returns the original unaligned canonical payload");
        void* overlapping = storage;
        check(map_title_gpu_resource(pin, &overlapping) == HRESULT_FROM_WIN32(ERROR_BUSY) && !overlapping,
              "overlapping CPU maps are explicitly refused");
        check(begin_title_gpu_buffer(pin, copy_list.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE) == HRESULT_FROM_WIN32(ERROR_BUSY),
              "GPU access cannot race a canonical CPU map");
        check(release_title_gpu_resource(alias, copy_fence.Get(), 0) == E_PENDING && alias.resource,
              "mapped canonical memory cannot retire");
        if (!cpu_address) return 1;
        static_cast<UINT32*>(cpu_address)[1] = 0x0badf00d;
        check(unmap_title_gpu_resource(alias) == S_OK && unmap_title_gpu_resource(alias) == E_INVALIDARG,
              "CPU unmap publishes bytes once and rejects a second unmap");
        void* separate_cpu = nullptr;
        check(map_title_gpu_resource(counter_pin, &separate_cpu) == S_OK && separate_cpu == counter,
              "a neighboring suballocation can remain mapped during an independent GPU copy");
        check(begin_title_gpu_buffer(alias, copy_list.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE) == S_OK,
              "overlapping alias can refresh canonical bytes after the prior fence");
        copy_list->CopyBufferRegion(readback.Get(), 128, alias.resource, 0, 28);
        barrier(copy_list.Get(), alias.resource, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        copy_list->CopyBufferRegion(alias.resource, 24, upload.Get(), 0, 4);
        barrier(copy_list.Get(), alias.resource, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
        check(end_title_gpu_buffer(alias, copy_list.Get()) == S_OK, "copy-queue alias writes back the same canonical range");
        if (FAILED(copy_list->Close())) return 1;
        ID3D12CommandList* copy_lists[]{copy_list.Get()};
        copy_queue->ExecuteCommandLists(1, copy_lists);
        event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!event) return 1;
        hr = copy_queue->Signal(copy_fence.Get(), 1);
        if (SUCCEEDED(hr)) hr = copy_fence->SetEventOnCompletion(1, event);
        const bool copied = SUCCEEDED(hr) && WaitForSingleObject(event, 3000) == WAIT_OBJECT_0;
        CloseHandle(event);
        if (!copied) return 1;
        check(separate_cpu && *static_cast<UINT32*>(separate_cpu) == 1 &&
              unmap_title_gpu_resource(counter_pin) == S_OK,
              "GPU copying a disjoint range preserves the live CPU mapping and its bytes");
        check(complete_title_gpu_resource(alias, copy_fence.Get(), 1) == S_OK && storage[10] == 0xa7a7a7a7,
              "second queue completes its writeback through a real fence");
        hr = readback->Map(0, nullptr, &mapped);
        check(SUCCEEDED(hr) && static_cast<UINT32*>(mapped)[32] == 0xcafebabe && static_cast<UINT32*>(mapped)[33] == 0x0badf00d,
              "alias refresh preserves prior GPU data and the latest CPU edit");
        if (SUCCEEDED(hr)) readback->Unmap(0, nullptr);
        if (FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(), pipeline.Get()))) return 1;
        list->SetDescriptorHeaps(1, heaps); list->SetComputeRootSignature(root.Get());
        list->SetComputeRootDescriptorTable(0, gpu_heap->GetGPUDescriptorHandleForHeapStart());
        check(begin_title_gpu_buffer(pin, list.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS) == S_OK &&
            begin_title_gpu_buffer(counter_pin, list.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS) == S_OK,
            "persistent representations refresh CPU and overlapping-alias changes on reuse");
        list->Dispatch(1, 1, 1);
        check(end_title_gpu_buffer(pin, list.Get()) == S_OK && end_title_gpu_buffer(counter_pin, list.Get()) == S_OK,
              "second append writes data and the persistent counter back");
        if (FAILED(list->Close())) return 1;
        queue->ExecuteCommandLists(1, lists);
        event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!event) return 1;
        hr = queue->Signal(fence.Get(), 6);
        if (SUCCEEDED(hr)) hr = fence->SetEventOnCompletion(6, event);
        const bool reused = SUCCEEDED(hr) && WaitForSingleObject(event, 3000) == WAIT_OBJECT_0;
        CloseHandle(event);
        if (!reused) return 1;
        check(complete_title_gpu_resource(pin, fence.Get(), 6) == S_OK && complete_title_gpu_resource(counter_pin, fence.Get(), 6) == S_OK &&
            storage[5] == 0x0badf00d && storage[10] == 0xa7a7a7a7 && storage[11] == 0xcafebabe && storage[17] == 7 && *counter == 2,
            "repeated append preserves CPU/alias edits and increments the same counter from one to two");
        release(storage, attributes);
        VirtualQuery(storage, &info, sizeof info);
        check(info.State == MEM_COMMIT, "aligned storage owners defer canonical free");
        check(FAILED(acquire_title_gpu_buffer(storage, 4, device.Get(), second, D3D12_RESOURCE_FLAG_NONE, true)),
              "freed canonical allocation refuses new aligned bindings");
        check(release_title_gpu_resource(pin, fence.Get(), 6) == S_OK && release_title_gpu_resource(counter_pin, fence.Get(), 6) == S_OK &&
            release_title_gpu_resource(alias, copy_fence.Get(), 1) == S_OK, "aligned owners retire through their actual queue fences");
        VirtualQuery(storage, &info, sizeof info);
        check(info.State == MEM_FREE, "last aligned owner frees canonical and GPU representations together");
    }
    {
        // Placement constants use CPU snapshots until an operation needs their native buffer.
        auto* canonical=static_cast<BYTE*>(allocate(65536,attributes));if(!canonical)return 1;
        std::memset(canonical,0x37,65536);std::array<TitleGpuResource,64> logical;
        bool deferred=true;
        for(SIZE_T i=0;i<logical.size();++i) {
            if(acquire_title_gpu_buffer(canonical+i*128,128,device.Get(),logical[i],D3D12_RESOURCE_FLAG_NONE,true,true)!=S_OK)return 1;
            deferred=deferred && !logical[i].resource && logical[i].representation && logical[i].deferred_native;
        }
        check(deferred,"placement constant windows retain validated ownership without 64-KiB native allocations");
        std::array<BYTE,16> copied{};
        check(copy_title_gpu_batch_input(logical[0],16,copied.size(),copied.data())==S_OK &&
            std::all_of(copied.begin(),copied.end(),[](BYTE value){return value==0x37;}) && !logical[0].resource,
            "constant snapshots copy canonical bytes without realizing a native buffer");
        TitleGpuResource invalid,native;
        check(FAILED(acquire_title_gpu_buffer(canonical+65520,128,device.Get(),invalid,D3D12_RESOURCE_FLAG_NONE,true,true)) && !invalid.representation,
            "deferred native allocation still rejects an invalid canonical range at creation");
        check(acquire_title_gpu_buffer(canonical,128,device.Get(),native,D3D12_RESOURCE_FLAG_NONE,true)==S_OK && native.resource &&
            !logical[0].resource && copy_title_gpu_batch_input(logical[0],0,copied.size(),copied.data())==S_OK,
            "another owner can realize the shared native image while older logical owners remain valid");
        void* mapped=nullptr;
        if(map_title_gpu_resource(logical[1],&mapped)!=S_OK || mapped!=canonical+128)return 1;
        std::memset(mapped,0x91,128);
        if(unmap_title_gpu_resource(logical[1])!=S_OK || FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(),nullptr)))return 1;
        if(begin_title_gpu_buffer(logical[1],list.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,true)!=S_OK)return 1;
        check(logical[1].resource && !logical[1].deferred_native,"first native GPU use realizes the existing logical buffer");
        list->CopyBufferRegion(readback.Get(),0,logical[1].resource,0,128);
        if(end_title_gpu_buffer(logical[1],list.Get())!=S_OK || FAILED(list->Close()))return 1;
        ComPtr<ID3D12Fence> done;if(FAILED(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&done))))return 1;
        queue->ExecuteCommandLists(1,lists);HANDLE event=CreateEventW(nullptr,FALSE,FALSE,nullptr);if(!event)return 1;
        const bool complete=SUCCEEDED(queue->Signal(done.Get(),1)) && SUCCEEDED(done->SetEventOnCompletion(1,event)) && WaitForSingleObject(event,3000)==WAIT_OBJECT_0;
        CloseHandle(event);if(!complete || complete_title_gpu_resource(logical[1],done.Get(),1)!=S_OK || FAILED(readback->Map(0,nullptr,&mapped)))return 1;
        check(std::all_of(static_cast<BYTE*>(mapped),static_cast<BYTE*>(mapped)+128,[](BYTE value){return value==0x91;}),
            "realized GPU storage receives the latest canonical bytes after CPU-only mapping");
        readback->Unmap(0,nullptr);release(canonical,attributes);
        MEMORY_BASIC_INFORMATION info{};VirtualQuery(canonical,&info,sizeof info);
        check(info.State==MEM_COMMIT,"logical constant ownership preserves a retiring canonical allocation");
        if(release_title_gpu_resource(native,done.Get(),1)!=S_OK)return 1;
        for(auto& resource:logical)if(release_title_gpu_resource(resource,done.Get(),1)!=S_OK)return 1;
        VirtualQuery(canonical,&info,sizeof info);
        check(info.State==MEM_FREE,"logical and realized owners retire through one registry and release the original allocation once");
    }
    {
        // A committed 256-byte buffer occupies at least one 64-KiB allocation.
        constexpr SIZE_T count=1056,capacity=(64u<<20)/D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
        forget_title_gpu_pools(device.Get());
        auto* canonical=static_cast<BYTE*>(allocate(count*128,attributes));if(!canonical)return 1;
        std::vector<TitleGpuResource> resources(count);std::vector<ComPtr<ID3D12Resource>> original(count);
        const auto cold_started=std::chrono::steady_clock::now();
        for(SIZE_T i=0;i<count;++i) {
            if(acquire_title_gpu_buffer(canonical+i*128,128,device.Get(),resources[i],D3D12_RESOURCE_FLAG_NONE,true)!=S_OK)return 1;
            original[i]=resources[i].resource;
        }
        for(auto& resource:resources)if(release_title_gpu_resource(resource,fence.Get(),fence->GetCompletedValue())!=S_OK)return 1;
        SIZE_T reused=0;bool newest_first=true;
        const auto reuse_started=std::chrono::steady_clock::now();
        for(SIZE_T i=0;i<count;++i) {
            if(acquire_title_gpu_buffer(canonical+i*128,128,device.Get(),resources[i],D3D12_RESOURCE_FLAG_NONE,true)!=S_OK)return 1;
            if(i<capacity)newest_first&=resources[i].resource==original[i ? capacity-1-i : count-1].Get();
            reused+=std::any_of(original.begin(),original.end(),[&](const auto& previous){return previous.Get()==resources[i].resource;});
        }
        std::cerr << "native buffer pool: " << count << " acquisitions, cold "
                  << std::chrono::duration<double,std::milli>(reuse_started-cold_started).count() << " ms, reused "
                  << std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-reuse_started).count() << " ms\n";
        check(reused==capacity,"the 64-MiB native buffer cache charges committed allocation bytes instead of tiny logical widths");
        check(newest_first,"equal-size native buffers are reused in most-recently-retired order");
        for(auto& resource:resources)if(release_title_gpu_resource(resource,fence.Get(),fence->GetCompletedValue())!=S_OK)return 1;
        original.clear();forget_title_gpu_pools(device.Get());release(canonical,attributes);
    }
    {
        // Queued-input snapshot lifecycle: private storage of varied widths, retired one frame later by a real fence.
        constexpr UINT64 input_attributes=0x64804000ull;constexpr SIZE_T frames=16,per_frame=128;
        struct Snapshot {void* storage=nullptr;TitleGpuResource gpu;};
        std::vector<Snapshot> previous;std::vector<BYTE> bytes(160u<<10,0x2c);
        ComPtr<ID3D12Fence> frame_fence;if(FAILED(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&frame_fence))))return 1;
        UINT64 value=0;double acquire_ms=0;bool copied=true;
        const auto retire=[&](std::vector<Snapshot>& retired,UINT64 at) {
            for(auto& snapshot:retired){if(release_title_gpu_resource(snapshot.gpu,frame_fence.Get(),at)!=S_OK)return false;release(snapshot.storage,input_attributes);}
            retired.clear();return true;
        };
        for(SIZE_T frame=0;frame<frames;++frame) {
            std::vector<Snapshot> current(per_frame);
            const auto started=std::chrono::steady_clock::now();
            for(SIZE_T i=0;i<per_frame;++i) {
                const SIZE_T width=256+((frame*per_frame+i)*7919%160)*1024;void* mapped=nullptr;
                current[i].storage=allocate_title_gpu_input_storage(width,input_attributes);if(!current[i].storage)return 1;
                if(acquire_title_gpu_buffer(current[i].storage,width,device.Get(),current[i].gpu,D3D12_RESOURCE_FLAG_NONE,true)!=S_OK ||
                    map_title_gpu_resource(current[i].gpu,&mapped,false,true)!=S_OK)return 1;
                copied&=SUCCEEDED(copy_title_cpu_memory(mapped,bytes.data(),width));
                if(unmap_title_gpu_resource(current[i].gpu)!=S_OK)return 1;
            }
            acquire_ms+=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-started).count();
            // The previous frame's packets complete while this frame is recorded.
            if(FAILED(queue->Signal(frame_fence.Get(),++value)) || !retire(previous,value))return 1;
            previous=std::move(current);
        }
        HANDLE idle=CreateEventW(nullptr,FALSE,FALSE,nullptr);
        if(!idle || FAILED(frame_fence->SetEventOnCompletion(value,idle)) || WaitForSingleObject(idle,3000)!=WAIT_OBJECT_0)return 1;
        CloseHandle(idle);if(!retire(previous,value))return 1;
        std::cerr << "queued snapshot lifecycle: " << frames*per_frame << " snapshots, "
                  << acquire_ms*1000/double(frames*per_frame) << " us each\n";
        check(copied,"queued snapshot lifecycle copies each private input");
        forget_title_gpu_pools(device.Get());
    }
    {
        // One real command list reads 43 changing canonical snapshots before its single fence.
        auto* source=static_cast<UINT*>(allocate(256,attributes));if(!source)return 1;
        TitleGpuResource input;ComPtr<ID3D12CommandAllocator> batch_allocator;ComPtr<ID3D12GraphicsCommandList> batch_list;
        ComPtr<ID3D12Fence> batch_fence;ComPtr<ID3D12Resource> output;
        D3D12_HEAP_PROPERTIES heap{};heap.Type=D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC desc{};desc.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;desc.Width=43*4;
        desc.Height=desc.DepthOrArraySize=desc.MipLevels=1;desc.SampleDesc.Count=1;desc.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if(acquire_title_gpu_buffer(source,8,device.Get(),input,D3D12_RESOURCE_FLAG_NONE,true)!=S_OK ||
            FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(&batch_allocator))) ||
            FAILED(device->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,batch_allocator.Get(),nullptr,IID_PPV_ARGS(&batch_list))) ||
            FAILED(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&batch_fence))) ||
            FAILED(device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&desc,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&output))))return 1;
        UINT idle_drains=0,captured_idle=0;source[0]=0x87654321;
        TitleGpuBufferToken snapshot;
        check(copy_title_gpu_batch_input(input,0,4,&captured_idle,&snapshot)==S_OK && captured_idle==source[0] && snapshot.unchanged(),
            "constant snapshot arms a retained page-generation proof before copying canonical bytes");
        TitleGpuBufferToken second_snapshot;
        check(copy_title_gpu_batch_input(input,0,4,&captured_idle,&second_snapshot)==S_OK && captured_idle==source[0] &&
            snapshot.unchanged() && second_snapshot.unchanged() && snapshot.clean_seq==second_snapshot.clean_seq,
            "unchanged copies share the armed generation and still read current canonical bytes");
        source[0]=0x12345678;
        check(!snapshot.unchanged() && !second_snapshot.unchanged(),"a raw CPU write invalidates both retained snapshot proofs");
        check(copy_title_gpu_batch_input(input,0,4,&captured_idle,&snapshot)==S_OK && captured_idle==source[0] && snapshot.unchanged(),
            "a changed constant can rearm its snapshot without accepting the older bytes");
        check(prepare_title_cpu_access(source,4,true)==S_OK && !snapshot.unchanged(),
            "host CPU write preparation invalidates constant snapshots before external I/O");
        set_title_gpu_batch_drain([](void* p){++*static_cast<UINT*>(p);},&idle_drains);
        check(copy_title_gpu_batch_input(input,0,4,&captured_idle)==S_OK && captured_idle==source[0] && !idle_drains,
            "an idle constant-window source copies through CPU ownership without draining unrelated native work");
        void* cpu_owned=nullptr;
        check(map_title_gpu_resource(input,&cpu_owned)==S_OK,"constant-window fixture takes actual CPU ownership");
        captured_idle=0xabcdef01;
        check(copy_title_gpu_batch_input(input,0,4,&captured_idle)==S_FALSE && captured_idle==0xabcdef01,
            "a recorder cannot read another CPU mapping or overwrite its destination on conflict");
        check(unmap_title_gpu_resource(input)==S_OK,"constant-window copy preserves the existing CPU map until its owner unmaps");
        set_title_gpu_batch_drain(nullptr,nullptr);
        std::atomic<bool> requested{false};std::atomic<UINT> notifications{0};std::shared_ptr<void> previous;
        for(UINT epoch=0;epoch<4;++epoch) {
            if(epoch && (FAILED(batch_allocator->Reset()) || FAILED(batch_list->Reset(batch_allocator.Get(),nullptr))))return 1;
            for(UINT i=0;i<43;++i) {
                const UINT desired=100*(epoch/2)+(epoch&1 ? 21-i/2:i/2);
                if(source[0]!=desired)source[0]=desired;
                if(source[1]!=0x12345678)source[1]=0x12345678;
                const bool cache_input=!(epoch==1 && i<2);UINT64 uploaded=UINT64_MAX;
                if(FAILED(begin_title_gpu_buffer(input,batch_list.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,true,queue.Get(),cache_input,&uploaded)) ||
                    set_title_gpu_batch_request(input,&requested,[](void* p){++*static_cast<std::atomic<UINT>*>(p);},&notifications)!=S_OK)return 1;
                const bool reused=cache_input && ((i&1) || (epoch==3 && !i));
                check(uploaded==(reused ? 0:8),"unchanged inputs skip real GPU copies within and across published submissions; disabling the cache still uploads exact bytes");
                if(epoch && !i)previous.reset(); // Retiring an older lease must preserve this active interval.
                batch_list->CopyBufferRegion(output.Get(),i*4,input.resource,0,4);
                if(end_title_gpu_buffer(input,batch_list.Get())!=S_OK)return 1;
                requested=false;UINT captured=0;
                check(copy_title_gpu_batch_input(input,4,4,&captured,&snapshot)==S_OK && captured==0x12345678 && !requested.load() && snapshot.unchanged(),
                    "recorder snapshots retain a page proof without advancing the native upload proof or flushing the batch");
                captured=0xabcdef01;
                check(copy_title_gpu_batch_input(input,7,2,&captured)==E_INVALIDARG && captured==0xabcdef01,
                    "recorder rejects an overflowing input window without modifying its destination");
                if(i==0) {
                    void* cpu=nullptr;requested=false;const auto before=notifications.load();
                    check(map_title_gpu_resource(input,&cpu,false,false)==E_PENDING && !cpu && requested.load(),
                        "CPU observation of a pending batch requests submission without publishing unexecuted bytes");
                    check(notifications==before+1 && map_title_gpu_resource(input,&cpu,false,false)==E_PENDING && notifications==before+1,
                        "pending CPU observations issue one nonblocking consumer wakeup per batch request");
                    check(can_begin_title_gpu_resource(input,batch_list.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,queue.Get())==S_OK &&
                        can_begin_title_gpu_resource(input,list.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,queue.Get())==HRESULT_FROM_WIN32(ERROR_BUSY),
                        "only the owning batch may resume an ended resource interval before its real fence");
                }
            }
            std::shared_ptr<void> lease;TitleGpuResource* resources[]{&input};
            if(FAILED(batch_list->Close()) || prepare_title_gpu_submission(resources,lease)!=S_OK)return 1;
            ID3D12CommandList* commands[]{batch_list.Get()};queue->ExecuteCommandLists(1,commands);
            if(FAILED(queue->Signal(batch_fence.Get(),epoch+1)) || publish_title_gpu_submission(lease,queue.Get(),batch_fence.Get(),epoch+1)!=S_OK)return 1;
            HANDLE done=CreateEventW(nullptr,FALSE,FALSE,nullptr);if(!done)return 1;
            const bool retired=SUCCEEDED(batch_fence->SetEventOnCompletion(epoch+1,done)) && WaitForSingleObject(done,5000)==WAIT_OBJECT_0;
            CloseHandle(done);if(!retired)return 1;
            void* pixels=nullptr;if(FAILED(output->Map(0,nullptr,&pixels)))return 1;
            bool exact=true;for(UINT i=0;i<43;++i)exact=exact && static_cast<UINT*>(pixels)[i]==100*(epoch/2)+(epoch&1 ? 21-i/2:i/2);
            output->Unmap(0,nullptr);
            check(exact,"all 43 GPU reads preserve both unchanged and changed canonical snapshots through one batch fence and buffer reuse");
            previous=std::move(lease);
        }
        previous.reset();
        check(copy_title_gpu_batch_input(input,0,4,&captured_idle,&snapshot)==S_OK && snapshot.unchanged(),
            "constant snapshot proof coexists with the native buffer upload page proof");
        // A GPU writer must invalidate the cached input even if the CPU later
        // restores exactly the bytes held by the older immutable snapshot.
        void* upload_bytes=nullptr;if(FAILED(upload->Map(0,nullptr,&upload_bytes)))return 1;
        std::memset(upload_bytes,0xa7,8);upload->Unmap(0,nullptr);
        TitleGpuResource writer_alias;
        if(acquire_title_gpu_buffer(source,4,device.Get(),writer_alias,D3D12_RESOURCE_FLAG_NONE,true)!=S_OK)return 1;
        if(FAILED(batch_allocator->Reset()) || FAILED(batch_list->Reset(batch_allocator.Get(),nullptr)) ||
            begin_title_gpu_buffer(writer_alias,batch_list.Get(),D3D12_RESOURCE_STATE_COPY_DEST)!=S_OK)return 1;
        check(!snapshot.unchanged(),"a distinct GPU alias invalidates the constant snapshot before recording its writes");
        UINT refused_copy=0;
        check(copy_title_gpu_batch_input(input,0,4,&refused_copy)==S_FALSE,"GPU writable input requires normal synchronization before recorder access");
        batch_list->CopyBufferRegion(writer_alias.resource,0,upload.Get(),0,4);
        if(end_title_gpu_buffer(writer_alias,batch_list.Get())!=S_OK || FAILED(batch_list->Close()))return 1;
        ID3D12CommandList* written_commands[]{batch_list.Get()};queue->ExecuteCommandLists(1,written_commands);
        if(FAILED(queue->Signal(batch_fence.Get(),5)))return 1;
        HANDLE written=CreateEventW(nullptr,FALSE,FALSE,nullptr);if(!written)return 1;
        const bool written_done=SUCCEEDED(batch_fence->SetEventOnCompletion(5,written)) && WaitForSingleObject(written,5000)==WAIT_OBJECT_0;
        CloseHandle(written);if(!written_done || complete_title_gpu_resource(writer_alias,batch_fence.Get(),5)!=S_OK ||
            release_title_gpu_resource(writer_alias,batch_fence.Get(),5)!=S_OK)return 1;
        check(source[0]==0xa7a7a7a7,"intervening GPU writer publishes its actual bytes");
        UINT copied_write=0;
        check(copy_title_gpu_batch_input(input,0,4,&copied_write)==S_OK && copied_write==0xa7a7a7a7,
            "an immutable constant-window copy observes preceding real GPU writes after retirement");
        source[0]=100;source[1]=0x12345678;
        if(FAILED(batch_allocator->Reset()) || FAILED(batch_list->Reset(batch_allocator.Get(),nullptr)) ||
            begin_title_gpu_buffer(input,batch_list.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,true,queue.Get())!=S_OK)return 1;
        batch_list->CopyBufferRegion(output.Get(),0,input.resource,0,4);
        if(end_title_gpu_buffer(input,batch_list.Get())!=S_OK || FAILED(batch_list->Close()))return 1;
        queue->ExecuteCommandLists(1,written_commands);if(FAILED(queue->Signal(batch_fence.Get(),6)))return 1;
        HANDLE reread=CreateEventW(nullptr,FALSE,FALSE,nullptr);if(!reread)return 1;
        const bool reread_done=SUCCEEDED(batch_fence->SetEventOnCompletion(6,reread)) && WaitForSingleObject(reread,5000)==WAIT_OBJECT_0;
        CloseHandle(reread);if(!reread_done || complete_title_gpu_resource(input,batch_fence.Get(),6)!=S_OK)return 1;
        void* reread_bytes=nullptr;if(FAILED(output->Map(0,nullptr,&reread_bytes)))return 1;
        check(*static_cast<UINT*>(reread_bytes)==100,"restored CPU bytes replace a GPU-written image despite matching its older snapshot");
        output->Unmap(0,nullptr);
        check(copy_title_gpu_batch_input(input,0,4,&captured_idle,&snapshot)==S_OK && snapshot.unchanged(),
            "retired GPU contents can establish a fresh constant snapshot proof");
        check(release_title_gpu_resource(input,batch_fence.Get(),6)==S_OK && !snapshot.unchanged(),
            "buffer retirement invalidates retained snapshot proofs without leaking ownership");
        release(source,attributes);
    }
    {
        constexpr UINT64 graphics_attributes=0x64804000;
        auto* canonical=static_cast<BYTE*>(allocate(65536,graphics_attributes));if(!canonical)return 1;
        std::memset(canonical,0x37,65536);TitleGpuResource input;TitleGpuCaptureWatch observation;
        if(acquire_title_gpu_buffer(canonical,4096,device.Get(),input,D3D12_RESOURCE_FLAG_NONE,true)!=S_OK ||
            observe_title_gpu_capture(input,0,std::make_shared<int>(1),observation)!=S_OK)return 1;
        UINT64 before=0,after=0;std::array<BYTE,64> copied{};TitleGpuBufferToken proof;
        if(title_gpu_capture_cpu_generation(observation,before)!=S_OK)return 1;
        bool shared=false;TitleGpuCaptureWatch missing_watch;
        check(title_gpu_capture_shared_pages(observation,observation,shared)==S_OK && shared &&
            title_gpu_capture_shared_pages(observation,missing_watch,shared)==E_INVALIDARG && !shared,
            "capture page sharing requires live observations, including the same canonical view");
        check(title_graphics_cpu_writable(canonical+17,4) && !title_graphics_cpu_writable(canonical+65534,4) && !title_graphics_cpu_writable(nullptr,4),
            "canonical graphics writability survives capture protection without granting access outside the allocation");
        check(copy_title_gpu_batch_input(input,0,copied.size(),copied.data(),&proof)==S_OK &&
            std::all_of(copied.begin(),copied.end(),[](BYTE b){return b==0x37;}),"a recorder can snapshot bytes while capture owns their page observation");
        check(title_gpu_capture_cpu_generation(observation,after)==S_OK && before==after && !proof.unchanged(),
            "snapshot dirty tracking preserves an active capture observer instead of detaching its guard");
        canonical[17]=0x7a;
        check(title_gpu_capture_cpu_generation(observation,after)==S_OK && after>before,
            "the preserved capture guard still observes an actual subsequent CPU write");
        before=after;
        if(rearm_title_gpu_capture(observation)!=S_OK)return 1;
        canonical[18]=0x7b;
        check(title_gpu_capture_cpu_generation(observation,after)==S_OK && after>before,
            "rearming after a represented writer detects a later CPU write on the same page");
        TitleGpuCaptureWriter writer;
        check(title_gpu_capture_writer(observation,writer)==S_OK && writer.thread==GetCurrentThreadId() && writer.instruction && writer.address==canonical+18,
            "a capture CPU generation identifies the actual faulting writer without walking its exception stack");
        TitleGpuResource constant_slice;TitleGpuCaptureWatch small_watch;
        if(acquire_title_gpu_buffer(canonical+128,32,device.Get(),constant_slice,D3D12_RESOURCE_FLAG_NONE,true)!=S_OK ||
            observe_title_gpu_capture(constant_slice,0,std::make_shared<int>(2),small_watch)!=S_OK)return 1;
        std::array<BYTE,32> before_small{},after_small{};UINT64 small_before=0,small_after=0;
        if(copy_title_gpu_batch_input(constant_slice,0,32,before_small.data())!=S_OK || title_gpu_capture_cpu_generation(small_watch,small_before)!=S_OK ||
            rearm_title_gpu_capture(small_watch)!=S_OK)return 1;
        canonical[256]=0x79; // An allocator header outside this constant shares its physical page.
        check(title_gpu_capture_cpu_generation(small_watch,small_after)==S_OK && small_after>small_before &&
            copy_title_gpu_batch_input(constant_slice,0,32,after_small.data())==S_OK && before_small==after_small,
            "a neighboring CPU write changes the page epoch while the exact constant input remains unchanged");
        if(rearm_title_gpu_capture(small_watch)!=S_OK)return 1;
        canonical[128]=0x7a;
        check(copy_title_gpu_batch_input(constant_slice,0,32,after_small.data())==S_OK && before_small!=after_small,
            "a write inside the constant changes the consumed bytes instead of receiving a neighbor-write exemption");
        ComPtr<ID3D12Fence> small_retired;
        if(FAILED(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&small_retired))))return 1;
        std::vector<std::uint8_t> native_input;
        check(snapshot_title_gpu_buffer_input(constant_slice,native_input)==S_FALSE && native_input.empty(),
            "canonical bytes alone never establish an immutable native input proof");
        for(UINT pass=0;pass<4;++pass) {
            if(pass==2)canonical[256]=0x6b;
            if(pass==3){canonical[128]=0x6c;after_small[0]=0x6c;}
            if(FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(),nullptr)) ||
                begin_title_gpu_buffer(constant_slice,list.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,true,queue.Get())!=S_OK)return 1;
            check(snapshot_title_gpu_buffer_input(constant_slice,native_input)==S_OK &&
                native_input.size()==after_small.size() && !std::memcmp(native_input.data(),after_small.data(),after_small.size()),
                "small read-only proof follows actual uploads, native reuse, neighboring writes and changed data");
            list->CopyBufferRegion(readback.Get(),0,constant_slice.resource,constant_slice.offset,32);
            if(end_title_gpu_buffer(constant_slice,list.Get())!=S_OK || FAILED(list->Close()))return 1;
            queue->ExecuteCommandLists(1,lists);
            if(FAILED(queue->Signal(small_retired.Get(),pass+1)) || FAILED(small_retired->SetEventOnCompletion(pass+1,nullptr)) ||
                complete_title_gpu_resource(constant_slice,small_retired.Get(),pass+1)!=S_OK)return 1;
            void* result=nullptr;if(FAILED(readback->Map(0,nullptr,&result)))return 1;
            check(!std::memcmp(result,after_small.data(),32),"immutable input evidence matches every byte read by the real GPU");
            const D3D12_RANGE no_write{0,0};readback->Unmap(0,&no_write);
        }
        small_watch.state.reset();
        if(release_title_gpu_resource(constant_slice,small_retired.Get(),4)!=S_OK)return 1;
        observation.state.reset();ComPtr<ID3D12Fence> retired;
        if(FAILED(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&retired))) ||
            release_title_gpu_resource(input,retired.Get(),0)!=S_OK)return 1;
        release(canonical,graphics_attributes);
    }
    for(const SIZE_T bytes:{SIZE_T(16),SIZE_T(127),SIZE_T(4096),SIZE_T(4113),SIZE_T(65543),SIZE_T(4u<<20)}) {
        constexpr UINT64 graphics_attributes=0x64804000;
        auto* owned=static_cast<BYTE*>(allocate(2*bytes+65536,graphics_attributes));if(!owned)return 1;
        auto* first=reinterpret_cast<BYTE*>(((reinterpret_cast<std::uintptr_t>(owned)+65535)&~std::uintptr_t(65535))+13);
        auto* shared=first+(bytes>4096 ? bytes-4096:bytes/2);
        std::memset(first,0x31,2*bytes);
        TitleGpuResource left,right;
        ComPtr<ID3D12Fence> tracking_fence;
        if(FAILED(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&tracking_fence))))return 1;
        if(acquire_title_gpu_buffer(first,bytes,device.Get(),left,D3D12_RESOURCE_FLAG_NONE,true)!=S_OK ||
            acquire_title_gpu_buffer(shared,bytes,device.Get(),right,D3D12_RESOURCE_FLAG_NONE,true)!=S_OK)return 1;
        const auto read=[&](TitleGpuResource& resource,BYTE expected,UINT64 expected_upload) {
            UINT64 uploaded=UINT64_MAX;
            if(FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(),nullptr)) ||
                begin_title_gpu_buffer(resource,list.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,true,queue.Get(),true,&uploaded)!=S_OK)return false;
            list->CopyBufferRegion(readback.Get(),0,resource.resource,0,4);
            if(end_title_gpu_buffer(resource,list.Get())!=S_OK || FAILED(list->Close()))return false;
            queue->ExecuteCommandLists(1,lists);const UINT64 value=tracking_fence->GetCompletedValue()+1;
            HANDLE done=CreateEventW(nullptr,FALSE,FALSE,nullptr);if(!done)return false;
            HRESULT result=queue->Signal(tracking_fence.Get(),value);
            if(SUCCEEDED(result))result=tracking_fence->SetEventOnCompletion(value,done);
            const bool completed=SUCCEEDED(result) && WaitForSingleObject(done,5000)==WAIT_OBJECT_0;CloseHandle(done);
            if(!completed || complete_title_gpu_resource(resource,tracking_fence.Get(),value)!=S_OK)return false;
            void* mapped=nullptr;const D3D12_RANGE range{0,4};if(FAILED(readback->Map(0,&range,&mapped)))return false;
            const bool exact=*static_cast<BYTE*>(mapped)==expected;const D3D12_RANGE no_write{0,0};readback->Unmap(0,&no_write);
            return exact && (expected_upload==UINT64_MAX || uploaded==expected_upload);
        };
        if(!read(left,0x31,bytes) || !read(right,0x31,bytes)){check(false,"buffer size matrix initializes both GPU snapshots");return 1;}
        if(bytes==4096) {
            std::array<BYTE,640> initial;initial.fill(0x31);
            check(prepare_title_cpu_access(first,initial.size(),true)==S_OK,"buffer initialization first prepares its destination");
            TitleGpuBufferToken rearmed;UINT captured=0;
            check(copy_title_gpu_batch_input(left,2304,sizeof captured,&captured,&rearmed)==S_OK && rearmed.unchanged(),
                "another recorder can legally rearm a shared page after CPU preparation");
            MEMORY_BASIC_INFORMATION after{};
            check(VirtualQuery(first,&after,sizeof after) && after.Protect==PAGE_READONLY,"the rearmed snapshot protects the pending initialization destination");
            SetLastError(0x1456);
            const auto copied=copy_title_cpu_memory(first,initial.data(),initial.size());
            check(copied==S_OK && GetLastError()==0x1456 && !rearmed.unchanged() &&
                !std::memcmp(first,initial.data(),initial.size()) && first[640]==0x31,
                "CPU initialization survives page rearming, invalidates the snapshot and preserves neighboring bytes");
            check(copy_title_cpu_memory(first,reinterpret_cast<void*>(1),16)==E_INVALIDARG &&
                copy_title_cpu_memory(reinterpret_cast<void*>(1),initial.data(),16)==E_INVALIDARG &&
                copy_title_cpu_memory(nullptr,nullptr,0)==S_OK,"CPU copy rejects invalid addresses and accepts an empty range");
            if(!read(left,0x31,UINT64_MAX) || !read(right,0x31,UINT64_MAX))return 1;
        }
        MEMORY_BASIC_INFORMATION protection{};
        check(VirtualQuery(shared,&protection,sizeof protection) && protection.Protect==PAGE_READONLY,
            "overlapping buffer inputs actually arm write tracking on their shared physical page");
        if(release_title_gpu_resource(left,tracking_fence.Get(),tracking_fence->GetCompletedValue())!=S_OK)return 1;
        shared[0]=0x69;
        const auto shared_end=(std::min)((reinterpret_cast<std::uintptr_t>(first+bytes)+4095)&~std::uintptr_t(4095),reinterpret_cast<std::uintptr_t>(shared+bytes));
        check(read(right,0x69,shared_end-reinterpret_cast<std::uintptr_t>(shared)),
            "retiring one buffer preserves CPU write invalidation for another buffer sharing its page");
        if(release_title_gpu_resource(right,tracking_fence.Get(),tracking_fence->GetCompletedValue())!=S_OK)return 1;
        TitleGpuResource buffered,watched;
        if(acquire_title_gpu_buffer(first,bytes,device.Get(),buffered,D3D12_RESOURCE_FLAG_NONE,true)!=S_OK ||
            !read(buffered,0x31,bytes))return 1;
        TitleTextureLayout image;image.bytes=128;image.alignment=16;image.demand_coherence=true;
        image.context=std::make_shared<LinearTextureFixture>();image.copy=linear_texture_copy;
        auto& desc=image.resource_desc;desc.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width=8;desc.Height=4;desc.DepthOrArraySize=desc.MipLevels=1;
        desc.Format=DXGI_FORMAT_R8G8B8A8_UNORM;desc.SampleDesc.Count=1;
        if(acquire_title_gpu_texture(first-13,image,device.Get(),watched)!=S_OK || FAILED(allocator->Reset()) ||
            FAILED(list->Reset(allocator.Get(),nullptr)) || begin_title_gpu_texture(watched,list.Get(),
                D3D12_RESOURCE_STATE_COPY_SOURCE,false,nullptr,true,queue.Get())!=S_OK ||
            end_title_gpu_texture(watched,list.Get())!=S_OK || FAILED(list->Close())){check(false,"buffer size matrix initializes an overlapping texture watch");return 1;}
        queue->ExecuteCommandLists(1,lists);const UINT64 value=tracking_fence->GetCompletedValue()+1;
        if(FAILED(queue->Signal(tracking_fence.Get(),value)) || FAILED(tracking_fence->SetEventOnCompletion(value,nullptr)) ||
            complete_title_gpu_resource(watched,tracking_fence.Get(),value)!=S_OK || !read(buffered,0x31,UINT64_MAX))return 1;
        first[0]=0x73;
        check(read(buffered,0x73,bytes) && VirtualQuery(first,&protection,sizeof protection) && protection.Protect==PAGE_READONLY,
            "invalidating a texture immediately rearms its overlapping buffer and uploads the CPU-written bytes");
        if(release_title_gpu_resource(watched,tracking_fence.Get(),tracking_fence->GetCompletedValue())!=S_OK)return 1;
        UINT64 next_upload=0;
        if(bytes>8192) {
            first[8192]=0x7a;
            check(first[8192]==0x7a,"suspending a buffer tracker restores access outside the overlapping texture page too");
            const auto dirty_start=reinterpret_cast<std::uintptr_t>(first+8192)&~std::uintptr_t(4095);
            next_upload=(std::min)(dirty_start+4096,reinterpret_cast<std::uintptr_t>(first)+bytes)-
                (std::max)(dirty_start,reinterpret_cast<std::uintptr_t>(first));
        }
        check(read(buffered,0x73,next_upload) && VirtualQuery(first,&protection,sizeof protection) && protection.Protect==PAGE_READONLY,
            "retiring an invalidated texture preserves the rearmed buffer and uploads only later CPU-written pages");
        if(bytes==127) {
            wchar_t temporary[MAX_PATH]{},name[MAX_PATH]{};
            if(!GetTempPathW(MAX_PATH,temporary) || !GetTempFileNameW(temporary,L"xbp",0,name))return 1;
            HANDLE file=CreateFileW(name,GENERIC_READ|GENERIC_WRITE,0,nullptr,OPEN_EXISTING,
                FILE_ATTRIBUTE_TEMPORARY|FILE_FLAG_DELETE_ON_CLOSE,nullptr);
            if(file==INVALID_HANDLE_VALUE){DeleteFileW(name);return 1;}
            BYTE byte=0x8c;DWORD transferred=0;
            const auto kernel_read=reinterpret_cast<decltype(&ReadFile)>(resolve_kernelx({"kernelx.dll","ReadFile",0}));
            const bool written=WriteFile(file,&byte,1,&transferred,nullptr) && SetFilePointer(file,0,nullptr,FILE_BEGIN)==0;
            const bool read_into_input=written && kernel_read && kernel_read(file,first,1,&transferred,nullptr) && transferred==1;
            CloseHandle(file);
            check(read_into_input && read(buffered,0x8c,bytes),"kernel I/O invalidates a page-tracked buffer before writing through its protected CPU mapping");
            *static_cast<volatile BYTE*>(first)=0x8c;
            check(read(buffered,0x8c,bytes),"same-value CPU writes still advance shared page generations");
        }
        if(release_title_gpu_resource(buffered,tracking_fence.Get(),tracking_fence->GetCompletedValue())!=S_OK)return 1;
        release(owned,graphics_attributes);
        if(bytes==127) {
            auto* remapped=static_cast<BYTE*>(virtual_allocate(nullptr,65536,0x30002000,PAGE_READWRITE));
            if(!remapped || virtual_allocate(remapped,65536,0x30001000,PAGE_READWRITE)!=remapped)return 1;
            remapped[13]=0x41;TitleGpuResource span;
            if(acquire_title_gpu_buffer(remapped+13,bytes,device.Get(),span,D3D12_RESOURCE_FLAG_NONE,true)!=S_OK ||
                !read(span,0x41,bytes))return 1;
            TitleGpuCaptureWatch remapped_watch;auto remapped_owner=std::make_shared<int>(1);
            if(observe_title_gpu_capture(span,0,remapped_owner,remapped_watch)!=S_OK)return 1;
            check(virtual_free(remapped,65536,MEM_DECOMMIT)!=FALSE,"an idle cached buffer permits decommitting its graphics span");
            check(!title_graphics_cpu_writable(remapped+13,4),"decommitted labels never inherit the reservation's former writable protection");
            UINT64 remapped_generation=UINT64_MAX;std::vector<TitleGpuCaptureSpan> remapped_snapshot;
            bool shared_remap=true;
            check(title_gpu_capture_shared_pages(remapped_watch,remapped_watch,shared_remap)==HRESULT_FROM_WIN32(ERROR_REVISION_MISMATCH) && !shared_remap,
                "page sharing never revives an observation invalidated by decommit");
            check(rearm_title_gpu_capture(remapped_watch)==HRESULT_FROM_WIN32(ERROR_REVISION_MISMATCH),"rearm rejects a decommitted capture observation");
            check(title_gpu_capture_cpu_generation(remapped_watch,remapped_generation)==HRESULT_FROM_WIN32(ERROR_REVISION_MISMATCH) &&
                snapshot_title_gpu_capture_observed(remapped_watch,remapped_snapshot,65536,remapped_generation)==HRESULT_FROM_WIN32(ERROR_REVISION_MISMATCH) &&
                remapped_generation==UINT64_MAX && remapped_snapshot.empty(),
                "decommit invalidates capture tokens before publishing a generation or any bytes");
            check(FAILED(can_begin_title_gpu_resource(span,list.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,queue.Get())),
                "a cached input never makes an uncommitted buffer usable");
            if(virtual_allocate(remapped,65536,0x30001000,PAGE_READWRITE)!=remapped)return 1;
            remapped[13]=0x92;
            check(title_gpu_capture_cpu_generation(remapped_watch,remapped_generation)==HRESULT_FROM_WIN32(ERROR_REVISION_MISMATCH) &&
                observe_title_gpu_capture(span,0,remapped_owner,remapped_watch)==S_OK &&
                title_gpu_capture_cpu_generation(remapped_watch,remapped_generation)==S_OK,
                "recommit requires a fresh capture observation instead of reviving the old physical mapping");
            remapped_watch.state.reset();
            check(read(span,0x92,bytes),"recommitting buffer pages invalidates their old native image and write-watch generations");
            if(release_title_gpu_resource(span,tracking_fence.Get(),tracking_fence->GetCompletedValue())!=S_OK ||
                !virtual_free(remapped,0,MEM_RELEASE))return 1;
            auto* mixed=static_cast<BYTE*>(virtual_allocate(nullptr,131072,0x30002000,PAGE_READWRITE));
            auto* alias=static_cast<BYTE*>(virtual_allocate(nullptr,65536,0x30002000,PAGE_READWRITE));
            const UINT physical_page=511;
            if(!mixed || !alias || map_title_esram(1,mixed,1,&physical_page)!=S_OK ||
                map_title_esram(1,alias,1,&physical_page)!=S_OK ||
                virtual_allocate(mixed+65536,65536,0x30001000,PAGE_READWRITE)!=mixed+65536)return 1;
            auto* boundary=mixed+65536-16;std::array<BYTE,16> saved{};
            std::memcpy(saved.data(),boundary,saved.size());std::memset(boundary,0x31,32);
            if(acquire_title_gpu_buffer(boundary,32,device.Get(),span,D3D12_RESOURCE_FLAG_NONE,true)!=S_OK ||
                !read(span,0x31,32))return 1;
            check(VirtualQuery(boundary,&protection,sizeof protection) && protection.Protect==PAGE_READWRITE,
                "mixed ESRAM and DDR inputs retain the physical-alias-safe path");
            alias[65536-16]=0x69;
            check(read(span,0x69,32),"a CPU edit through an ESRAM alias refreshes a mixed buffer's native input");
            if(release_title_gpu_resource(span,tracking_fence.Get(),tracking_fence->GetCompletedValue())!=S_OK)return 1;
            std::memcpy(boundary,saved.data(),saved.size());
            // One queued registration spans two virtual copies of the same physical page.
            auto* repeated=static_cast<BYTE*>(virtual_allocate(nullptr,2*65536,0x30002000,PAGE_READWRITE));
            const UINT duplicate[]{physical_page,physical_page};
            TitleGpuCaptureWatch repeated_watch;
            auto repeated_owner=std::make_shared<int>(0);
            UINT64 old_epoch=0,new_epoch=0;
            if(!repeated || map_title_esram(1,repeated,2,duplicate)!=S_OK ||
                acquire_title_gpu_buffer(repeated,2*65536,device.Get(),span,D3D12_RESOURCE_FLAG_NONE,true)!=S_OK ||
                observe_title_gpu_capture(span,0,repeated_owner,repeated_watch)!=S_OK ||
                title_gpu_capture_cpu_generation(repeated_watch,old_epoch)!=S_OK)return 1;
            const BYTE prior=alias[0];
            *static_cast<volatile BYTE*>(alias)=BYTE(prior^0xff);
            check(title_gpu_capture_cpu_generation(repeated_watch,new_epoch)==S_OK && new_epoch==old_epoch+1 &&
                repeated[0]==BYTE(prior^0xff) && repeated[65536]==repeated[0],
                "one CPU edit increments a repeated physical page's generation exactly once");
            alias[0]=prior;
            repeated_watch.state.reset();
            if(release_title_gpu_resource(span,tracking_fence.Get(),tracking_fence->GetCompletedValue())!=S_OK ||
                !virtual_free(repeated,0,MEM_RELEASE))return 1;
            if(!virtual_free(mixed,0,MEM_RELEASE) || !virtual_free(alias,0,MEM_RELEASE))return 1;
        }
    }
    // Independent reverse-order map, padded rows, raw float payloads, CPU edits
    // and a GPU-authored replacement check both directions without XG reuse.
    for(const auto format:{DXGI_FORMAT_R32_FLOAT,DXGI_FORMAT_B8G8R8A8_UNORM,DXGI_FORMAT_R8_UNORM,DXGI_FORMAT_R8_UINT,DXGI_FORMAT_A8_UNORM}) {
        constexpr UINT width=31,height=17,count=width*height;
        const UINT element=format==DXGI_FORMAT_R32_FLOAT || format==DXGI_FORMAT_B8G8R8A8_UNORM ? 4:1;
        const SIZE_T bytes=count*element*2+33;
        std::vector<UINT32> offsets(count);
        for(UINT i=0;i<count;++i)offsets[i]=16+(count-1-i)*element*2;
        D3D12_RESOURCE_DESC image_desc{};image_desc.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        image_desc.Width=width;image_desc.Height=height;image_desc.DepthOrArraySize=image_desc.MipLevels=1;image_desc.Format=format;image_desc.SampleDesc.Count=1;
        D3D12_HEAP_PROPERTIES image_heap{};image_heap.Type=D3D12_HEAP_TYPE_DEFAULT;
        ComPtr<ID3D12Resource> image;
        if(FAILED(device->CreateCommittedResource(&image_heap,D3D12_HEAP_FLAG_NONE,&image_desc,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&image))))return 1;
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
        device->GetCopyableFootprints(&image_desc,0,1,0,&footprint,nullptr,nullptr,nullptr);
        TextureLayoutTransfer transfer;
        const auto initialized=transfer.initialize(device.Get(),offsets,width,height,footprint,bytes);
        if(initialized!=S_OK)std::cerr<<"layout transfer HRESULT 0x"<<std::hex<<initialized<<std::dec<<'\n';
        check(initialized==S_OK,"exact GPU layout transfer initializes for a bounded validated map");if(initialized!=S_OK)return 1;
        auto invalid=offsets;invalid[1]=invalid[0];TextureLayoutTransfer duplicate;
        check(duplicate.initialize(device.Get(),invalid,width,height,footprint,bytes)==HRESULT_FROM_WIN32(ERROR_INVALID_DATA),"duplicate offsets are rejected before a racy GPU scatter");
        if(element==4) {
            invalid=offsets;invalid[0]+=1;TextureLayoutTransfer unaligned;
            check(unaligned.initialize(device.Get(),invalid,width,height,footprint,bytes)==HRESULT_FROM_WIN32(ERROR_INVALID_DATA),
                "GPU layout rejects misaligned offsets before publication");
        }
        invalid=offsets;invalid[0]=UINT(bytes);TextureLayoutTransfer outside;
        check(outside.initialize(device.Get(),invalid,width,height,footprint,bytes)==HRESULT_FROM_WIN32(ERROR_INVALID_DATA),"GPU layout rejects out-of-range offsets before publication");
        ComPtr<ID3D12Fence> layout_fence;if(FAILED(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&layout_fence))))return 1;
        for(UINT iteration=0;iteration<3;++iteration) {
            const bool full_overwrite=iteration==2;
            std::vector<unsigned char> canonical(bytes,static_cast<unsigned char>(0x5a+iteration));std::vector<UINT32> pixels(count);
            for(UINT i=0;i<count;++i){pixels[i]=element==1 ? (i*37+iteration*17)&255u:i==0?0x7fc00001u:i==1?0x80000000u:0xa3b40000u+iteration*count+i;std::memcpy(canonical.data()+offsets[i],&pixels[i],element);}
            if(FAILED(transfer.prepare(canonical.data(),full_overwrite)) || FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(),nullptr)))return 1;
            if(!full_overwrite){transfer.detile(list.Get(),image.Get());barrier(list.Get(),image.Get(),D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_COPY_SOURCE);}
            D3D12_TEXTURE_COPY_LOCATION from{},to{};from.pResource=image.Get();from.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            to.pResource=readback.Get();to.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;to.PlacedFootprint=footprint;
            if(!full_overwrite)list->CopyTextureRegion(&to,0,0,0,&from,nullptr);
            auto expected=canonical;
            if(iteration) {
                if(FAILED(upload->Map(0,nullptr,&mapped)))return 1;
                for(UINT y=0;y<height;++y)for(UINT x=0;x<width;++x){UINT value=element==1 ? ((y*width+x)*53+iteration*7)&255u:0x7f800000u^(y*width+x);std::memcpy(static_cast<unsigned char*>(mapped)+SIZE_T(y)*footprint.Footprint.RowPitch+x*element,&value,element);std::memcpy(expected.data()+offsets[y*width+x],&value,element);if(full_overwrite)pixels[y*width+x]=value;}
                upload->Unmap(0,nullptr);from.pResource=upload.Get();from.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;from.PlacedFootprint=footprint;
                to.pResource=image.Get();to.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;to.SubresourceIndex=0;
                if(!full_overwrite)barrier(list.Get(),image.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_COPY_DEST);
                list->CopyTextureRegion(&to,0,0,0,&from,nullptr);
                barrier(list.Get(),image.Get(),D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_COPY_SOURCE);
                if(full_overwrite){from.pResource=image.Get();from.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;from.SubresourceIndex=0;
                    to.pResource=readback.Get();to.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;to.PlacedFootprint=footprint;list->CopyTextureRegion(&to,0,0,0,&from,nullptr);}
            }
            transfer.retile(list.Get(),image.Get());barrier(list.Get(),image.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_COPY_DEST);
            if(FAILED(list->Close()))return 1;queue->ExecuteCommandLists(1,lists);
            HANDLE ready=CreateEventW(nullptr,FALSE,FALSE,nullptr);if(!ready)return 1;
            hr=queue->Signal(layout_fence.Get(),iteration+1);if(SUCCEEDED(hr))hr=layout_fence->SetEventOnCompletion(iteration+1,ready);
            const bool done=SUCCEEDED(hr)&&WaitForSingleObject(ready,3000)==WAIT_OBJECT_0;CloseHandle(ready);if(!done)return 1;
            if(FAILED(readback->Map(0,nullptr,&mapped)))return 1;bool exact=true;
            for(UINT y=0;y<height;++y)for(UINT x=0;x<width;++x){UINT value=0;std::memcpy(&value,static_cast<unsigned char*>(mapped)+SIZE_T(y)*footprint.Footprint.RowPitch+x*element,element);exact=exact&&value==pixels[y*width+x];}
            readback->Unmap(0,nullptr);check(exact,"GPU detile preserves all raw texel bits and refreshes CPU changes");
            if(FAILED(transfer.readback()->Map(0,nullptr,&mapped)))return 1;
            check(!std::memcmp(mapped,expected.data(),bytes),"GPU retile preserves raw GPU writes and every canonical padding/guard byte");transfer.readback()->Unmap(0,nullptr);
        }
    }
    const auto texture_fixture = [&](TitleTextureLayout layout, UINT block, UINT bytes_per_block, UINT64 signal,
                                     LinearTextureFixture* injected, bool packed_uav=false) -> bool {
        const auto& d = layout.resource_desc;
        auto* storage = static_cast<unsigned char*>(allocate(layout.bytes + layout.alignment + 32, attributes));
        if (!storage) return false;
        std::memset(storage, 0x5a, layout.bytes + layout.alignment + 32);
        const auto aligned = (reinterpret_cast<std::uintptr_t>(storage) + 16 + layout.alignment - 1) & ~(layout.alignment - 1);
        auto* canonical = reinterpret_cast<unsigned char*>(aligned);
        const UINT mips = d.MipLevels;
        const UINT mutation_mip = mips > 1 ? 1 : 0;
        std::vector<std::vector<unsigned char>> expected(mips);
        for (UINT mip = 0; mip < mips; ++mip) {
            const UINT columns = ((std::max)(1u, static_cast<UINT>(d.Width) >> mip) + block - 1) / block;
            const UINT rows = ((std::max)(1u, d.Height >> mip) + block - 1) / block;
            const UINT depth = d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? (std::max)(1u, UINT(d.DepthOrArraySize) >> mip) : 1;
            expected[mip].resize(columns * rows * depth * bytes_per_block);
            for (UINT i = 0; i < expected[mip].size(); ++i) expected[mip][i] = static_cast<unsigned char>(0x39 + mip * 11 + i % 17);
            if (FAILED(layout.copy(layout.context.get(), true, expected[mip].data(), canonical, mip,
                columns * bytes_per_block, columns * rows * bytes_per_block,nullptr))) return false;
        }
        if(original_xg && d.Format==DXGI_FORMAT_R32_TYPELESS && layout.guest_descriptor[0]) {
            const SIZE_T depth_base=SIZE_T(layout.guest_descriptor[0])<<8;
            if(depth_base>layout.bytes)return false;
            std::vector<BYTE> actual(expected[0].size(),0x7e);
            const UINT pitch=UINT(d.Width)*4,slice=pitch*d.Height;
            for(const bool varying:{false,true}) {
                for(SIZE_T at=0;at<depth_base;at+=4) {
                    const UINT32 word=varying ? ((0x2000u+UINT(at/4)%0x1000)<<18)|((UINT(at/4)%0x1000)<<4)|15u : UINT_MAX;
                    std::memcpy(canonical+at,&word,4);
                }
                check(layout.copy(layout.context.get(),false,actual.data(),canonical,0,pitch,slice,nullptr)==S_OK && actual==expected[0],
                    "expanded ZMask preserves original depth bits with all-ones and varying HiZ bounds");
            }
            UINT32 compressed=0xfffffffeu;std::memcpy(canonical,&compressed,4);
            std::fill(actual.begin(),actual.end(),0x7e);
            check(layout.copy(layout.context.get(),false,actual.data(),canonical,0,pitch,slice,nullptr)==DXGI_ERROR_UNSUPPORTED &&
                std::all_of(actual.begin(),actual.end(),[](BYTE value){return value==0x7e;}),
                "unimplemented compressed ZMask still rejects before changing destination pixels");
            compressed=UINT_MAX;std::memcpy(canonical,&compressed,4);
            // The integration fixture below uploads these non-default expanded bounds to the real GPU.
        }
        const std::vector<unsigned char> preimage(canonical, canonical + layout.bytes);
        TitleGpuResource texture, alias;
        HRESULT hr = acquire_title_gpu_texture(canonical, layout, device.Get(), texture);
        std::cout << "texture binding format=" << d.Format << " bytes=" << layout.bytes << " hr=0x" << std::hex << hr << std::dec << '\n';
        if (FAILED(hr)) return false;
        hr = acquire_title_gpu_buffer(canonical, layout.bytes, device.Get(), alias, D3D12_RESOURCE_FLAG_NONE, true);
        if (FAILED(hr)) return false;
        check(texture.resource != alias.resource && texture.canonical_offset == alias.canonical_offset,
              "texture and buffer representations retain the same canonical range independently");
        if (FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(), nullptr))) return false;
        check(begin_title_gpu_buffer(texture, list.Get(), D3D12_RESOURCE_STATE_COPY_DEST) == E_INVALIDARG,
              "texture cannot bypass its layout conversion through the buffer path");
        const bool render_target = (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0;
        const bool depth_target = (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0;
        const bool integer_target=!render_target && !depth_target && (d.Flags&D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) &&
            (d.Format==DXGI_FORMAT_R8_TYPELESS || d.Format==DXGI_FORMAT_R10G10B10A2_TYPELESS);
        hr = begin_title_gpu_texture(texture, list.Get(), depth_target ? D3D12_RESOURCE_STATE_DEPTH_WRITE :
            render_target ? D3D12_RESOURCE_STATE_RENDER_TARGET : integer_target ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_COPY_DEST);
        if (FAILED(hr)) return false;
        check(begin_title_gpu_buffer(alias, list.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE) == HRESULT_FROM_WIN32(ERROR_BUSY),
              "buffer alias cannot race a native texture using the same canonical bytes");
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT mutation{};
        UINT rows = 0; UINT64 row_bytes = 0, total = 0;
        device->GetCopyableFootprints(&d, mutation_mip, 1, 0, &mutation, &rows, &row_bytes, &total);
        void* data = nullptr;
        if (FAILED(upload->Map(0, nullptr, &data))) return false;
        check(UINT64(mutation.Footprint.RowPitch) * rows * mutation.Footprint.Depth <= upload->GetDesc().Width,
              "independent mutation fits its bounded upload fixture");
        if (UINT64(mutation.Footprint.RowPitch) * rows * mutation.Footprint.Depth > upload->GetDesc().Width) return false;
        std::memset(data, 0xa7, mutation.Footprint.RowPitch * rows * mutation.Footprint.Depth);
        upload->Unmap(0, nullptr);
        D3D12_TEXTURE_COPY_LOCATION source{};
        source.pResource = upload.Get(); source.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; source.PlacedFootprint = mutation;
        D3D12_TEXTURE_COPY_LOCATION destination{};
        destination.pResource = texture.resource; destination.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; destination.SubresourceIndex = mutation_mip;
        ComPtr<ID3D12DescriptorHeap> render_heap, clear_gpu_heap;
        if (depth_target) {
            const D3D12_DESCRIPTOR_HEAP_DESC heap{D3D12_DESCRIPTOR_HEAP_TYPE_DSV,1,D3D12_DESCRIPTOR_HEAP_FLAG_NONE,0};
            if (FAILED(device->CreateDescriptorHeap(&heap,IID_PPV_ARGS(&render_heap)))) return false;
            D3D12_DEPTH_STENCIL_VIEW_DESC view{};
            view.Format = d.Format==DXGI_FORMAT_R16_TYPELESS ? DXGI_FORMAT_D16_UNORM : DXGI_FORMAT_D32_FLOAT; view.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
            view.Texture2D.MipSlice = mutation_mip;
            device->CreateDepthStencilView(texture.resource,&view,render_heap->GetCPUDescriptorHandleForHeapStart());
            list->ClearDepthStencilView(render_heap->GetCPUDescriptorHandleForHeapStart(),D3D12_CLEAR_FLAG_DEPTH,.25f,0,0,nullptr);
        } else if (render_target) {
            const D3D12_DESCRIPTOR_HEAP_DESC heap{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
            if (FAILED(device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&render_heap)))) return false;
            D3D12_RENDER_TARGET_VIEW_DESC view{};
            view.Format = d.Format==DXGI_FORMAT_R8_TYPELESS ? DXGI_FORMAT_R8_UNORM :
                d.Format==DXGI_FORMAT_R10G10B10A2_TYPELESS ? DXGI_FORMAT_R10G10B10A2_UNORM : d.Format;
            view.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D; view.Texture2D.MipSlice = mutation_mip;
            device->CreateRenderTargetView(texture.resource, &view, render_heap->GetCPUDescriptorHandleForHeapStart());
            constexpr UINT packed = 0xa7a7a7a7;
            float color[]{float(packed & 1023) / 1023, float((packed >> 10) & 1023) / 1023,
                float((packed >> 20) & 1023) / 1023, float(packed >> 30) / 3};
            if (d.Format == DXGI_FORMAT_B8G8R8A8_UNORM || d.Format==DXGI_FORMAT_R8_TYPELESS) std::fill(std::begin(color),std::end(color),167.f/255.f);
            list->ClearRenderTargetView(render_heap->GetCPUDescriptorHandleForHeapStart(), color, 0, nullptr);
        } else if (integer_target) {
            D3D12_DESCRIPTOR_HEAP_DESC heap{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,1,D3D12_DESCRIPTOR_HEAP_FLAG_NONE,0};
            if (FAILED(device->CreateDescriptorHeap(&heap,IID_PPV_ARGS(&render_heap)))) return false;
            heap.Flags=D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
            if (FAILED(device->CreateDescriptorHeap(&heap,IID_PPV_ARGS(&clear_gpu_heap)))) return false;
            D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
            view.Format=packed_uav ? DXGI_FORMAT_R32_UINT : d.Format==DXGI_FORMAT_R8_TYPELESS ? DXGI_FORMAT_R8_UINT : DXGI_FORMAT_R10G10B10A2_UINT;
            view.ViewDimension=D3D12_UAV_DIMENSION_TEXTURE2D; view.Texture2D.MipSlice=mutation_mip;
            device->CreateUnorderedAccessView(texture.resource,nullptr,&view,render_heap->GetCPUDescriptorHandleForHeapStart());
            device->CopyDescriptorsSimple(1,clear_gpu_heap->GetCPUDescriptorHandleForHeapStart(),render_heap->GetCPUDescriptorHandleForHeapStart(),heap.Type);
            auto* bound_heap=clear_gpu_heap.Get(); list->SetDescriptorHeaps(1,&bound_heap);
            constexpr UINT packed=0xa7a7a7a7;
            const bool narrow=view.Format==DXGI_FORMAT_R8_UINT;
            const UINT values[]{packed_uav ? packed : narrow ? 167u : packed&1023,narrow ? 167u : (packed>>10)&1023,narrow ? 167u : (packed>>20)&1023,narrow ? 167u : packed>>30};
            list->ClearUnorderedAccessViewUint(clear_gpu_heap->GetGPUDescriptorHandleForHeapStart(),render_heap->GetCPUDescriptorHandleForHeapStart(),texture.resource,values,0,nullptr);
        } else list->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
        std::fill(expected[mutation_mip].begin(), expected[mutation_mip].end(), 0xa7);
        if (depth_target) {
            const float cleared = .25f;
            const UINT16 d16=16384;
            const bool narrow=d.Format==DXGI_FORMAT_R16_TYPELESS;
            for (SIZE_T offset=0;offset<expected[mutation_mip].size();offset+=narrow ? 2 : 4)
                std::memcpy(expected[mutation_mip].data()+offset,narrow ? static_cast<const void*>(&d16) : &cleared,narrow ? 2 : 4);
        }
        if (FAILED(end_title_gpu_texture(texture, list.Get())) || FAILED(list->Close())) return false;
        queue->ExecuteCommandLists(1, lists);
        check(complete_title_gpu_resource(texture, fence.Get(), signal) == E_PENDING,
              "texture completion requires its actual GPU readback fence");
        const auto wait_for = [&](UINT64 value) {
            HANDLE ready = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (!ready) return false;
            HRESULT done = queue->Signal(fence.Get(), value);
            if (SUCCEEDED(done)) done = fence->SetEventOnCompletion(value, ready);
            const bool ok = SUCCEEDED(done) && WaitForSingleObject(ready, 3000) == WAIT_OBJECT_0;
            CloseHandle(ready); return ok;
        };
        if (!wait_for(signal)) return false;
        check(release_title_gpu_resource(texture, fence.Get(), signal) == E_PENDING,
              "completed GPU copy alone cannot retire a texture before canonical writeback");
        if (injected) {
            injected->fail_writeback = true;
            check(complete_title_gpu_resource(texture, fence.Get(), signal) == E_FAIL &&
                !std::memcmp(canonical, preimage.data(), preimage.size()), "failed retile preserves the complete canonical preimage");
            void* unavailable = nullptr;
            check(map_title_gpu_resource(alias, &unavailable) == E_PENDING && !unavailable,
                  "failed texture conversion retains the ownership gate for retry");
            injected->fail_writeback = false;
        }
        if (FAILED(complete_title_gpu_resource(texture, fence.Get(), signal))) return false;
        check(release_title_gpu_resource(alias, fence.Get(), signal) == S_OK,
              "retiring one representation does not erase its texture alias at the same range");
        const auto matches = [&]() {
            bool same = true;
            for (UINT mip = 0; mip < mips; ++mip) {
                const UINT columns = ((std::max)(1u, static_cast<UINT>(d.Width) >> mip) + block - 1) / block;
                const UINT rows = ((std::max)(1u, d.Height >> mip) + block - 1) / block;
                std::vector<unsigned char> actual(expected[mip].size());
                const HRESULT copied = layout.copy(layout.context.get(), false, actual.data(), canonical, mip,
                    columns * bytes_per_block, columns * rows * bytes_per_block,nullptr);
                same = same && SUCCEEDED(copied) && actual == expected[mip];
            }
            for (unsigned i = 0; i < 16; ++i) same = same && canonical[int(i) - 16] == 0x5a && canonical[layout.bytes + i] == 0x5a;
            return same;
        };
        check(matches(), "all texture mips reflect the independent GPU mutation while canonical neighbors stay intact");
        void* cpu = nullptr;
        if (FAILED(map_title_gpu_resource(texture, &cpu)) || cpu != canonical) return false;
        std::fill(expected.back().begin(), expected.back().end(), 0x66);
        const UINT last_columns = ((std::max)(1u, static_cast<UINT>(d.Width) >> (mips - 1)) + block - 1) / block;
        const UINT last_rows = ((std::max)(1u, d.Height >> (mips - 1)) + block - 1) / block;
        hr = layout.copy(layout.context.get(), true, expected.back().data(), canonical, mips - 1,
            last_columns * bytes_per_block, last_columns * last_rows * bytes_per_block,nullptr);
        if (FAILED(unmap_title_gpu_resource(texture)) || FAILED(hr)) return false;
        const std::vector<unsigned char> read_preimage(canonical,canonical+layout.bytes);
        if (FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(), nullptr))) return false;
        check(begin_title_gpu_texture(texture,list.Get(),D3D12_RESOURCE_STATE_COPY_DEST,false,nullptr,true)==E_INVALIDARG,
              "read-only intent rejects a writable GPU state without claiming the resource");
        if (FAILED(begin_title_gpu_texture(texture, list.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,false,nullptr,true)) ||
            FAILED(end_title_gpu_texture(texture, list.Get())) || FAILED(list->Close())) return false;
        queue->ExecuteCommandLists(1, lists);
        check(complete_title_gpu_resource(texture,fence.Get(),signal+1)==E_PENDING,
              "read-only texture access still requires its actual GPU fence");
        if(injected)injected->fail_writeback=true;
        hr=wait_for(signal+1) ? complete_title_gpu_resource(texture,fence.Get(),signal+1) : E_FAIL;
        if(injected)injected->fail_writeback=false;
        if(FAILED(hr))return false;
        check(!std::memcmp(canonical,read_preimage.data(),read_preimage.size()),
              "read-only texture use preserves every canonical byte without invoking writeback");
        check(matches(), "texture reuse refreshes canonical CPU changes and preserves previous GPU data");
        ComPtr<ID3D12Fence> final_fence=fence;UINT64 final_value=signal+1;
        const UINT32* verified=nullptr;SIZE_T verified_count=0;
        if(layout.offsets && layout.offsets(layout.context.get(),&verified,&verified_count)==S_OK) {
            ComPtr<ID3D12Fence> converted_fence;
            if(FAILED(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&converted_fence))) ||
                FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(),nullptr)) ||
                FAILED(begin_title_gpu_texture(texture,list.Get(),D3D12_RESOURCE_STATE_COPY_DEST)))return false;
            if(FAILED(upload->Map(0,nullptr,&data)))return false;
            std::memset(data,0x3c,mutation.Footprint.RowPitch*rows);upload->Unmap(0,nullptr);
            list->CopyTextureRegion(&destination,0,0,0,&source,nullptr);
            if(FAILED(end_title_gpu_texture(texture,list.Get())) || FAILED(list->Close()))return false;
            queue->ExecuteCommandLists(1,lists);
            check(complete_title_gpu_resource(texture,converted_fence.Get(),1)==E_PENDING,"GPU layout conversion cannot publish before its real fence");
            HANDLE ready=CreateEventW(nullptr,FALSE,FALSE,nullptr);if(!ready)return false;
            hr=queue->Signal(converted_fence.Get(),1);if(SUCCEEDED(hr))hr=converted_fence->SetEventOnCompletion(1,ready);
            const bool done=SUCCEEDED(hr)&&WaitForSingleObject(ready,3000)==WAIT_OBJECT_0;CloseHandle(ready);
            if(!done || FAILED(complete_title_gpu_resource(texture,converted_fence.Get(),1)))return false;
            std::fill(expected[0].begin(),expected[0].end(),0x3c);
            check(matches(),"verified original-XG layout uses GPU conversion with identical canonical texels and guards");
            final_fence=converted_fence;final_value=1;
        }
        layout.context.reset(); // The registry now owns the last original-computer reference in the XG case.
        check(release_title_gpu_resource(texture, final_fence.Get(), final_value) == S_OK, "texture ownership retires after conversion and its fence");
        release(storage, attributes);
        return true;
    };
    TitleTextureLayout linear_layout;
    auto linear_context = std::make_shared<LinearTextureFixture>();
    linear_layout.context = linear_context; linear_layout.copy = &linear_texture_copy;
    linear_layout.bytes = 168; linear_layout.alignment = 16;
    linear_layout.resource_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    linear_layout.resource_desc.Width = 8; linear_layout.resource_desc.Height = 4;
    linear_layout.resource_desc.DepthOrArraySize = 1; linear_layout.resource_desc.MipLevels = 3;
    linear_layout.resource_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM; linear_layout.resource_desc.SampleDesc.Count = 1;
    check(texture_fixture(linear_layout, 1, 4, 7, linear_context.get()), "owned linear texture fixture completes");
    if(original_xg) {
        const auto recreated_layout=[&]() -> bool {
            constexpr UINT width=37,height=19,pitch=width*4;
            const UINT binds=D3D11_BIND_SHADER_RESOURCE|D3D11_BIND_RENDER_TARGET;
            TitleTextureLayout first;
            if(FAILED(create_xg_texture_layout(width,height,1,1,DXGI_FORMAT_R8G8B8A8_UNORM,UINT_MAX,first,binds)))return false;
            const UINT32* offsets=nullptr;SIZE_T count=0;
            check(first.offsets(first.context.get(),&offsets,&count)==S_FALSE,
                "an unseen descriptor still requires original XG address verification");
            std::vector<BYTE> tiled(first.bytes,0x5a),pixels(pitch*height),actual(pixels.size());
            for(SIZE_T i=0;i<pixels.size();++i)pixels[i]=BYTE(i*37+11);
            if(FAILED(first.copy(first.context.get(),true,pixels.data(),tiled.data(),0,pitch,UINT(pixels.size()),nullptr)) ||
                FAILED(first.copy(first.context.get(),false,actual.data(),tiled.data(),0,pitch,UINT(pixels.size()),nullptr)) ||
                actual!=pixels || first.offsets(first.context.get(),&offsets,&count)!=S_OK)return false;
            const std::vector<UINT32> expected(offsets,offsets+count);
            first.context.reset();
            TitleTextureLayout second,different;
            if(FAILED(create_xg_texture_layout(width,height,1,1,DXGI_FORMAT_R8G8B8A8_UNORM,UINT_MAX,second,binds)))return false;
            check(second.offsets(second.context.get(),&offsets,&count)==S_OK && count==expected.size() &&
                std::equal(expected.begin(),expected.end(),offsets),
                "recreated identical descriptor reuses original-verified addresses before its first pixel copy");
            for(auto& pixel:pixels)pixel^=0xa7;
            if(FAILED(second.copy(second.context.get(),true,pixels.data(),tiled.data(),0,pitch,UINT(pixels.size()),nullptr)) ||
                FAILED(second.copy(second.context.get(),false,actual.data(),tiled.data(),0,pitch,UINT(pixels.size()),nullptr)) ||
                actual!=pixels)return false;
            if(FAILED(create_xg_texture_layout(height,width,1,1,DXGI_FORMAT_R8G8B8A8_UNORM,UINT_MAX,different,binds)))return false;
            check(different.offsets(different.context.get(),&offsets,&count)==S_FALSE,
                "equal texel counts with different dimensions do not share verified addresses");
            if(FAILED(create_xg_texture_layout(width,height,1,1,DXGI_FORMAT_R10G10B10A2_UNORM,UINT_MAX,different,binds)))return false;
            check(different.offsets(different.context.get(),&offsets,&count)==S_FALSE,
                "equal byte counts with different formats do not share verified addresses");
            // One output per lifetime never reaches a second copy on the same context.
            const auto format=DXGI_FORMAT_R10G10B10A2_UNORM;
            std::vector<BYTE> original(different.bytes,0xc3),recreated(original);
            if(FAILED(different.copy(different.context.get(),true,pixels.data(),original.data(),0,pitch,UINT(pixels.size()),nullptr)))return false;
            check(different.offsets(different.context.get(),&offsets,&count)==S_FALSE,
                "the first transient output still uses the original XG copy");
            different.context.reset();
            for(int pass=0;pass<2;++pass) {
                TitleTextureLayout output;
                if(FAILED(create_xg_texture_layout(width,height,1,1,format,UINT_MAX,output,binds)) || output.bytes!=original.size())return false;
                check(output.offsets(output.context.get(),&offsets,&count)==S_FALSE,
                    "one output per lifetime defers native transfer allocation on fresh contexts");
                std::fill(recreated.begin(),recreated.end(),0xc3);
                if(FAILED(output.copy(output.context.get(),true,pixels.data(),recreated.data(),0,pitch,UINT(pixels.size()),nullptr)))return false;
                check(recreated==original,"repeated transient output matches the original XG bytes and padding");
                check(output.offsets(output.context.get(),&offsets,&count)==S_OK && count==width*height,
                    "repeated single-use outputs verify their mapping across distinct contexts");
            }
            return true;
        };
        check(recreated_layout(),"immutable XG mapping reuse preserves fresh pixels after the original context is destroyed");
    }
    if (original_xg && bgra_only) {
        TitleTextureLayout layout;
        hr = create_xg_texture_layout(32,16,1,1,DXGI_FORMAT_B8G8R8A8_UNORM,UINT_MAX,layout,
            D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET);
        check(SUCCEEDED(hr) && texture_fixture(std::move(layout),1,4,9,nullptr),
            "original 2018 XG BGRA backbuffer layout preserves independent GPU clears, canonical guards and CPU reuse");
        hr = create_xg_texture_layout(32,16,1,1,DXGI_FORMAT_D32_FLOAT,UINT_MAX,layout,D3D11_BIND_DEPTH_STENCIL);
        check(SUCCEEDED(hr) && texture_fixture(std::move(layout),1,4,11,nullptr),
            "expanded D32 image preserves GPU depth clear bits, aliases, guards, fences and CPU reuse");
        hr = create_xg_texture_layout(32,16,1,1,DXGI_FORMAT_B5G6R5_UNORM,UINT_MAX,layout,D3D11_BIND_SHADER_RESOURCE);
        check(SUCCEEDED(hr) && texture_fixture(std::move(layout),1,2,13,nullptr),
            "original RGB565 layout preserves all packed bits through native GPU copies and canonical CPU reuse");
    } else if (original_xg) {
        TitleTextureLayout layout;
        {
            TitleTextureLayout streamed;
            check(create_xg_texture_layout(2048,2048,12,1,DXGI_FORMAT_BC7_UNORM_SRGB,14,streamed)==S_OK && streamed.subresource_range,
                  "streamed BC7 bounds use the original XG provider");
            if(streamed.subresource_range) {
                std::vector<BYTE> source(streamed.bytes),bounded(streamed.bytes);
                for(SIZE_T i=0;i<source.size();++i)source[i]=BYTE((i*2654435761ull)>>13);
                for(UINT mip=0;mip<12;++mip) {
                    TitleTextureRange range;const auto bounded_hr=streamed.subresource_range(streamed.context.get(),mip,&range);
                    check(bounded_hr==S_OK && range.size && range.offset<=streamed.bytes && range.size<=streamed.bytes-range.offset,
                          "each mip bound remains within its original tiled allocation");
                    if(FAILED(bounded_hr))continue;
                    std::fill(bounded.begin(),bounded.end(),0x96);
                    std::memcpy(bounded.data()+range.offset,source.data()+range.offset,range.size);
                    const UINT side=(std::max)(1u,2048u>>mip),pitch=((side+3)/4)*16,rows=(side+3)/4;
                    std::vector<BYTE> expected(SIZE_T(pitch)*rows),actual(expected.size());
                    check(streamed.copy(streamed.context.get(),false,expected.data(),source.data(),mip,pitch,pitch*rows,nullptr)==S_OK &&
                          streamed.copy(streamed.context.get(),false,actual.data(),bounded.data(),mip,pitch,pitch*rows,nullptr)==S_OK && expected==actual,
                          "original XG copy proves that changing every byte outside the mip bound cannot change its texels");
                    if(mip==1)check(range.offset==0x400000,"BC7 mip one begins after the original four-MiB top mip");
                }
                const auto partial_residency=[&]() -> bool {
                    const SIZE_T bytes=(streamed.bytes+65535)&~SIZE_T(65535),tail=0x400000;
                    auto* canonical=static_cast<BYTE*>(virtual_allocate(nullptr,bytes,0x30002000,PAGE_READWRITE));
                    if(!canonical || virtual_allocate(canonical+tail,bytes-tail,0x30001000,PAGE_READWRITE)!=canonical+tail)return false;
                    std::memcpy(canonical+tail,source.data()+tail,streamed.bytes-tail);
                    streamed.streaming=true;
                    TitleGpuResource texture;
                    const auto acquired=acquire_title_gpu_texture(canonical,streamed,device.Get(),texture);
                    if(FAILED(acquired)){std::fprintf(stderr,"partial residency acquire 0x%08lX\n",acquired);return false;}
                    ComPtr<ID3D12Fence> ready_fence;
                    if(FAILED(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&ready_fence))))return false;
                    D3D12_RESOURCE_DESC buffer=desc;buffer.Width=4u<<20;
                    D3D12_HEAP_PROPERTIES properties{};properties.Type=D3D12_HEAP_TYPE_READBACK;
                    ComPtr<ID3D12Resource> result;
                    if(FAILED(device->CreateCommittedResource(&properties,D3D12_HEAP_FLAG_NONE,&buffer,
                        D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&result))))return false;
                    UINT64 value=0;
                    const auto read_mip=[&](UINT first,UINT mip) -> bool {
                        if(FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(),nullptr)))return false;
                        const auto started=begin_title_gpu_texture(texture,list.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,false,nullptr,true,nullptr,first);
                        if(FAILED(started)){std::fprintf(stderr,"partial residency begin first=%u mip=%u hr=0x%08lX\n",first,mip,started);return false;}
                        if(first==0 && mip==0)check(!virtual_free(canonical,tail,MEM_DECOMMIT) && GetLastError()==ERROR_BUSY,
                            "an active texture interval still excludes decommit of required pages");
                        D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};UINT rows=0;UINT64 row_bytes=0,total=0;
                        device->GetCopyableFootprints(&streamed.resource_desc,mip,1,0,&footprint,&rows,&row_bytes,&total);
                        if(total>buffer.Width)return false;
                        D3D12_TEXTURE_COPY_LOCATION from{},to{};
                        from.pResource=texture.resource;from.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;from.SubresourceIndex=mip;
                        to.pResource=result.Get();to.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;to.PlacedFootprint=footprint;
                        list->CopyTextureRegion(&to,0,0,0,&from,nullptr);
                        if(FAILED(end_title_gpu_texture(texture,list.Get())) || FAILED(list->Close()))return false;
                        ID3D12CommandList* commands[]{list.Get()};queue->ExecuteCommandLists(1,commands);
                        HANDLE event=CreateEventW(nullptr,FALSE,FALSE,nullptr);if(!event)return false;
                        ++value;const auto signaled=queue->Signal(ready_fence.Get(),value);
                        const auto armed=SUCCEEDED(signaled) ? ready_fence->SetEventOnCompletion(value,event) : signaled;
                        const bool done=SUCCEEDED(armed) && WaitForSingleObject(event,3000)==WAIT_OBJECT_0;CloseHandle(event);
                        const auto completed=done ? complete_title_gpu_resource(texture,ready_fence.Get(),value):E_FAIL;
                        if(FAILED(completed)){std::fprintf(stderr,"partial residency complete first=%u mip=%u hr=0x%08lX\n",first,mip,completed);return false;}
                        std::vector<BYTE> expected(SIZE_T(row_bytes)*rows);
                        if(FAILED(streamed.copy(streamed.context.get(),false,expected.data(),source.data(),mip,UINT(row_bytes),UINT(expected.size()),nullptr)))return false;
                        void* actual=nullptr;if(FAILED(result->Map(0,nullptr,&actual)))return false;
                        bool same=true;
                        for(UINT y=0;y<rows;++y) same&=!std::memcmp(static_cast<BYTE*>(actual)+footprint.Offset+SIZE_T(y)*footprint.Footprint.RowPitch,
                            expected.data()+SIZE_T(y)*SIZE_T(row_bytes),SIZE_T(row_bytes));
                        result->Unmap(0,nullptr);
                        if(!same)std::fprintf(stderr,"partial residency pixel mismatch first=%u mip=%u\n",first,mip);
                        return same;
                    };
                    const auto rejects_missing=[&]() {
                        if(FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(),nullptr)))return false;
                        const auto missing=begin_title_gpu_texture(texture,list.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,false,nullptr,true);
                        return missing==E_INVALIDARG && SUCCEEDED(list->Close());
                    };
                    check(rejects_missing(),"full texture access rejects the uncommitted top mip");
                    UINT resident=UINT_MAX;
                    check(title_gpu_texture_first_resident_mip(texture,resident)==S_OK && resident==1,
                        "placement residency independently raises the effective minimum mip to its committed tail");
                    auto owner=std::make_shared<int>(1);std::shared_ptr<void> lease,refused;
                    HANDLE requested=CreateEventW(nullptr,TRUE,FALSE,nullptr);if(!requested)return false;
                    const TitleGpuQueuedAccess tail_access[]{ {&texture,false,1} },full_access[]{ {&texture,false,0} };
                    auto* input=allocate(4096,0x64804000);
                    TitleGpuResource snapshot;
                    if(!input || acquire_title_gpu_buffer(input,4096,device.Get(),snapshot,D3D12_RESOURCE_FLAG_NONE,true)!=S_OK)return false;
                    check(snapshot.composite && check_title_gpu_snapshot(snapshot,tail_access,true)==S_OK,
                        "a disjoint DDR snapshot can queue beside a resident mip tail without touching the missing top mip");
                    const TitleGpuQueuedAccess writer[]{ {&snapshot,true} };
                    check(check_title_gpu_snapshot(snapshot,writer,true)==S_FALSE && check_title_gpu_snapshot(snapshot,writer,false)==S_FALSE,
                        "a snapshot cannot replace a buffer written by the same packet");
                    if(release_title_gpu_resource(snapshot,ready_fence.Get(),0)!=S_OK)return false;
                    release(input,0x64804000);
                    check(reserve_title_gpu_access(full_access,owner,[](void*){},nullptr,refused)==S_FALSE && !refused,
                        "a queued full image still refuses the uncommitted top mip");
                    TitleGpuCaptureWatch mip_watch;UINT64 mip_generation=UINT64_MAX;
                    if(observe_title_gpu_capture(texture,1,owner,mip_watch)!=S_OK)return false;
                    check(reserve_title_gpu_access(tail_access,owner,[](void* p){SetEvent(p);},requested,lease)==S_OK && lease,
                        "a queued streaming reader reserves only its committed mip tail");
                    if(!lease)return false;
                    check(reserve_title_gpu_access(full_access,owner,[](void*){},nullptr,refused)==S_FALSE && !refused,
                        "a live tail guard cannot silently expand to unreserved mips");
                    TitleGpuResource cpu_alias;
                    const auto alias_acquired=acquire_title_gpu_buffer(canonical+tail,16,device.Get(),cpu_alias,D3D12_RESOURCE_FLAG_NONE,true);
                    if(alias_acquired!=S_OK){std::fprintf(stderr,"queued mip CPU alias acquire 0x%08lX\n",alias_acquired);return false;}
                    void* cpu=nullptr;
                    check(map_title_gpu_resource(cpu_alias,&cpu,false,true)==E_PENDING && !cpu,
                        "a queued mip reader excludes a CPU writer through another resource view");
                    if(!read_mip(1,1))return false;
                    const auto alias_released=release_title_gpu_resource(cpu_alias,ready_fence.Get(),value);
                    if(FAILED(alias_released)){std::fprintf(stderr,"queued mip CPU alias release 0x%08lX\n",alias_released);return false;}
                    ResetEvent(requested);
                    check(title_gpu_capture_cpu_generation(mip_watch,mip_generation)==S_OK,
                        "capture observation covers the original-XG committed mip tail without requiring missing mips");
                    auto removing=std::async(std::launch::async,[&] {
                        const auto removed=virtual_free(canonical+tail,bytes-tail,MEM_DECOMMIT);
                        return std::pair{removed,GetLastError()};
                    });
                    check(WaitForSingleObject(requested,3000)==WAIT_OBJECT_0 && removing.wait_for(std::chrono::milliseconds(0))==std::future_status::timeout,
                        "decommit requests consumption and waits while the mip reservation owns its pages");
                    lease.reset();const auto removed=removing.get();CloseHandle(requested);
                    check(removed.first,"queued mip pages decommit only after reservation retirement and the real GPU fence");
                    check(title_gpu_capture_cpu_generation(mip_watch,mip_generation)==HRESULT_FROM_WIN32(ERROR_REVISION_MISMATCH),
                        "decommitting an observed original-XG mip tail invalidates its capture token");
                    mip_watch.state.reset();
                    if(!removed.first || virtual_allocate(canonical+tail,bytes-tail,0x30001000,PAGE_READWRITE)!=canonical+tail){std::fprintf(stderr,"queued mip recommit Win32 %lu\n",GetLastError());return false;}
                    std::memcpy(canonical+tail,source.data()+tail,streamed.bytes-tail);
                    if(!read_mip(1,1))return false;
                    check(true,"resident tail reaches the real GPU with bytes independently decoded by original XG");
                    for(SIZE_T i=tail;i<streamed.bytes;++i)source[i]^=0x6d;
                    std::memcpy(canonical+tail,source.data()+tail,streamed.bytes-tail);
                    if(!read_mip(1,1))return false;
                    check(true,"CPU writes invalidate and refresh only the resident texture image");
                    check(rejects_missing(),"lowering the clamp revalidates and rejects a still-missing required mip");
                    if(virtual_allocate(canonical,tail,0x30001000,PAGE_READWRITE)!=canonical)return false;
                    std::memcpy(canonical,source.data(),tail);
                    check(title_gpu_texture_first_resident_mip(texture,resident)==S_OK && resident==0,
                        "committing the top mip lowers the effective minimum without retaining a stale requested clamp");
                    if(!read_mip(0,0) || !read_mip(0,1))return false;
                    check(true,"committing the required top mip expands tracking without losing the resident tail");
                    if(!virtual_free(canonical,tail,MEM_DECOMMIT)) {
                        std::fprintf(stderr,"partial residency decommit failed Win32 %lu\n",GetLastError());return false;
                    }
                    check(title_gpu_texture_first_resident_mip(texture,resident)==S_OK && resident==1,
                        "decommit invalidates the effective minimum even while the logical texture survives");
                    if(!read_mip(1,1)) {std::fputs("partial residency post-decommit read failed\n",stderr);return false;}
                    if(!virtual_free(canonical+tail,bytes-tail,MEM_DECOMMIT))return false;
                    check(title_gpu_texture_first_resident_mip(texture,resident)==E_INVALIDARG,
                        "an entirely uncommitted texture cannot fabricate a resident image");
                    return SUCCEEDED(release_title_gpu_resource(texture,ready_fence.Get(),value)) && virtual_free(canonical,0,MEM_RELEASE);
                };
                const bool partial=partial_residency();
                check(partial,"partial texture residency preserves canonical coherence, missing-page errors and expanded access on the real GPU");
                if(!partial)return 1;
            }
        }
        hr = create_xg_texture_layout(64, 64, 7, 1, DXGI_FORMAT_BC7_UNORM_SRGB, 14, layout);
        check(SUCCEEDED(hr) && texture_fixture(std::move(layout), 4, 16, 9, nullptr), "original XG BC7 texture completes the real GPU coherence path");
        hr = create_xg_texture3d_layout(16, 16, 16, 5, DXGI_FORMAT_R10G10B10A2_UNORM,
            D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, layout);
        check(SUCCEEDED(hr) && texture_fixture(std::move(layout), 1, 4, 11, nullptr),
              "original XG volume preserves every depth slice through independent GPU writes and canonical reuse");
        hr = create_xg_texture_layout(32, 16, 1, 1, DXGI_FORMAT_R10G10B10A2_UNORM, UINT_MAX, layout,
            D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET);
        check(SUCCEEDED(hr) && texture_fixture(std::move(layout), 1, 4, 13, nullptr),
              "expanded render-target preserves real GPU clear bytes, canonical guards and CPU reuse");
        hr = create_xg_texture_layout(32, 16, 1, 1, DXGI_FORMAT_R8_UINT, UINT_MAX, layout, D3D11_BIND_SHADER_RESOURCE);
        check(SUCCEEDED(hr) && texture_fixture(std::move(layout), 1, 1, 15, nullptr),
              "typed R8 metadata preserves canonical bytes through independent GPU mutation");
        hr=create_xg_texture_layout(32,16,1,1,DXGI_FORMAT_R32_TYPELESS,UINT_MAX,layout,
            D3D11_BIND_DEPTH_STENCIL|D3D11_BIND_SHADER_RESOURCE);
        check(SUCCEEDED(hr) && texture_fixture(std::move(layout),1,4,17,nullptr),
            "original single-sample depth preserves bits, expanded HTILE, GPU clears and canonical reuse");
    }
    const auto sample_fixture = [&](TitleTextureLayout layout, UINT64 signal, void* reserved = nullptr) -> bool {
        const bool depth_stencil=layout.resource_desc.Format==DXGI_FORMAT_R32G8X24_TYPELESS;
        const bool half_float=layout.resource_desc.Format==DXGI_FORMAT_R16G16B16A16_TYPELESS;
        const bool depth_only=layout.resource_desc.Format==DXGI_FORMAT_R32_TYPELESS;
        const bool depth_target=depth_stencil || depth_only;
        if (depth_stencil) {
            D3D12_FEATURE_DATA_D3D12_OPTIONS options{};
            const HRESULT feature=device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS,&options,sizeof options);
            std::cout << "depth/stencil features hr=0x" << std::hex << feature << std::dec
                      << " PSStencilRef=" << options.PSSpecifiedStencilRefSupported << '\n';
        }
        const UINT width=UINT(layout.resource_desc.Width),height=layout.resource_desc.Height;
        const UINT words=depth_stencil || half_float ? 2 : 1,row=width*4*words*4,slice=row*height;
        auto* storage = reserved ? nullptr : static_cast<unsigned char*>(allocate(layout.bytes + layout.alignment + 32, attributes));
        if (!reserved && !storage) return false;
        auto* canonical = reserved ? static_cast<unsigned char*>(reserved) :
            reinterpret_cast<unsigned char*>((reinterpret_cast<std::uintptr_t>(storage) + 16 + layout.alignment - 1) & ~(layout.alignment - 1));
        std::memset(canonical - 16, 0x5a, layout.bytes + 32);
        std::vector<UINT32> expected(SIZE_T(width)*height*4*words), actual(expected.size());
        for (UINT i = 0; i < expected.size(); ++i) {
            const UINT sample = (i/words) % 4;
            const UINT32 depth_value=0x3e000000u+(i%65536u)*13;
            expected[i] = depth_stencil ? (i%2 ? ((i/2*17+3)&255) : depth_value) : depth_only ? depth_value :
                ((15 + sample) << 6) | (((16 + sample) << 6) << 11) | (((14 + sample) << 5) << 22);
        }
        if (depth_target) {
            const UINT32 edges[]{0,0x00800000u,0x3f7fffffu,0x3f800000u};
            for (UINT sample=0;sample<4;++sample) expected[sample*words]=edges[sample];
        }
        if (half_float) {
            for (UINT i=0;i<expected.size();++i) expected[i]=((i*13)&65535)|(((i*17+3)&65535)<<16);
            const UINT16 edges[]{0,0x8000,1,0x3ff,0x400,0x3c00,0x7bff,0x7c00,0xfc00,0x7e00,0x7fff,0xfe01,0x3555,0xb555,0x401,0x83ff};
            std::memcpy(expected.data(),edges,sizeof edges);
        }
        if (FAILED(layout.copy(layout.context.get(), true, expected.data(), canonical, 0, row, slice,nullptr))) return false;
        TitleGpuResource texture;
        HRESULT hr = acquire_title_gpu_texture(canonical, layout, device.Get(), texture);
        check(SUCCEEDED(hr), "four-sample resource acquires a real native MSAA texture");
        if (FAILED(hr)) return false;
        check(texture.resource->GetDesc().SampleDesc.Count == 4, "MSAA storage retains all four hardware samples");
        check(texture.resource->GetDesc().SampleDesc.Quality==layout.resource_desc.SampleDesc.Quality,
            "MSAA materialization preserves the selected native sample pattern");
        if(depth_target) {
            TitleGpuResource alias;
            check(!texture.clear.known && SUCCEEDED(acquire_title_gpu_texture(canonical,layout,device.Get(),alias)),
                "new logical depth resources have explicit unknown clear state even when physical storage is shared");
            if(!alias.resource) return false;
            check(set_title_gpu_clear(texture,1,0x3e800000,0)==S_OK && !alias.clear.known &&
                set_title_gpu_clear(alias,3,0x3f400000,0xa7)==S_OK && texture.clear.depth==0x3e800000 && texture.clear.known==1,
                "physical aliases retain independent full-precision depth/stencil clear registers");
            check(set_title_gpu_clear(texture,2,0,0x27)==S_OK && texture.clear.depth==0x3e800000 && texture.clear.stencil==0x27 &&
                set_title_gpu_clear(texture,1,0x7fc00001,0)==E_INVALIDARG && texture.clear.depth==0x3e800000,
                "partial clear state preserves the other aspect and rejects NaN without changing known state");
            if(FAILED(release_title_gpu_resource(alias,fence.Get(),fence->GetCompletedValue()))) return false;
            check(!alias.clear.known,"released logical depth resource discards its clear register ownership");
        }
        ComPtr<ID3D12DescriptorHeap> targets;
        const D3D12_DESCRIPTOR_HEAP_DESC heap{depth_target ? D3D12_DESCRIPTOR_HEAP_TYPE_DSV : D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        if (FAILED(device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&targets)))) return false;
        D3D12_RENDER_TARGET_VIEW_DESC view{};
        view.Format = half_float ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R11G11B10_FLOAT; view.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMS;
        if (depth_target) {
            D3D12_DEPTH_STENCIL_VIEW_DESC depth_view{};
            depth_view.Format=depth_stencil ? DXGI_FORMAT_D32_FLOAT_S8X24_UINT : DXGI_FORMAT_D32_FLOAT; depth_view.ViewDimension=D3D12_DSV_DIMENSION_TEXTURE2DMS;
            device->CreateDepthStencilView(texture.resource,&depth_view,targets->GetCPUDescriptorHandleForHeapStart());
        } else device->CreateRenderTargetView(texture.resource, &view, targets->GetCPUDescriptorHandleForHeapStart());
        const UINT iterations=original_xg && depth_target && !depth_stencil && layout.guest_descriptor[0] ? 4 : 3;
        for (UINT iteration = 0; iteration < iterations; ++iteration) {
            if (iteration == 2) {
                void* cpu = nullptr;
                if (FAILED(map_title_gpu_resource(texture, &cpu))) return false;
                if(depth_target) check(set_title_gpu_clear(texture,1,0,0)==HRESULT_FROM_WIN32(ERROR_BUSY),
                    "CPU ownership excludes concurrent clear-register publication");
                for (UINT i = 0; i < expected.size(); ++i) if (!depth_target || i>=4*words || (depth_stencil && i%2))
                    expected[i] ^= ((i/words) % 4 + 1) << 1; // Distinct finite mantissas in each sample.
                hr = layout.copy(layout.context.get(), true, expected.data(), cpu, 0, row, slice,nullptr);
                if (FAILED(unmap_title_gpu_resource(texture)) || FAILED(hr)) return false;
            }
            if(iteration==3) {
                void* cpu=nullptr;
                if(FAILED(map_title_gpu_resource(texture,&cpu))) return false;
                std::fill(expected.begin(),expected.end(),0x3f000000u);
                hr=layout.copy(layout.context.get(),true,expected.data(),cpu,0,row,slice,nullptr);
                const UINT64 depth_base=UINT64(layout.guest_descriptor[0])<<8;
                if(FAILED(hr) || !depth_base || depth_base>=layout.bytes) {unmap_title_gpu_resource(texture);return false;}
                std::memset(cpu,0,SIZE_T(depth_base)); // Native XG depth SRD bounds the preceding HTILE plane.
                if(FAILED(unmap_title_gpu_resource(texture)) || FAILED(hr) || FAILED(set_title_gpu_clear(texture,1,0,0))) return false;
                std::fill(expected.begin(),expected.end(),0);
            }
            if (FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(), nullptr))) return false;
            if(iteration==3) {
                TitleGpuResource incompatible;
                if(FAILED(acquire_title_gpu_texture(canonical,layout,device.Get(),incompatible)) ||
                    FAILED(set_title_gpu_clear(incompatible,1,0x3f800000,0))) return false;
                check(begin_title_gpu_texture(incompatible,list.Get(),D3D12_RESOURCE_STATE_DEPTH_WRITE)==DXGI_ERROR_UNSUPPORTED,
                    "shared physical storage cannot reuse a different logical resource's fast-clear register");
                if(FAILED(release_title_gpu_resource(incompatible,fence.Get(),fence->GetCompletedValue())) || FAILED(list->Close()) ||
                    FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(),nullptr))) return false;
            }
            hr = begin_title_gpu_texture(texture, list.Get(), depth_target ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_RENDER_TARGET);
            if (FAILED(hr)) std::cerr << "MSAA upload format=" << layout.resource_desc.Format << " hr=0x" << std::hex << hr << std::dec << '\n';
            check(SUCCEEDED(hr), "sample upload uses per-sample GPU shading without resolve");
            if(depth_target && SUCCEEDED(hr)) check(set_title_gpu_clear(texture,1,0,0)==E_PENDING,
                "in-flight GPU ownership excludes premature clear-register changes");
            if (FAILED(hr)) return false;
            if (iteration == 1) {
                const float color[]{.5f, 1, 2, 1};
                if (depth_target) {
                    list->ClearDepthStencilView(targets->GetCPUDescriptorHandleForHeapStart(),depth_stencil ? D3D12_CLEAR_FLAG_DEPTH|D3D12_CLEAR_FLAG_STENCIL : D3D12_CLEAR_FLAG_DEPTH,.375f,0xa7,0,nullptr);
                    for (UINT i=0;i<expected.size();++i) expected[i]=depth_stencil && i%2 ? 0xa7 : 0x3ec00000u;
                } else {
                    list->ClearRenderTargetView(targets->GetCPUDescriptorHandleForHeapStart(), color, 0, nullptr);
                    if (half_float) for (UINT i=0;i<expected.size();++i) expected[i]=i%2 ? 0x3c004000u : 0x3c003800u;
                    else std::fill(expected.begin(), expected.end(), (14u << 6) | ((15u << 6) << 11) | ((16u << 5) << 22));
                }
            }
            if (FAILED(end_title_gpu_texture(texture, list.Get())) || FAILED(list->Close())) return false;
            queue->ExecuteCommandLists(1, lists);
            check(complete_title_gpu_resource(texture, fence.Get(), signal + iteration) == E_PENDING,
                  "MSAA CPU writeback waits for the real GPU fence");
            HANDLE ready = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (!ready) return false;
            hr = queue->Signal(fence.Get(), signal + iteration);
            if (SUCCEEDED(hr)) hr = fence->SetEventOnCompletion(signal + iteration, ready);
            const bool completed = SUCCEEDED(hr) && WaitForSingleObject(ready, 3000) == WAIT_OBJECT_0;
            CloseHandle(ready); if (!completed || FAILED(complete_title_gpu_resource(texture, fence.Get(), signal + iteration))) return false;
            hr = layout.copy(layout.context.get(), false, actual.data(), canonical, 0, row, slice,nullptr);
            check(SUCCEEDED(hr) && actual == expected, iteration == 1 ? "independent native MSAA clear updates every canonical sample" :
                "all four distinct MSAA samples survive GPU upload/readback and CPU reuse");
            for (UINT i = 0; i < 16; ++i)
                check(canonical[int(i) - 16] == 0x5a && canonical[layout.bytes + i] == 0x5a, "MSAA coherence preserves neighboring bytes");
        }
        if (depth_target) {
            const std::vector<unsigned char> before(canonical,canonical+layout.bytes);
            void* cpu=nullptr;
            if (FAILED(map_title_gpu_resource(texture,&cpu))) return false;
            const auto valid=expected;
            expected[0]=0x7fc00001u;
            hr=layout.copy(layout.context.get(),true,expected.data(),cpu,0,row,slice,nullptr);
            if (FAILED(unmap_title_gpu_resource(texture)) || FAILED(hr)) return false;
            if (FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(),nullptr))) return false;
            check(begin_title_gpu_texture(texture,list.Get(),D3D12_RESOURCE_STATE_DEPTH_WRITE)==DXGI_ERROR_UNSUPPORTED,
                "MSAA depth rejects unrepresentable NaN payloads before submitting GPU work");
            if (FAILED(list->Close())) return false;
            check(map_title_gpu_resource(texture,&cpu)==S_OK && cpu==canonical,"failed MSAA depth upload releases CPU and physical alias gates");
            expected=valid;
            if (!cpu) return false;
            hr=layout.copy(layout.context.get(),true,expected.data(),cpu,0,row,slice,nullptr);
            if (FAILED(unmap_title_gpu_resource(texture)) || FAILED(hr)) return false;
            check(!std::memcmp(canonical,before.data(),before.size()),"failed MSAA upload can restore every canonical plane without stale GPU data");
        }
        if (FAILED(release_title_gpu_resource(texture, fence.Get(), signal + iterations-1))) return false;
        if (storage) release(storage, attributes);
        return true;
    };
    TitleTextureLayout sample_layout;
    sample_layout.bytes = 8192; sample_layout.alignment = 16;
    sample_layout.context = std::make_shared<int>(0); sample_layout.copy = &linear_sample_copy;
    sample_layout.resource_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    sample_layout.resource_desc.Width = 32; sample_layout.resource_desc.Height = 16;
    sample_layout.resource_desc.DepthOrArraySize = sample_layout.resource_desc.MipLevels = 1;
    sample_layout.resource_desc.Format = DXGI_FORMAT_R11G11B10_FLOAT; sample_layout.resource_desc.SampleDesc.Count = 4;
    sample_layout.resource_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    check(sample_fixture(sample_layout, 20), "owned four-sample texture completes GPU coherence");
    if (original_xg && !bgra_only) {
        hr = create_xg_texture_layout(32, 16, 1, 1, DXGI_FORMAT_R11G11B10_FLOAT, UINT_MAX, sample_layout,
            D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, 4);
        check(SUCCEEDED(hr) && sample_layout.resource_desc.SampleDesc.Quality==UINT_MAX,
            "reference native MSAA policy selects the standard sample pattern without reducing samples");
        check(SUCCEEDED(hr) && sample_fixture(std::move(sample_layout), 30), "original XG MSAA layout completes per-sample GPU coherence");
        hr=create_xg_texture_layout(32,16,1,1,DXGI_FORMAT_R32G8X24_TYPELESS,1,sample_layout,
            D3D11_BIND_DEPTH_STENCIL|D3D11_BIND_SHADER_RESOURCE,4);
        check(SUCCEEDED(hr) && sample_fixture(std::move(sample_layout),33),
            "original XG depth/stencil preserves all sample bits through native GPU transfers and independent clears");
        hr=create_xg_texture_layout(32,16,1,1,DXGI_FORMAT_R16G16B16A16_FLOAT,UINT_MAX,sample_layout,
            D3D11_BIND_RENDER_TARGET|D3D11_BIND_SHADER_RESOURCE,4);
        check(SUCCEEDED(hr) && sample_fixture(std::move(sample_layout),36),
            "half-float MSAA preserves raw NaNs, signed zeros, subnormals and samples through integer transport and real float clears");
        hr=create_xg_texture_layout(32,16,1,1,DXGI_FORMAT_R32_TYPELESS,UINT_MAX,sample_layout,
            D3D11_BIND_DEPTH_STENCIL|D3D11_BIND_SHADER_RESOURCE,4);
        check(SUCCEEDED(hr) && sample_fixture(std::move(sample_layout),39),
            "D32 MSAA preserves four depth samples, independent clears and CPU reuse without requiring a stencil plane");
        TitleTextureLayout typed_layout;
        hr=create_xg_texture_layout(32,16,1,1,DXGI_FORMAT_R16_TYPELESS,UINT_MAX,typed_layout,D3D11_BIND_DEPTH_STENCIL|D3D11_BIND_SHADER_RESOURCE);
        check(SUCCEEDED(hr) && texture_fixture(std::move(typed_layout),1,2,45,nullptr),
            "D16 depth preserves packed bits, native clear quantization and canonical reuse");
        UINT64 typed_signal=48;
        for (const auto format:{DXGI_FORMAT_R8_TYPELESS,DXGI_FORMAT_R10G10B10A2_TYPELESS}) for (const UINT bind:{UINT(D3D11_BIND_RENDER_TARGET),UINT(D3D11_BIND_UNORDERED_ACCESS)}) {
            hr=create_xg_texture_layout(32,16,1,1,format,UINT_MAX,typed_layout,D3D11_BIND_SHADER_RESOURCE|bind);
            check(SUCCEEDED(hr) && texture_fixture(std::move(typed_layout),1,format==DXGI_FORMAT_R8_TYPELESS ? 1 : 4,typed_signal,nullptr),
                "typeless color preserves native typed RTV/UAV writes and aliases through canonical reuse");
            typed_signal+=3;
        }
        hr=create_xg_texture_layout(32,16,1,1,DXGI_FORMAT_R10G10B10A2_TYPELESS,UINT_MAX,typed_layout,D3D11_BIND_SHADER_RESOURCE|D3D11_BIND_UNORDERED_ACCESS);
        check(SUCCEEDED(hr) && texture_fixture(std::move(typed_layout),1,4,typed_signal,nullptr,true),
            "packed R32_UINT UAV writes preserve all R10G10B10A2 bits through canonical reuse and aliases");
        hr=create_xg_texture_layout(32,16,1,1,DXGI_FORMAT_R16G16_FLOAT,UINT_MAX,typed_layout,D3D11_BIND_SHADER_RESOURCE);
        check(SUCCEEDED(hr) && texture_fixture(std::move(typed_layout),1,4,typed_signal+3,nullptr),
            "two-channel half-float preserves all packed bits through original XG and GPU copies");
        TitleTextureLayout cube_layout;
        hr=create_xg_texture_layout(8,8,2,6,DXGI_FORMAT_R8G8B8A8_UNORM,UINT_MAX,cube_layout,D3D11_BIND_SHADER_RESOURCE);
        if (FAILED(hr)) return 1;
        auto* cube_storage=static_cast<unsigned char*>(allocate(cube_layout.bytes+cube_layout.alignment,attributes));
        auto* output=static_cast<UINT32*>(allocate(256,attributes));
        if (!cube_storage || !output) return 1;
        auto* canonical=reinterpret_cast<unsigned char*>((reinterpret_cast<std::uintptr_t>(cube_storage)+cube_layout.alignment-1)&~(cube_layout.alignment-1));
        std::memset(canonical,0x5a,cube_layout.bytes);
        TitleGpuResource cube,results;
        if (FAILED(acquire_title_gpu_texture(canonical,cube_layout,device.Get(),cube)) ||
            FAILED(acquire_title_gpu_buffer(output,256,device.Get(),results,D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,true))) return 1;
        const HMODULE compiler=LoadLibraryExW(L"d3dcompiler_47.dll",nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32);
        const auto compile=compiler ? reinterpret_cast<decltype(&D3DCompile)>(GetProcAddress(compiler,"D3DCompile")) : nullptr;
        if (!compile) return 1;
        constexpr char source[]=R"(
TextureCube<float4> image:register(t0);SamplerState point_sampler:register(s0);RWByteAddressBuffer output:register(u0);
[numthreads(24,1,1)]void main(uint3 id:SV_DispatchThreadID){
 uint face=id.x/4,corner=id.x%4;float s=(corner&1)?0.875:-0.875,t=(corner&2)?0.875:-0.875;
 float3 ray=face==0?float3(1,-t,-s):face==1?float3(-1,-t,s):face==2?float3(s,1,t):
            face==3?float3(s,-1,-t):face==4?float3(s,-t,1):float3(-s,-t,-1);
 uint4 c=(uint4)round(image.SampleLevel(point_sampler,ray,id.y)*255);
 output.Store((id.y*24+id.x)*4,c.x|(c.y<<8)|(c.z<<16)|(c.w<<24));
})";
        ComPtr<ID3DBlob> shader,errors,serialized;
        hr=compile(source,sizeof source-1,nullptr,nullptr,nullptr,"main","cs_5_0",0,0,&shader,&errors);
        D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV,1,0,0,0};
        D3D12_ROOT_PARAMETER parameters[2]{};
        parameters[0].ParameterType=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;parameters[0].DescriptorTable={1,&range};
        parameters[1].ParameterType=D3D12_ROOT_PARAMETER_TYPE_UAV;
        D3D12_STATIC_SAMPLER_DESC sampler{};sampler.Filter=D3D12_FILTER_MIN_MAG_MIP_POINT;
        sampler.AddressU=sampler.AddressV=sampler.AddressW=D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.ComparisonFunc=D3D12_COMPARISON_FUNC_ALWAYS;sampler.MaxLOD=D3D12_FLOAT32_MAX;sampler.MaxAnisotropy=1;
        const D3D12_ROOT_SIGNATURE_DESC root_desc{2,parameters,1,&sampler,D3D12_ROOT_SIGNATURE_FLAG_NONE};
        if (SUCCEEDED(hr)) hr=D3D12SerializeRootSignature(&root_desc,D3D_ROOT_SIGNATURE_VERSION_1,&serialized,nullptr);
        ComPtr<ID3D12RootSignature> root;
        if (SUCCEEDED(hr)) hr=device->CreateRootSignature(0,serialized->GetBufferPointer(),serialized->GetBufferSize(),IID_PPV_ARGS(&root));
        ComPtr<ID3D12PipelineState> pipeline;
        if (SUCCEEDED(hr)) {
            D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};desc.pRootSignature=root.Get();desc.CS={shader->GetBufferPointer(),shader->GetBufferSize()};
            hr=device->CreateComputePipelineState(&desc,IID_PPV_ARGS(&pipeline));
        }
        shader.Reset();errors.Reset();serialized.Reset();FreeLibrary(compiler);
        check(SUCCEEDED(hr),"cube sampling compiles a real native compute pipeline");
        if (FAILED(hr)) return 1;
        ComPtr<ID3D12DescriptorHeap> heap;
        const D3D12_DESCRIPTOR_HEAP_DESC heap_desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,1,D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,0};
        if (FAILED(device->CreateDescriptorHeap(&heap_desc,IID_PPV_ARGS(&heap)))) return 1;
        D3D12_SHADER_RESOURCE_VIEW_DESC view{};view.Format=DXGI_FORMAT_R8G8B8A8_UNORM;view.ViewDimension=D3D12_SRV_DIMENSION_TEXTURECUBE;
        view.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;view.TextureCube.MipLevels=2;
        device->CreateShaderResourceView(cube.resource,&view,heap->GetCPUDescriptorHandleForHeapStart());
        for (UINT iteration=0;iteration<2;++iteration) {
            for (UINT face=0;face<6;++face) for (UINT mip=0;mip<2;++mip) {
                const UINT size=8>>mip;std::vector<UINT32> pixels(size*size);
                for (UINT y=0;y<size;++y) for (UINT x=0;x<size;++x) pixels[y*size+x]=(face*31+iteration*5+mip)|(x*29<<8)|(y*27<<16)|0xff000000u;
                if (FAILED(cube_layout.copy(cube_layout.context.get(),true,pixels.data(),canonical,face*2+mip,size*4,size*size*4,nullptr))) return 1;
            }
            std::fill(output,output+64,0x5a5a5a5a);
            if (FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(),pipeline.Get())) ||
                FAILED(begin_title_gpu_texture(cube,list.Get(),D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)) ||
                FAILED(begin_title_gpu_buffer(results,list.Get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS))) return 1;
            auto* bound=heap.Get();list->SetDescriptorHeaps(1,&bound);list->SetComputeRootSignature(root.Get());
            list->SetComputeRootDescriptorTable(0,heap->GetGPUDescriptorHandleForHeapStart());
            list->SetComputeRootUnorderedAccessView(1,results.resource->GetGPUVirtualAddress()+results.offset);list->Dispatch(1,2,1);
            if (FAILED(end_title_gpu_texture(cube,list.Get())) || FAILED(end_title_gpu_buffer(results,list.Get())) || FAILED(list->Close())) return 1;
            queue->ExecuteCommandLists(1,lists);
            HANDLE event=CreateEventW(nullptr,FALSE,FALSE,nullptr);if (!event) return 1;
            hr=queue->Signal(fence.Get(),70+iteration);
            if (SUCCEEDED(hr)) hr=fence->SetEventOnCompletion(70+iteration,event);
            const bool done=SUCCEEDED(hr) && WaitForSingleObject(event,3000)==WAIT_OBJECT_0;CloseHandle(event);
            if (!done || FAILED(complete_title_gpu_resource(cube,fence.Get(),70+iteration)) || FAILED(complete_title_gpu_resource(results,fence.Get(),70+iteration))) return 1;
            bool exact=true;
            for (UINT mip=0;mip<2;++mip) for (UINT face=0;face<6;++face) for (UINT corner=0;corner<4;++corner) {
                const UINT size=8>>mip,x=(corner&1)?size-1:0,y=(corner&2)?size-1:0;
                const UINT32 expected=(face*31+iteration*5+mip)|(x*29<<8)|(y*27<<16)|0xff000000u;
                exact=exact && output[mip*24+face*4+corner]==expected;
            }
            check(exact && std::all_of(output+48,output+64,[](auto x){return x==0x5a5a5a5a;}),
                  "cube GPU sampling preserves every face orientation, two mip levels, guards and CPU refresh");
        }
        check(release_title_gpu_resource(cube,fence.Get(),71)==S_OK && release_title_gpu_resource(results,fence.Get(),71)==S_OK,
              "cube sampling retires through its real GPU fence");
        release(cube_storage,attributes);release(output,attributes);
    }
    // Independent pixel oracle: source samples include both transfer breakpoints,
    // out-of-range RGB, distinct rows, and all four two-bit alpha values.
    const float values[]{0, .003f, .01f, .040449f, .04045f, .040451f, .1f, .1428f,
        .1429f, .2f, .5f, .75f, 1, -.1f, 1.1f, .9f};
    std::array<std::array<float, 4>, 32> pixels{};
    for (UINT i = 0; i < pixels.size(); ++i)
        pixels[i] = {values[(i + (i / 16) * 7) % 16], values[(i + 3) % 16], values[(i + 7) % 16], float(i % 4) / 3};
    D3D12_RESOURCE_DESC image{};
    image.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; image.Width = 16; image.Height = 2;
    image.DepthOrArraySize = image.MipLevels = 1; image.Format = DXGI_FORMAT_R32G32B32A32_FLOAT; image.SampleDesc.Count = 1;
    D3D12_HEAP_PROPERTIES image_heap{}; image_heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    ComPtr<ID3D12Resource> source_image;
    hr = device->CreateCommittedResource(&image_heap, D3D12_HEAP_FLAG_NONE, &image,
        D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&source_image));
    check(SUCCEEDED(hr), "display source texture created");
    if (FAILED(hr)) return 1;
    ComPtr<ID3D12DescriptorHeap> source_descriptors, targets;
    const D3D12_DESCRIPTOR_HEAP_DESC source_desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    const D3D12_DESCRIPTOR_HEAP_DESC target_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    hr = device->CreateDescriptorHeap(&source_desc, IID_PPV_ARGS(&source_descriptors));
    if (SUCCEEDED(hr)) hr = device->CreateDescriptorHeap(&target_desc, IID_PPV_ARGS(&targets));
    if (FAILED(hr)) return 1;
    D3D12_SHADER_RESOURCE_VIEW_DESC source_view{};
    source_view.Format = image.Format; source_view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    source_view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; source_view.Texture2D.MipLevels = 1;
    device->CreateShaderResourceView(source_image.Get(), &source_view, source_descriptors->GetCPUDescriptorHandleForHeapStart());
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT source_footprint{};
    device->GetCopyableFootprints(&image, 0, 1, 0, &source_footprint, nullptr, nullptr, nullptr);
    UINT64 display_signal = 100;
    for (const auto output_format : {DXGI_FORMAT_R32G32B32A32_FLOAT, DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_FORMAT_B8G8R8A8_UNORM}) {
        DisplayTransfer transfer;
        hr = transfer.initialize(device.Get(), output_format);
        check(SUCCEEDED(hr), "display transfer compiles into a native graphics pipeline");
        if (FAILED(hr)) return 1;
        auto output_desc = image; output_desc.Format = output_format; output_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        ComPtr<ID3D12Resource> output;
        hr = device->CreateCommittedResource(&image_heap, D3D12_HEAP_FLAG_NONE, &output_desc,
            D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&output));
        if (FAILED(hr)) return 1;
        device->CreateRenderTargetView(output.Get(), nullptr, targets->GetCPUDescriptorHandleForHeapStart());
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT output_footprint{};
        device->GetCopyableFootprints(&output_desc, 0, 1, 0, &output_footprint, nullptr, nullptr, nullptr);
        for (bool convert : {false, true}) {
            if (FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(), nullptr))) return 1;
            void* data = nullptr;
            if (FAILED(upload->Map(0, nullptr, &data))) return 1;
            for (UINT y = 0; y < 2; ++y)
                std::memcpy(static_cast<char*>(data) + source_footprint.Offset + y * source_footprint.Footprint.RowPitch,
                    pixels.data() + y * 16, 16 * sizeof pixels[0]);
            upload->Unmap(0, nullptr);
            D3D12_TEXTURE_COPY_LOCATION from{}, to{};
            from.pResource = upload.Get(); from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; from.PlacedFootprint = source_footprint;
            to.pResource = source_image.Get(); to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
            barrier(list.Get(), source_image.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            hr = transfer.record(list.Get(), source_descriptors.Get(), source_descriptors->GetGPUDescriptorHandleForHeapStart(),
                targets->GetCPUDescriptorHandleForHeapStart(), 16, 2, convert);
            if (FAILED(hr)) return 1;
            barrier(list.Get(), output.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
            from = {}; from.pResource = output.Get(); from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            to = {}; to.pResource = readback.Get(); to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; to.PlacedFootprint = output_footprint;
            list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
            barrier(list.Get(), source_image.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
            barrier(list.Get(), output.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
            if (FAILED(list->Close())) return 1;
            queue->ExecuteCommandLists(1, lists);
            const auto signal = display_signal++;
            HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (!event) return 1;
            hr = queue->Signal(fence.Get(), signal);
            if (SUCCEEDED(hr)) hr = fence->SetEventOnCompletion(signal, event);
            const bool completed = SUCCEEDED(hr) && WaitForSingleObject(event, 3000) == WAIT_OBJECT_0;
            CloseHandle(event); if (!completed) return 1;
            if (FAILED(readback->Map(0, nullptr, &data))) return 1;
            bool matches = true;
            for (UINT i = 0; i < pixels.size(); ++i) {
                const auto* pixel = static_cast<const unsigned char*>(data) + output_footprint.Offset + (i / 16) * output_footprint.Footprint.RowPitch;
                UINT32 packed = 0;
                if (output_format == DXGI_FORMAT_R10G10B10A2_UNORM) std::memcpy(&packed, pixel + (i % 16) * 4, 4);
                for (UINT c = 0; c < 4; ++c) {
                    double expected = pixels[i][c];
                    if (c != 3) {
                        expected = (std::clamp)(expected, 0., 1.);
                        if (convert) {
                            const double linear = expected <= .04045 ? expected / 12.92 : std::pow((expected + .055) / 1.055, 2.4);
                            expected = linear < .018 ? 4.5 * linear : 1.099 * std::pow(linear, .45) - .099;
                        }
                    }
                    if (output_format == DXGI_FORMAT_R10G10B10A2_UNORM) {
                        const UINT mask = c == 3 ? 3 : 1023;
                        const UINT actual = (packed >> (c * 10)) & mask;
                        matches = matches && std::abs(double(actual) - std::round(expected * mask)) <= (c == 3 ? 0 : 1);
                    } else if (output_format == DXGI_FORMAT_B8G8R8A8_UNORM) {
                        const UINT channel = c == 0 ? 2 : c == 2 ? 0 : c;
                        const UINT actual = pixel[(i % 16) * 4 + channel];
                        matches = matches && std::abs(double(actual) - std::round(expected * 255)) <= (c == 3 ? 0 : 1);
                    } else {
                        float actual = 0; std::memcpy(&actual, pixel + (i % 16) * 16 + c * 4, 4);
                        matches = matches && std::abs(actual - expected) < .00001;
                    }
                }
            }
            readback->Unmap(0, nullptr);
            check(matches, convert ? "Xbox 0x200000 transfer preserves BT.709 pixels, alpha and orientation" :
                "negative control preserves RGB without the Xbox transfer");
        }
    }
    auto* pool_memory = static_cast<unsigned char*>(virtual_allocate(nullptr, 4 * 65536, 0x30002000, PAGE_READWRITE));
    auto* pool_alias = static_cast<unsigned char*>(virtual_allocate(nullptr, 65536, 0x30002000, PAGE_READWRITE));
    if (!pool_memory || !pool_alias) return 1;
    const UINT pool_pages[]{1, 2, 3};
    if (FAILED(map_title_esram(1, pool_memory, 3, pool_pages)) || FAILED(map_title_esram(1, pool_alias, 1, pool_pages + 2)) ||
        virtual_allocate(pool_memory + 3 * 65536, 32768, 0x30001000, PAGE_READWRITE) != pool_memory + 3 * 65536) return 1;
    MEMORY_BASIC_INFORMATION rounded_commit{};
    check(VirtualQuery(pool_memory + 4 * 65536 - 1, &rounded_commit, sizeof rounded_commit) && rounded_commit.State == MEM_COMMIT,
        "graphics commit rounds a partial 64-KiB page within its owned reservation");
    auto* mixed_bytes = pool_memory + 3 * 65536 - 16;
    std::memset(mixed_bytes - 16, 0x5a, 96); std::memset(mixed_bytes, 0x39, 64);
    TitleGpuResource mixed, mirror;
    hr = acquire_title_gpu_buffer(mixed_bytes, 64, device.Get(), mixed, D3D12_RESOURCE_FLAG_NONE, true);
    check(SUCCEEDED(hr) && mixed.composite, "GPU buffer spans ESRAM and private graphics storage in one registry");
    if (FAILED(hr) || FAILED(acquire_title_gpu_buffer(pool_alias + 65536 - 16, 16, device.Get(), mirror, D3D12_RESOURCE_FLAG_NONE, true))) return 1;
    if (FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(), nullptr))) return 1;
    const TitleGpuQueuedAccess mirror_writer[]{ {&mirror,true} };
    check(check_title_gpu_snapshot(mixed,mirror_writer,true)==S_FALSE && check_title_gpu_snapshot(mixed,mirror_writer,false)==S_FALSE,
        "queued snapshots detect a mixed buffer's physical ESRAM writer through a different virtual address");
    if (FAILED(begin_title_gpu_buffer(mixed, list.Get(), D3D12_RESOURCE_STATE_COPY_DEST))) return 1;
    check(begin_title_gpu_buffer(mirror, list.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE) == HRESULT_FROM_WIN32(ERROR_BUSY),
          "physical ESRAM aliases cannot run concurrent conflicting GPU intervals");
    void* cpu_alias = nullptr;
    check(map_title_gpu_resource(mirror, &cpu_alias) == E_PENDING && !cpu_alias,
          "CPU aliases wait for the physical page's real GPU interval");
    const UINT remapped_page = 4;
    check(map_title_esram(1, pool_alias, 1, &remapped_page) == HRESULT_FROM_WIN32(ERROR_BUSY) && pool_alias[65536 - 16] == 0x39,
          "remapping cannot retire a physical page in flight");
    // A new view of a page in another thread's GPU interval waits for it instead of failing creation.
    auto* waiting_view = static_cast<unsigned char*>(virtual_allocate(nullptr, 65536, 0x30002000, PAGE_READWRITE));
    if (!waiting_view) return 1;
    std::atomic<HRESULT> waited{E_FAIL};
    std::thread mapper([&] { waited = map_title_esram(1, waiting_view, 1, pool_pages + 2); });
    Sleep(100);
    check(waited.load() == E_FAIL, "a new ESRAM view waits while another thread's GPU interval owns the page");
    void* upload_bytes = nullptr;
    if (FAILED(upload->Map(0, nullptr, &upload_bytes))) return 1;
    std::memset(upload_bytes, 0xa7, 64); upload->Unmap(0, nullptr);
    list->CopyBufferRegion(mixed.resource, 0, upload.Get(), 0, 64);
    if (FAILED(end_title_gpu_buffer(mixed, list.Get()))) return 1;
    const auto finish_pool = [&](UINT64 value) {
        if (FAILED(list->Close())) return false;
        queue->ExecuteCommandLists(1, lists);
        HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!event) return false;
        HRESULT hr = queue->Signal(fence.Get(), value);
        if (SUCCEEDED(hr)) hr = fence->SetEventOnCompletion(value, event);
        const bool done = SUCCEEDED(hr) && WaitForSingleObject(event, 3000) == WAIT_OBJECT_0;
        CloseHandle(event); return done;
    };
    if (!finish_pool(200)) return 1;
    check(mixed_bytes[0] == 0x39 && pool_alias[65536 - 16] == 0x39 && release_title_gpu_resource(mixed, fence.Get(), 200) == E_PENDING,
          "GPU completion alone does not publish pending CPU writeback");
    if (FAILED(complete_title_gpu_resource(mixed, fence.Get(), 200))) return 1;
    check(std::all_of(mixed_bytes, mixed_bytes + 64, [](auto x) { return x == 0xa7; }) &&
        pool_alias[65535] == 0xa7 && mixed_bytes[-1] == 0x5a && mixed_bytes[64] == 0x5a,
        "GPU writes update real ESRAM aliases and the private tail while preserving guards");
    mapper.join();
    check(waited.load() == S_OK && waiting_view[65535] == 0xa7,
          "the waiting ESRAM view maps after the GPU interval and observes its published bytes");
    if (FAILED(map_title_esram(1, waiting_view, 1, nullptr)) || !virtual_free(waiting_view, 0, MEM_RELEASE)) return 1;
    if (FAILED(map_title_esram(1, pool_memory + 2 * 65536, 1, &remapped_page))) return 1;
    std::memset(mixed_bytes, 0x66, 16);
    check(pool_alias[65535] == 0xa7, "remapping an inactive representation changes its physical source without changing the old alias");
    if (FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(), nullptr)) ||
        FAILED(begin_title_gpu_buffer(mixed, list.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE))) return 1;
    check(map_title_gpu_resource(mirror, &cpu_alias) == S_OK && cpu_alias == pool_alias + 65536 - 16,
          "physical ownership refreshes after remapping and preserves the guest CPU address");
    if (cpu_alias) unmap_title_gpu_resource(mirror);
    if (FAILED(begin_title_gpu_buffer(mirror, list.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE))) return 1;
    list->CopyBufferRegion(readback.Get(), 0, mixed.resource, 0, 64);
    if (FAILED(end_title_gpu_buffer(mixed, list.Get())) || FAILED(end_title_gpu_buffer(mirror, list.Get())) || !finish_pool(201)) return 1;
    if (FAILED(readback->Map(0, nullptr, &upload_bytes))) return 1;
    const auto* observed = static_cast<const unsigned char*>(upload_bytes);
    check(std::all_of(observed, observed + 16, [](auto x) { return x == 0x66; }) &&
        std::all_of(observed + 16, observed + 64, [](auto x) { return x == 0xa7; }), "GPU reuse refreshes the new physical page and preserves the private tail");
    readback->Unmap(0, nullptr);
    if (FAILED(complete_title_gpu_resource(mixed, fence.Get(), 201)) || FAILED(complete_title_gpu_resource(mirror, fence.Get(), 201)) ||
        FAILED(release_title_gpu_resource(mixed, fence.Get(), 201)) || FAILED(release_title_gpu_resource(mirror, fence.Get(), 201))) return 1;
    {
        auto* input= reinterpret_cast<UINT32*>(pool_alias+256);
        auto* ddr_output=static_cast<UINT32*>(allocate(64,attributes));
        if (!ddr_output) return 1;
        TitleGpuResource raw_input,raw_outputs;
        if (FAILED(acquire_title_gpu_buffer(input,64,device.Get(),raw_input,D3D12_RESOURCE_FLAG_NONE,true)) ||
            FAILED(acquire_title_gpu_buffer(ddr_output,64,device.Get(),raw_outputs,D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,true))) return 1;
        const HMODULE compiler=LoadLibraryExW(L"d3dcompiler_47.dll",nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32);
        const auto compile=compiler ? reinterpret_cast<decltype(&D3DCompile)>(GetProcAddress(compiler,"D3DCompile")) : nullptr;
        if (!compile) return 1;
        constexpr char source[]="ByteAddressBuffer input:register(t0);RWByteAddressBuffer output:register(u0);"
            "[numthreads(8,1,1)]void main(uint3 id:SV_DispatchThreadID){output.Store(id.x*4,input.Load(id.x*4)^0xDEADBEEFu);}";
        ComPtr<ID3DBlob> shader,errors,serialized;
        hr=compile(source,sizeof source-1,nullptr,nullptr,nullptr,"main","cs_5_0",0,0,&shader,&errors);
        D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV,1,0,0,0};
        D3D12_ROOT_PARAMETER parameters[2]{};
        parameters[0].ParameterType=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        parameters[0].DescriptorTable={1,&range};
        parameters[1].ParameterType=D3D12_ROOT_PARAMETER_TYPE_UAV;
        const D3D12_ROOT_SIGNATURE_DESC root_desc{2,parameters,0,nullptr,D3D12_ROOT_SIGNATURE_FLAG_NONE};
        if (SUCCEEDED(hr)) hr=D3D12SerializeRootSignature(&root_desc,D3D_ROOT_SIGNATURE_VERSION_1,&serialized,nullptr);
        ComPtr<ID3D12RootSignature> root;
        if (SUCCEEDED(hr)) hr=device->CreateRootSignature(0,serialized->GetBufferPointer(),serialized->GetBufferSize(),IID_PPV_ARGS(&root));
        ComPtr<ID3D12PipelineState> pipeline;
        if (SUCCEEDED(hr)) {
            D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
            desc.pRootSignature=root.Get(); desc.CS={shader->GetBufferPointer(),shader->GetBufferSize()};
            hr=device->CreateComputePipelineState(&desc,IID_PPV_ARGS(&pipeline));
        }
        shader.Reset();errors.Reset();serialized.Reset();FreeLibrary(compiler);
        check(SUCCEEDED(hr),"raw buffer load fixture creates a real compute pipeline");
        if (FAILED(hr)) return 1;
        ComPtr<ID3D12DescriptorHeap> heap;
        const D3D12_DESCRIPTOR_HEAP_DESC heap_desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,1,D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,0};
        if (FAILED(device->CreateDescriptorHeap(&heap_desc,IID_PPV_ARGS(&heap)))) return 1;
        D3D12_SHADER_RESOURCE_VIEW_DESC raw{};
        raw.Format=DXGI_FORMAT_R32_TYPELESS;raw.ViewDimension=D3D12_SRV_DIMENSION_BUFFER;
        raw.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        raw.Buffer.FirstElement=raw_input.offset/4+4;raw.Buffer.NumElements=8;raw.Buffer.Flags=D3D12_BUFFER_SRV_FLAG_RAW;
        device->CreateShaderResourceView(raw_input.resource,&raw,heap->GetCPUDescriptorHandleForHeapStart());
        // Third pass writes a UAV inside ESRAM.
        auto* esram_words=reinterpret_cast<UINT32*>(pool_memory+65536+1024); // ESRAM page 2, apart from the input page.
        TitleGpuResource esram_output;
        if (FAILED(acquire_title_gpu_buffer(esram_words,64,device.Get(),esram_output,D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,true))) return 1;
        for (UINT iteration=0;iteration<3;++iteration) {
            auto& raw_output=iteration<2 ? raw_outputs : esram_output;
            auto* output=iteration<2 ? ddr_output : esram_words;
            for (UINT i=0;i<16;++i) input[i]=0xabc00000u+iteration*256+i;
            std::fill(output,output+16,0x5a5a5a5a);
            if (FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(),pipeline.Get())) ||
                FAILED(begin_title_gpu_buffer(raw_input,list.Get(),D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)) ||
                FAILED(begin_title_gpu_buffer(raw_output,list.Get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS))) return 1;
            auto* bound=heap.Get();list->SetDescriptorHeaps(1,&bound);list->SetComputeRootSignature(root.Get());
            list->SetComputeRootDescriptorTable(0,heap->GetGPUDescriptorHandleForHeapStart());
            list->SetComputeRootUnorderedAccessView(1,raw_output.resource->GetGPUVirtualAddress()+raw_output.offset);
            list->Dispatch(1,1,1);
            if (FAILED(end_title_gpu_buffer(raw_input,list.Get())) || FAILED(end_title_gpu_buffer(raw_output,list.Get())) || !finish_pool(202+iteration)) return 1;
            if (FAILED(complete_title_gpu_resource(raw_input,fence.Get(),202+iteration)) ||
                FAILED(complete_title_gpu_resource(raw_output,fence.Get(),202+iteration))) return 1;
            bool exact=true;
            const auto* seen=output;
            for (UINT i=0;i<16;++i) exact=exact && seen[i]==(i<8 ? ((0xabc00000u+iteration*256+i+4)^0xdeadbeefu) : 0x5a5a5a5a);
            check(exact,iteration<2 ? "raw GPU loads honor element offset, bounds, ESRAM bytes and CPU refresh through real fences" :
                "ESRAM UAV writes reach CPU through real fences");
        }
        check(release_title_gpu_resource(raw_input,fence.Get(),204)==S_OK && release_title_gpu_resource(raw_outputs,fence.Get(),204)==S_OK &&
              release_title_gpu_resource(esram_output,fence.Get(),204)==S_OK,
              "raw SRV representations retire only after their real GPU work");
        release(ddr_output,attributes);
    }
    {
        // In-place placement inputs: the reservation re-proves committed DDR under the lock that blocks remapping.
        TitleGpuResource esram_input,ddr_input;
        if (FAILED(acquire_title_gpu_buffer(pool_alias+4096,4096,device.Get(),esram_input,D3D12_RESOURCE_FLAG_NONE,true)) ||
            FAILED(acquire_title_gpu_buffer(pool_memory+3*65536,4096,device.Get(),ddr_input,D3D12_RESOURCE_FLAG_NONE,true))) return 1;
        auto owner=std::make_shared<int>(0);std::shared_ptr<void> lease;TitleGpuQueuedFallback reason{};
        const TitleGpuQueuedAccess in_place[]{ {&esram_input,false,0,true} },snapshot[]{ {&esram_input,false,0,false} },ddr[]{ {&ddr_input,false,0,true} };
        check(!title_gpu_resource_ddr(esram_input) && title_gpu_resource_ddr(ddr_input),"placement DDR proof distinguishes ESRAM pages from committed DDR");
        check(reserve_title_gpu_access(in_place,owner,[](void*){},nullptr,lease,&reason)==S_FALSE && !lease &&
              reason==TitleGpuQueuedFallback::placement_remapped,"an in-place input remapped to ESRAM is declined under the reservation lock");
        check(reserve_title_gpu_access(snapshot,owner,[](void*){},nullptr,lease,&reason)==S_OK && lease,"the same ESRAM input still reserves for a private snapshot");
        lease.reset();
        check(reserve_title_gpu_access(ddr,owner,[](void*){},nullptr,lease,&reason)==S_OK && lease,"a committed DDR placement input reserves in place");
        lease.reset();
        check(release_title_gpu_resource(esram_input,fence.Get(),204)==S_OK && release_title_gpu_resource(ddr_input,fence.Get(),204)==S_OK,
              "in-place placement probes release without GPU work");
    }
    if (FAILED(map_title_esram(1, pool_alias, 1, &remapped_page))) return 1;
    TitleTextureLayout pool_texture;
    pool_texture.bytes = 8192; pool_texture.alignment = 16; pool_texture.context = std::make_shared<int>(0); pool_texture.copy = &linear_sample_copy;
    pool_texture.resource_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    pool_texture.resource_desc.Width = 32; pool_texture.resource_desc.Height = 16;
    pool_texture.resource_desc.DepthOrArraySize = pool_texture.resource_desc.MipLevels = 1;
    pool_texture.resource_desc.Format = DXGI_FORMAT_R11G11B10_FLOAT; pool_texture.resource_desc.SampleDesc.Count = 4;
    pool_texture.resource_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    auto* mixed_texture = pool_memory + 3 * 65536 - 4096;
    check(sample_fixture(pool_texture, 210, mixed_texture), "four-sample texture spans ESRAM and private graphics pages coherently");
    check(!std::memcmp(mixed_texture, pool_alias + 65536 - 4096, 4096), "MSAA writeback reaches the physical ESRAM alias");
    if (original_xg && !bgra_only) {
        hr=create_xg_texture_layout(32,16,1,1,DXGI_FORMAT_R32G8X24_TYPELESS,1,pool_texture,
            D3D11_BIND_DEPTH_STENCIL|D3D11_BIND_SHADER_RESOURCE,4);
        auto* mixed_depth=pool_memory+2*65536-8192;
        check(SUCCEEDED(hr) && sample_fixture(std::move(pool_texture),220,mixed_depth),
            "original depth/stencil planes remain coherent across shared ESRAM and private DDR pages");
        check(!std::memcmp(mixed_depth+8192,pool_alias,65536),"depth/stencil writeback reaches every byte of its real ESRAM alias");
    }
    {
        // Independently allocated transient render targets must publish their final pixels after the last lease retires.
        const UINT captures=argc==3 && std::strcmp(argv[2],"--coherence-churn")==0 ? 32:4;
        auto context=std::make_shared<LinearTextureFixture>();TitleTextureLayout image;
        image.bytes=128;image.alignment=16;image.context=context;image.copy=linear_texture_copy;image.demand_coherence=true;
        auto& d=image.resource_desc;d.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;d.Width=8;d.Height=4;
        d.DepthOrArraySize=d.MipLevels=d.SampleDesc.Count=1;d.Format=DXGI_FORMAT_R8G8B8A8_UNORM;d.Flags=D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        ComPtr<ID3D12DescriptorHeap> targets;ComPtr<ID3D12Fence> capture_fence;
        const D3D12_DESCRIPTOR_HEAP_DESC heap{D3D12_DESCRIPTOR_HEAP_TYPE_RTV,1,D3D12_DESCRIPTOR_HEAP_FLAG_NONE,0};
        if(FAILED(device->CreateDescriptorHeap(&heap,IID_PPV_ARGS(&targets))) || FAILED(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&capture_fence))))return 1;
        HANDLE ready=CreateEventW(nullptr,FALSE,FALSE,nullptr);if(!ready)return 1;
        const auto started=std::chrono::steady_clock::now();
        for(UINT i=0;i<captures;++i) {
            auto* region=static_cast<BYTE*>(virtual_allocate(nullptr,65536,0x30003000,PAGE_READWRITE));if(!region)return 1;
            auto* canonical=region+16;std::memset(region,0x5a,160);TitleGpuResource texture;
            if(acquire_title_gpu_texture(canonical,image,device.Get(),texture)!=S_OK || FAILED(allocator->Reset()) ||
                FAILED(list->Reset(allocator.Get(),nullptr)) || begin_title_gpu_texture(texture,list.Get(),D3D12_RESOURCE_STATE_RENDER_TARGET,true)!=S_OK)return 1;
            const auto view=targets->GetCPUDescriptorHandleForHeapStart();device->CreateRenderTargetView(texture.resource,nullptr,view);
            const FLOAT color[]{(i&1) ? 1.f:0.f,(i&2) ? 1.f:0.f,0,1};list->ClearRenderTargetView(view,color,0,nullptr);
            if(end_title_gpu_texture(texture,list.Get())!=S_OK || FAILED(list->Close()))return 1;
            TitleGpuResource* resources[]{&texture};std::shared_ptr<void> lease;
            if(prepare_title_gpu_submission(resources,lease)!=S_OK)return 1;
            const UINT64 value=i+1;
            queue->ExecuteCommandLists(1,lists);
            if(FAILED(queue->Signal(capture_fence.Get(),value)) || publish_title_gpu_submission(lease,queue.Get(),capture_fence.Get(),value)!=S_OK ||
                release_title_gpu_resource(texture,capture_fence.Get(),value,true)!=S_OK || FAILED(capture_fence->SetEventOnCompletion(value,ready)) ||
                WaitForSingleObject(ready,3000)!=WAIT_OBJECT_0)return 1;
            lease.reset(); // Actual affected path: last-owner retirement publishes the canonical image.
            bool exact=true;
            for(UINT pixel=0;pixel<32;++pixel)exact=exact && canonical[pixel*4]==((i&1) ? 255:0) &&
                canonical[pixel*4+1]==((i&2) ? 255:0) && !canonical[pixel*4+2] && canonical[pixel*4+3]==255;
            for(UINT guard=0;guard<16;++guard)exact=exact && region[guard]==0x5a && canonical[128+guard]==0x5a;
            check(exact,"transient target retirement preserves independent GPU pixels and neighboring canonical bytes");
            if(!virtual_free(region,0,MEM_RELEASE))return 1;
        }
        const auto elapsed=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-started).count();
        CloseHandle(ready);check(context->publications==captures,"every transient native image publishes exactly once");
        std::cout<<"coherence-churn captures="<<captures<<" wall_ms="<<elapsed<<'\n';
    }
    for(bool xmem_graphics : {false,true}) {
        const UINT64 epoch=fence->GetCompletedValue();
        auto* owned=xmem_graphics ? static_cast<BYTE*>(allocate(4*65536,attributes)) : nullptr;
        if(xmem_graphics && !owned)return 1;
        auto* backing=xmem_graphics ? owned : pool_memory;
        TitleGpuResource disjoint_cpu;
        auto* disjoint_bytes=backing+3*65536+4096;
        std::memset(disjoint_bytes,0x77,128);void* disjoint_map=nullptr;
        if(acquire_title_gpu_buffer(disjoint_bytes,128,device.Get(),disjoint_cpu,D3D12_RESOURCE_FLAG_NONE,true)!=S_OK ||
            map_title_gpu_resource(disjoint_cpu,&disjoint_map)!=S_OK)return 1;
        auto context=std::make_shared<LinearTextureFixture>();
        TitleTextureLayout tracked;
        tracked.bytes=128;tracked.alignment=16;tracked.context=context;tracked.copy=linear_texture_copy;tracked.demand_coherence=true;
        tracked.resource_desc.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        tracked.resource_desc.Width=8;tracked.resource_desc.Height=4;
        tracked.resource_desc.DepthOrArraySize=tracked.resource_desc.MipLevels=1;
        tracked.resource_desc.Format=DXGI_FORMAT_R8G8B8A8_UNORM;tracked.resource_desc.SampleDesc.Count=1;
        tracked.resource_desc.Flags=D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        auto* canonical=backing+2*65536+4096;
        auto* physical_alias=xmem_graphics ? canonical : pool_alias+4096;
        std::memset(canonical-16,0x5a,160);
        TitleGpuResource texture,alias;
        auto independent_layout=tracked;independent_layout.context=std::make_shared<LinearTextureFixture>();
        check(acquire_title_gpu_texture(canonical,tracked,device.Get(),texture)==S_OK &&
            acquire_title_gpu_texture(physical_alias,independent_layout,device.Get(),alias)==S_OK,"tracked textures share canonical graphics bytes through native aliases");
        check(texture.resource!=alias.resource,"unidentified independent layout providers retain distinct native representations");
        check(texture.composite && alias.composite,"both graphics reservations and graphics XMem participate in native residency");
        const auto submit=[&](TitleGpuResource& resource,UINT64 value) {
            if(FAILED(end_title_gpu_texture(resource,list.Get())) || FAILED(list->Close()))return false;
            queue->ExecuteCommandLists(1,lists);
            HANDLE ready=CreateEventW(nullptr,FALSE,FALSE,nullptr);if(!ready)return false;
            HRESULT result=queue->Signal(fence.Get(),value);
            if(SUCCEEDED(result))result=fence->SetEventOnCompletion(value,ready);
            const bool done=SUCCEEDED(result) && WaitForSingleObject(ready,3000)==WAIT_OBJECT_0;CloseHandle(ready);
            return done && complete_title_gpu_resource(resource,fence.Get(),value)==S_OK;
        };
        const auto begin=[&](TitleGpuResource& resource,bool read_only) {
            return SUCCEEDED(allocator->Reset()) && SUCCEEDED(list->Reset(allocator.Get(),nullptr)) &&
                begin_title_gpu_texture(resource,list.Get(),read_only ? D3D12_RESOURCE_STATE_COPY_SOURCE : D3D12_RESOURCE_STATE_COPY_DEST,false,nullptr,read_only)==S_OK;
        };
        if(!xmem_graphics) {
            // Titles place textures over reserved graphics pages and commit them before use.
            auto* reserved=static_cast<BYTE*>(virtual_allocate(nullptr,65536,0x30002000,PAGE_READWRITE));
            ComPtr<ID3D12Fence> late_fence;TitleGpuResource late;
            if(!reserved || FAILED(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&late_fence))))return 1;
            auto late_layout=tracked;late_layout.context=std::make_shared<LinearTextureFixture>();
            check(acquire_title_gpu_texture(reserved+4096,late_layout,device.Get(),late)==S_OK,"textures may be placed over reserved graphics pages");
            check(SUCCEEDED(allocator->Reset()) && SUCCEEDED(list->Reset(allocator.Get(),nullptr)) &&
                FAILED(begin_title_gpu_texture(late,list.Get(),D3D12_RESOURCE_STATE_COPY_DEST)) && SUCCEEDED(list->Close()),
                "uncommitted placed textures cannot be used");
            const bool committed=virtual_allocate(reserved,65536,0x30001000,PAGE_READWRITE)==reserved;
            const HRESULT late_begin=SUCCEEDED(allocator->Reset()) && SUCCEEDED(list->Reset(allocator.Get(),nullptr)) ?
                begin_title_gpu_texture(late,list.Get(),D3D12_RESOURCE_STATE_COPY_DEST) : E_FAIL;
            check(committed && late_begin==S_OK &&
                SUCCEEDED(end_title_gpu_texture(late,list.Get())) && SUCCEEDED(list->Close()),"committed placed textures become usable");
            queue->ExecuteCommandLists(1,lists);
            check(SUCCEEDED(queue->Signal(late_fence.Get(),1)) && SUCCEEDED(late_fence->SetEventOnCompletion(1,nullptr)) &&
                complete_title_gpu_resource(late,late_fence.Get(),1)==S_OK &&
                release_title_gpu_resource(late,late_fence.Get(),1)==S_OK,"late-committed placed texture releases");
        }
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};UINT rows=0;UINT64 row_bytes=0,total=0;
        device->GetCopyableFootprints(&tracked.resource_desc,0,1,0,&footprint,&rows,&row_bytes,&total);
        const auto mutate=[&](BYTE value,bool discard=false) {
            void* mapped=nullptr;if(FAILED(upload->Map(0,nullptr,&mapped)))return false;
            std::memset(mapped,value,SIZE_T(total));upload->Unmap(0,nullptr);
            if(discard) {
                if(FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(),nullptr)) ||
                    FAILED(begin_title_gpu_texture(texture,list.Get(),D3D12_RESOURCE_STATE_RENDER_TARGET,true)))return false;
                barrier(list.Get(),texture.resource,D3D12_RESOURCE_STATE_RENDER_TARGET,D3D12_RESOURCE_STATE_COPY_DEST);
            } else if(!begin(texture,false))return false;
            D3D12_TEXTURE_COPY_LOCATION from{},to{};from.pResource=upload.Get();from.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;from.PlacedFootprint=footprint;
            to.pResource=texture.resource;to.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            list->CopyTextureRegion(&to,0,0,0,&from,nullptr);
            if(discard)barrier(list.Get(),texture.resource,D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_RENDER_TARGET);
            return true;
        };
        TitleGpuResource same_page_cpu,same_page_texture;void* same_page_map=nullptr;
        auto* private_texture=disjoint_bytes+4096;
        if(acquire_title_gpu_texture(private_texture,tracked,device.Get(),same_page_texture)!=S_OK ||
            acquire_title_gpu_buffer(private_texture+512,16,device.Get(),same_page_cpu,D3D12_RESOURCE_FLAG_NONE,true)!=S_OK ||
            map_title_gpu_resource(same_page_cpu,&same_page_map)!=S_OK || FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(),nullptr)))return 1;
        check(begin_title_gpu_texture(same_page_texture,list.Get(),D3D12_RESOURCE_STATE_COPY_DEST)==HRESULT_FROM_WIN32(ERROR_BUSY),
            "tracked DDR texture still excludes a disjoint CPU map inside its protected 4-KiB page");
        if(FAILED(list->Close()) || unmap_title_gpu_resource(same_page_cpu)!=S_OK ||
            release_title_gpu_resource(same_page_cpu,fence.Get(),fence->GetCompletedValue())!=S_OK ||
            release_title_gpu_resource(same_page_texture,fence.Get(),fence->GetCompletedValue())!=S_OK)return 1;
        const bool began=texture.resource && alias.resource && mutate(0xa7);
        check(began,"tracked GPU texture accepts a disjoint live CPU mapping in its canonical parent");
        std::atomic<bool> batch_requested{false};
        if(!began || end_title_gpu_texture(texture,list.Get())!=S_OK || set_title_gpu_batch_request(texture,&batch_requested)!=S_OK)return 1;
        const auto saved_clear=texture.clear;texture.clear.depth=1;
        check(can_begin_title_gpu_resource(texture,list.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,queue.Get())==E_PENDING &&
            begin_title_gpu_texture(texture,list.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,false,nullptr,true,queue.Get())==E_PENDING,
            "a changed clear interpretation requires a batch boundary before resuming the native image");
        texture.clear=saved_clear;
        if(begin_title_gpu_texture(texture,list.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,false,nullptr,true,queue.Get())!=S_OK)return 1;
        D3D12_TEXTURE_COPY_LOCATION batch_from{},batch_to{};batch_from.pResource=texture.resource;batch_from.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        batch_to.pResource=readback.Get();batch_to.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;batch_to.PlacedFootprint=footprint;
        list->CopyTextureRegion(&batch_to,0,0,0,&batch_from,nullptr);
        if(!submit(texture,(epoch+500)))return 1;
        void* batch_pixels=nullptr;if(FAILED(readback->Map(0,nullptr,&batch_pixels)))return 1;
        bool batch_exact=true;
        for(UINT y=0;y<rows;++y)for(UINT64 x=0;x<row_bytes;++x)
            batch_exact=batch_exact && static_cast<BYTE*>(batch_pixels)[footprint.Offset+SIZE_T(y)*footprint.Footprint.RowPitch+x]==0xa7;
        readback->Unmap(0,nullptr);
        check(batch_exact && context->uploads==1,"a tracked texture write followed by a read in one native batch preserves GPU contents without a second upload");
        MEMORY_BASIC_INFORMATION state{};
        check(VirtualQuery(canonical,&state,sizeof state) && state.Protect==PAGE_NOACCESS && context->publications==0,
            "completed GPU texture stays resident; canonical reads remain protected until publication");
        auto* unrelated=allocate(65536,attributes);
        if(!unrelated)return 1;
        release(unrelated,attributes);
        check(context->publications==0 && VirtualQuery(canonical,&state,sizeof state) && state.Protect==PAGE_NOACCESS,
            "freeing unrelated graphics XMem preserves pending native residency and CPU protection");
        if(!begin(texture,true) || !submit(texture,(epoch+501)))return 1;
        check(context->uploads==1 && context->publications==0,"unchanged GPU reuse skips CPU upload and publication");
        BYTE first=0,second=0;
        std::thread reader([&]{first=*static_cast<volatile BYTE*>(canonical);});
        std::thread alias_reader([&]{second=*static_cast<volatile BYTE*>(physical_alias);});
        reader.join();alias_reader.join();
        check(first==0xa7 && second==0xa7 && context->publications==1 && canonical[-1]==0x5a && canonical[128]==0x5a,
            "concurrent reads through both aliases publish one complete GPU image and preserve guards");
        const UINT before_retry=context->uploads;
        context->fail_upload=true;texture.clear.depth=1;
        check(!begin(texture,true),"failed layout conversion does not publish new residency metadata");
        if(FAILED(list->Close()))return 1;
        context->fail_upload=false;
        if(!begin(texture,true) || !submit(texture,(epoch+502)))return 1;
        check(context->uploads==before_retry+2,"retry under changed clear metadata must perform the previously failed conversion");
        const UINT before_cpu_write=context->uploads;
        physical_alias[0]=0x39;
        if(!begin(texture,true))return 1;
        D3D12_TEXTURE_COPY_LOCATION from{},to{};from.pResource=texture.resource;from.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        to.pResource=readback.Get();to.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;to.PlacedFootprint=footprint;
        list->CopyTextureRegion(&to,0,0,0,&from,nullptr);
        if(!submit(texture,(epoch+503)))return 1;
        void* mapped=nullptr;if(FAILED(readback->Map(0,nullptr,&mapped)))return 1;
        check(static_cast<BYTE*>(mapped)[0]==0x39 && static_cast<BYTE*>(mapped)[1]==0xa7 && context->uploads==before_cpu_write+1,
            "CPU write through a physical alias invalidates the resident texture before the next GPU read");
        readback->Unmap(0,nullptr);
        if(!mutate(0xb8) || !submit(texture,(epoch+504)))return 1;
        wchar_t temporary[MAX_PATH]{},file_name[MAX_PATH]{};
        if(!GetTempPathW(MAX_PATH,temporary) || !GetTempFileNameW(temporary,L"xgw",0,file_name))return 1;
        HANDLE file=CreateFileW(file_name,GENERIC_READ|GENERIC_WRITE,0,nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_TEMPORARY|FILE_FLAG_DELETE_ON_CLOSE,nullptr);
        if(file==INVALID_HANDLE_VALUE){DeleteFileW(file_name);return 1;}
        BYTE byte=0x6c;DWORD transferred=0;
        const auto read_file=reinterpret_cast<decltype(&ReadFile)>(resolve_kernelx({"kernelx.dll","ReadFile",0}));
        const bool io=WriteFile(file,&byte,1,&transferred,nullptr) && SetFilePointer(file,0,nullptr,FILE_BEGIN)==0 &&
            read_file && read_file(file,physical_alias,1,&transferred,nullptr) && transferred==1;
        CloseHandle(file);
        check(io && canonical[0]==0x6c && canonical[1]==0xb8 && context->publications==2,
            "kernel I/O flushes pending GPU bytes before writing a protected canonical alias");
        if(!mutate(0xc9) || !submit(texture,(epoch+505)) || !begin(alias,true))return 1;
        from.pResource=alias.resource;
        list->CopyTextureRegion(&to,0,0,0,&from,nullptr);
        if(!submit(alias,(epoch+506)) || FAILED(readback->Map(0,nullptr,&mapped)))return 1;
        check(static_cast<BYTE*>(mapped)[0]==0xc9 && context->publications==3,
            "a distinct GPU representation synchronizes a pending writer through physical identity");
        readback->Unmap(0,nullptr);
        if(!mutate(0xda) || !submit(texture,(epoch+507)))return 1;
        SetLastError(0x13579);
        const BYTE observed=*static_cast<volatile BYTE*>(physical_alias);
        check(observed==0xda && GetLastError()==0x13579,"fault-driven publication preserves the guest thread's last error");
        if(!mutate(0xeb) || !submit(texture,(epoch+508)))return 1;
        const UINT before_discard=context->publications;
        if(!mutate(0xfc,true) || !submit(texture,(epoch+509)))return 1;
        check(context->publications==before_discard,"full overwrite discards obsolete GPU contents without publishing them to CPU");
        check(physical_alias[0]==0xfc,"full overwrite publishes its latest canonical image on demand");
        ComPtr<ID3D12Fence> gate,queued;
        if(FAILED(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&gate))) ||
            FAILED(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&queued))) || !mutate(0x8e) ||
            FAILED(end_title_gpu_texture(texture,list.Get())) || FAILED(list->Close()))return 1;
        std::shared_ptr<void> lease;
        TitleGpuResource* pending_resources[]{&texture};
        TitleGpuResource* invalid_resources[]{nullptr};
        check(prepare_title_gpu_submission(invalid_resources,lease)==E_INVALIDARG && !lease,
            "queued resource preparation rejects null handles before submission");
        TitleGpuResource* duplicate_resources[]{&texture,&texture};
        check(prepare_title_gpu_submission(duplicate_resources,lease)==E_INVALIDARG && !lease,
            "queued resource preparation rejects duplicate ownership before submission");
        check(prepare_title_gpu_submission(pending_resources,lease)==S_OK && lease,
            "tracked submission retains native resources before GPU execution");
        if(!lease || FAILED(queue->Wait(gate.Get(),1)))return 1;
        queue->ExecuteCommandLists(1,lists);
        if(FAILED(queue->Signal(queued.Get(),1)) || publish_title_gpu_submission(lease,queue.Get(),queued.Get(),1)!=S_OK)return 1;
        ComPtr<ID3D12CommandAllocator> clear_allocator;ComPtr<ID3D12GraphicsCommandList> clear_list;
        ComPtr<ID3D12DescriptorHeap> clear_heap;
        const D3D12_DESCRIPTOR_HEAP_DESC heap_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV,1,D3D12_DESCRIPTOR_HEAP_FLAG_NONE,0};
        if(FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(&clear_allocator))) ||
            FAILED(device->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,clear_allocator.Get(),nullptr,IID_PPV_ARGS(&clear_list))) ||
            FAILED(device->CreateDescriptorHeap(&heap_desc,IID_PPV_ARGS(&clear_heap))))return 1;
        const auto clear_target=clear_heap->GetCPUDescriptorHandleForHeapStart();device->CreateRenderTargetView(texture.resource,nullptr,clear_target);
        check(queued->GetCompletedValue()==0,"the resident-clear control starts behind an unsignaled native queue gate");
        texture.clear.depth^=1; // Full overwrite has no dependency on the previous logical clear registers.
        check(begin_title_gpu_texture(texture,clear_list.Get(),D3D12_RESOURCE_STATE_RENDER_TARGET,true,nullptr,false,queue.Get())==S_OK,
            "an ordered full clear reuses resident native storage without waiting for the preceding GPU fence");
        const FLOAT clear_color[]{108.0f/255,108.0f/255,108.0f/255,108.0f/255};
        clear_list->ClearRenderTargetView(clear_target,clear_color,0,nullptr);
        std::shared_ptr<void> clear_lease;
        if(end_title_gpu_texture(texture,clear_list.Get())!=S_OK || FAILED(clear_list->Close()) ||
            prepare_title_gpu_submission(pending_resources,clear_lease)!=S_OK)return 1;
        ID3D12CommandList* clears[]{clear_list.Get()};queue->ExecuteCommandLists(1,clears);
        if(FAILED(queue->Signal(queued.Get(),2)) || publish_title_gpu_submission(clear_lease,queue.Get(),queued.Get(),2)!=S_OK)return 1;
        check(queued->GetCompletedValue()==0,"resident clear publication preserves real pending native completion");
        void* blocked=nullptr;
        check(map_title_gpu_resource(texture,&blocked)==E_PENDING && !blocked &&
            map_title_gpu_resource(alias,&blocked)==E_PENDING && !blocked,
            "nonblocking maps preserve pending status for queued writers through either physical alias");
        check(queued->GetCompletedValue()==0 && release_title_gpu_resource(texture,fence.Get(),(epoch+509))==S_OK,
            "logical resource release does not destroy a submitted native image before its fence");
        HANDLE entered=CreateEventW(nullptr,FALSE,FALSE,nullptr),read_done=CreateEventW(nullptr,FALSE,FALSE,nullptr);
        if(!entered || !read_done)return 1;
        BYTE queued_byte=0;
        std::thread queued_reader([&] {SetEvent(entered);queued_byte=*static_cast<volatile BYTE*>(physical_alias);SetEvent(read_done);});
        const bool started=WaitForSingleObject(entered,3000)==WAIT_OBJECT_0;
        const bool excluded=WaitForSingleObject(read_done,30)==WAIT_TIMEOUT;
        const auto released=gate->Signal(1);
        const bool visible=WaitForSingleObject(read_done,3000)==WAIT_OBJECT_0;
        queued_reader.join();CloseHandle(entered);CloseHandle(read_done);
        check(started && excluded && SUCCEEDED(released) && visible && queued_byte==0x6c,
            "CPU reads through a physical alias wait for the queued GPU fence and receive its actual pixels");
        lease.reset();clear_lease.reset();
        check(release_title_gpu_resource(alias,fence.Get(),(epoch+509))==S_OK && physical_alias[0]==0x6c,
            "queued pins retire before the final canonical alias detaches");
        check(VirtualQuery(canonical,&state,sizeof state) && state.Protect==PAGE_READWRITE,"last tracked owner restores the guest page protection");
        check(disjoint_map==disjoint_bytes && std::all_of(disjoint_bytes,disjoint_bytes+128,[](BYTE value){return value==0x77;}) &&
            VirtualQuery(disjoint_bytes,&state,sizeof state) && state.Protect==PAGE_READWRITE,
            "texture GPU reuse, CPU faults and retirement preserve the independent CPU map and bytes");
        check(unmap_title_gpu_resource(disjoint_cpu)==S_OK && release_title_gpu_resource(disjoint_cpu,fence.Get(),(epoch+509))==S_OK,
            "independent CPU mapping retires through its existing ownership contract");
        if(owned) {
            release(owned,attributes);
            check(VirtualQuery(owned,&state,sizeof state) && state.State==MEM_FREE,
                "graphics XMem releases its native mapping and reservation after final retirement");
        }
        if(!xmem_graphics) {
            // Reference 14056ada0/140570490: distinct descriptions over shared ESRAM keep separate native images.
            auto narrow=tracked,wide=tracked;
            auto narrow_context=std::make_shared<LinearTextureFixture>(),wide_context=std::make_shared<LinearTextureFixture>();
            narrow.context=narrow_context;wide.context=wide_context;wide.resource_desc.Format=DXGI_FORMAT_R10G10B10A2_UNORM;
            TitleGpuResource first,second;
            check(acquire_title_gpu_texture(canonical,narrow,device.Get(),first)==S_OK &&
                acquire_title_gpu_texture(physical_alias,wide,device.Get(),second)==S_OK,"distinct descriptions bind the same ESRAM pages");
            const auto write=[&](TitleGpuResource& target,BYTE value,UINT64 signal) {
                void* mapped=nullptr;if(FAILED(upload->Map(0,nullptr,&mapped)))return false;
                std::memset(mapped,value,SIZE_T(total));upload->Unmap(0,nullptr);
                if(!begin(target,false))return false;
                auto layout=footprint;layout.Footprint.Format=target.resource->GetDesc().Format;
                D3D12_TEXTURE_COPY_LOCATION from{},to{};from.pResource=upload.Get();from.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;from.PlacedFootprint=layout;
                to.pResource=target.resource;to.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                list->CopyTextureRegion(&to,0,0,0,&from,nullptr);
                return submit(target,signal);
            };
            const UINT64 base=fence->GetCompletedValue();
            if(!first.resource || !second.resource || !write(first,0x21,base+1) || !write(second,0x43,base+2))return 1;
            check(narrow_context->publications==0 && wide_context->publications==0,
                "a GPU writer with another description does not publish the pending ESRAM image");
            const UINT uploads=narrow_context->uploads;
            if(!begin(first,true))return 1;
            D3D12_TEXTURE_COPY_LOCATION from{},to{};from.pResource=first.resource;from.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            to.pResource=readback.Get();to.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;to.PlacedFootprint=footprint;
            list->CopyTextureRegion(&to,0,0,0,&from,nullptr);
            void* mapped=nullptr;
            if(!submit(first,base+3) || FAILED(readback->Map(0,nullptr,&mapped)))return 1;
            check(static_cast<BYTE*>(mapped)[0]==0x21 && narrow_context->uploads==uploads,
                "each ESRAM description keeps its resident native contents without reloading");
            readback->Unmap(0,nullptr);
            second.clear.depth=1; // Changed clear registers republish the newer image for its own re-decode.
            if(!begin(second,true) || !submit(second,base+4))return 1;
            check(wide_context->publications==1 && narrow_context->publications==0,
                "a newer ESRAM image republishes without forcing a readback of the older pending image");
            {
                // Reads of aliased ESRAM pages may share one list; a writer still waits.
                auto third_layout=tracked;third_layout.context=std::make_shared<LinearTextureFixture>();TitleGpuResource third;
                if(acquire_title_gpu_texture(canonical,third_layout,device.Get(),third)!=S_OK)return 1;
                if(FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(),nullptr)))return 1;
                const HRESULT first_read=begin_title_gpu_texture(first,list.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,false,nullptr,true);
                const HRESULT second_read=begin_title_gpu_texture(second,list.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,false,nullptr,true);
                check(first_read==S_OK && second_read==S_OK,"aliased ESRAM descriptions are read together in one list");
                check(begin_title_gpu_texture(third,list.Get(),D3D12_RESOURCE_STATE_COPY_DEST)==HRESULT_FROM_WIN32(ERROR_BUSY),
                    "a writer of shared ESRAM pages waits for the readers");
                if(FAILED(first_read) || FAILED(second_read))return 1;
                if(FAILED(end_title_gpu_texture(first,list.Get())) || FAILED(end_title_gpu_texture(second,list.Get())) || FAILED(list->Close()))return 1;
                queue->ExecuteCommandLists(1,lists);
                if(FAILED(queue->Signal(fence.Get(),base+5)) || FAILED(fence->SetEventOnCompletion(base+5,nullptr)))return 1;
                check(complete_title_gpu_resource(first,fence.Get(),base+5)==S_OK && complete_title_gpu_resource(second,fence.Get(),base+5)==S_OK &&
                    release_title_gpu_resource(third,fence.Get(),base+5)==S_OK,"shared ESRAM readers retire independently");
            }
            auto* unrelated_view=virtual_allocate(nullptr,65536,0x30002000,PAGE_READWRITE);const UINT unrelated_page=7;
            check(unrelated_view && map_title_esram(1,unrelated_view,1,&unrelated_page)==S_OK &&
                narrow_context->publications==0 && wide_context->publications==1,
                "mapping an unrelated ESRAM page keeps other pending images resident (1401de820 range invalidation)");
            if(!unrelated_view || FAILED(map_title_esram(1,unrelated_view,1,nullptr)) || !virtual_free(unrelated_view,0,MEM_RELEASE))return 1;
            const BYTE observed=*static_cast<volatile BYTE*>(canonical);
            check(observed==0x43 && narrow_context->publications==1 && wide_context->publications==1 && canonical[-1]==0x5a,
                "later CPU access skips superseded ESRAM pages of the older image, so the newest bytes win");
            check(release_title_gpu_resource(first,fence.Get(),base+4)==S_OK && release_title_gpu_resource(second,fence.Get(),base+4)==S_OK,
                "independent ESRAM descriptions retire through their fences");

            // Dropping an unrelated virtual view of the ESRAM prefix must not publish
            // a mixed image or invalidate its DDR tail.
            auto* mixed_base=pool_memory+3*65536-64;
            auto* transient=static_cast<BYTE*>(virtual_allocate(nullptr,3*65536,0x30002000,PAGE_READWRITE));
            if(!transient || map_title_esram(1,transient+2*65536,1,&remapped_page)!=S_OK){std::fprintf(stderr,"mixed ESRAM step failed at %d error=%lu\n",__LINE__,GetLastError());return 1;}
            auto mixed_layout=tracked;auto mixed_context=std::make_shared<LinearTextureFixture>();
            mixed_layout.context=mixed_context;
            TitleGpuResource mixed_image;
            if(acquire_title_gpu_texture(mixed_base,mixed_layout,device.Get(),mixed_image)!=S_OK ||
               !write(mixed_image,0xcd,base+6))return 1;
            const auto initial_uploads=mixed_context->uploads;
            const auto sealed=[](void* address) {
                MEMORY_BASIC_INFORMATION info{};
                return VirtualQuery(address,&info,sizeof info) && info.Protect==PAGE_NOACCESS;
            };
            const UINT repeats[]{remapped_page,remapped_page};
            if(map_title_esram(1,transient,2,repeats)!=S_OK){std::fprintf(stderr,"mixed ESRAM step failed at %d error=%lu\n",__LINE__,GetLastError());return 1;}
            check(sealed(transient+65535) && sealed(transient+2*65536-1) && sealed(transient+3*65536-1) && sealed(mixed_base+64),
                "mixed texture seals repeated ESRAM aliases inserted before an existing view and the DDR tail");
            if(!virtual_free(transient,65536,MEM_DECOMMIT)){std::fprintf(stderr,"mixed ESRAM step failed at %d error=%lu\n",__LINE__,GetLastError());return 1;}
            check(!mixed_context->publications && sealed(pool_alias+65535) && sealed(mixed_base+64),
                "decommitting an external ESRAM alias preserves the unpublished mixed texture");
            if(map_title_esram(1,transient,1,&remapped_page)!=S_OK){std::fprintf(stderr,"mixed ESRAM step failed at %d error=%lu\n",__LINE__,GetLastError());return 1;}
            check(sealed(transient+65535) && sealed(transient+2*65536-1) && sealed(transient+3*65536-1),
                "a replacement virtual view inherits pending physical protection alongside its neighbours");
            if(!virtual_free(transient,0,MEM_RELEASE)){std::fprintf(stderr,"mixed ESRAM step failed at %d error=%lu\n",__LINE__,GetLastError());return 1;}
            check(!mixed_context->publications && sealed(mixed_base),"releasing an alternate reservation preserves the pending image");
            if(!begin(mixed_image,true))return 1;
            from.pResource=mixed_image.resource;
            list->CopyTextureRegion(&to,0,0,0,&from,nullptr);
            if(!submit(mixed_image,base+7) || FAILED(readback->Map(0,nullptr,&mapped)))return 1;
            bool preserved=true;
            for(UINT y=0;y<rows;++y)for(UINT64 x=0;x<row_bytes;++x)
                preserved=preserved && static_cast<BYTE*>(mapped)[footprint.Offset+SIZE_T(y)*footprint.Footprint.RowPitch+x]==0xcd;
            readback->Unmap(0,nullptr);
            check(preserved && !mixed_context->publications && mixed_context->uploads==initial_uploads,
                "alternate ESRAM view teardown keeps the native mixed image without a round trip");
            check(*static_cast<volatile BYTE*>(pool_alias+65535)==0xcd && mixed_base[64]==0xcd &&
                mixed_base[127]==0xcd && mixed_context->publications==1,
                "the first remaining CPU alias reads the mixed image and publishes it exactly once");
            if(FAILED(release_title_gpu_resource(mixed_image,fence.Get(),base+7)))return 1;
        }
    }
    {
        // A GPU-written depth image publishes expanded HTILE, so shader reads that bypass the depth
        // block decode the same image and must reuse it instead of a readback/re-upload round trip.
        auto* canonical=static_cast<BYTE*>(allocate(65536,attributes));
        if(!canonical)return 1;
        std::memset(canonical,0x3c,128);
        auto context=std::make_shared<LinearTextureFixture>();
        TitleTextureLayout depth;
        depth.bytes=128;depth.alignment=16;depth.context=context;depth.copy=linear_texture_copy;depth.demand_coherence=true;
        depth.resource_desc.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;depth.resource_desc.Width=8;depth.resource_desc.Height=4;
        depth.resource_desc.DepthOrArraySize=depth.resource_desc.MipLevels=1;depth.resource_desc.SampleDesc.Count=1;
        depth.resource_desc.Format=DXGI_FORMAT_R32_TYPELESS;depth.resource_desc.Flags=D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        TitleGpuResource texture;
        if(acquire_title_gpu_texture(canonical,depth,device.Get(),texture)!=S_OK)return 1;
        UINT64 value=fence->GetCompletedValue()+1;
        const auto use=[&](bool read_only) {
            if(FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(),nullptr)) ||
                begin_title_gpu_texture(texture,list.Get(),read_only ? D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_DEPTH_WRITE,
                    false,nullptr,read_only)!=S_OK || FAILED(end_title_gpu_texture(texture,list.Get())) || FAILED(list->Close()))return false;
            queue->ExecuteCommandLists(1,lists);
            HANDLE ready=CreateEventW(nullptr,FALSE,FALSE,nullptr);if(!ready)return false;
            const UINT64 signal=value++;HRESULT result=queue->Signal(fence.Get(),signal);
            if(SUCCEEDED(result))result=fence->SetEventOnCompletion(signal,ready);
            const bool done=SUCCEEDED(result) && WaitForSingleObject(ready,3000)==WAIT_OBJECT_0;CloseHandle(ready);
            return done && complete_title_gpu_resource(texture,fence.Get(),signal)==S_OK;
        };
        check(use(false) && use(true) && use(false) && context->uploads==1 && context->publications==0,
            "GPU-written depth alternates depth and bypassing shader reads without readback or re-upload");
        canonical[0]=0x11;
        check(context->publications==1 && use(true) && context->uploads==2,"a CPU write still re-uploads depth for a bypassing read");
        check(use(false) && context->uploads==3,
            "an image decoded for a bypassing read is re-decoded through the depth block before depth use");
        release(canonical,attributes);
        TitleGpuResource refused;
        check(FAILED(acquire_title_gpu_texture(canonical,depth,device.Get(),refused)),
            "XMemFree refuses new texture bindings while a recorded owner retains the allocation");
        check(use(false),"an existing texture owner still executes after XMemFree requested retirement");
        if(FAILED(release_title_gpu_resource(texture,fence.Get(),value-1)))return 1;
        MEMORY_BASIC_INFORMATION retired{};VirtualQuery(canonical,&retired,sizeof retired);
        check(retired.State==MEM_FREE,"last retained texture owner completes the deferred XMemFree exactly once");
    }
    {
        // CreateTexture1D (reference 1401cb030) keeps a native TEXTURE1D resident through the same
        // upload/publication path as 2D textures.
        auto* canonical=static_cast<BYTE*>(allocate(65536,attributes));
        if(!canonical)return 1;
        for(UINT i=0;i<32;++i)canonical[i]=BYTE(i*7+1);
        auto context=std::make_shared<LinearTextureFixture>();context->height=1;
        TitleTextureLayout line;
        line.bytes=32;line.alignment=16;line.context=context;line.copy=linear_texture_copy;line.demand_coherence=true;
        line.resource_desc.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE1D;line.resource_desc.Width=8;line.resource_desc.Height=1;
        line.resource_desc.DepthOrArraySize=line.resource_desc.MipLevels=1;line.resource_desc.SampleDesc.Count=1;
        line.resource_desc.Format=DXGI_FORMAT_R8G8B8A8_UNORM;
        TitleGpuResource texture;
        check(acquire_title_gpu_texture(canonical,line,device.Get(),texture)==S_OK && texture.resource &&
            texture.resource->GetDesc().Dimension==D3D12_RESOURCE_DIMENSION_TEXTURE1D,"1D layouts acquire a native TEXTURE1D resource");
        if(!texture.resource)return 1;
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
        device->GetCopyableFootprints(&line.resource_desc,0,1,0,&footprint,nullptr,nullptr,nullptr);
        UINT64 value=fence->GetCompletedValue()+1;
        const auto submit=[&]() {
            if(FAILED(end_title_gpu_texture(texture,list.Get())) || FAILED(list->Close()))return false;
            queue->ExecuteCommandLists(1,lists);
            HANDLE ready=CreateEventW(nullptr,FALSE,FALSE,nullptr);if(!ready)return false;
            const UINT64 signal=value++;HRESULT result=queue->Signal(fence.Get(),signal);
            if(SUCCEEDED(result))result=fence->SetEventOnCompletion(signal,ready);
            const bool done=SUCCEEDED(result) && WaitForSingleObject(ready,3000)==WAIT_OBJECT_0;CloseHandle(ready);
            return done && complete_title_gpu_resource(texture,fence.Get(),signal)==S_OK;
        };
        D3D12_TEXTURE_COPY_LOCATION image{},bytes{};
        image.pResource=texture.resource;image.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        bytes.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;bytes.PlacedFootprint=footprint;
        bytes.pResource=readback.Get();
        if(FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(),nullptr)) ||
            begin_title_gpu_texture(texture,list.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,false,nullptr,true)!=S_OK)return 1;
        list->CopyTextureRegion(&bytes,0,0,0,&image,nullptr);
        void* mapped=nullptr;
        if(!submit() || FAILED(readback->Map(0,nullptr,&mapped)))return 1;
        check(!std::memcmp(mapped,canonical,32) && context->uploads==1,"1D canonical texels reach the native resource");
        readback->Unmap(0,nullptr);
        for(bool write : {false,true}) {
            void* address=nullptr;
            check(map_title_gpu_resource(texture,&address,true,write)==S_OK && address==canonical && static_cast<BYTE*>(address)[0]==1,
                "canonical read/write maps publish bytes through the existing ownership gate");
            if(!address)return 1;
            if(write)static_cast<BYTE*>(address)[0]^=0x71;
            if(unmap_title_gpu_resource(texture)!=S_OK || FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(),nullptr)) ||
                begin_title_gpu_texture(texture,list.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,false,nullptr,true)!=S_OK)return 1;
            list->CopyTextureRegion(&bytes,0,0,0,&image,nullptr);
            if(!submit() || FAILED(readback->Map(0,nullptr,&mapped)))return 1;
            check(context->uploads==(write ? 2u:1u) && !std::memcmp(mapped,canonical,32),
                "CPU reads preserve residency without another upload; CPU writes invalidate it and reach exact GPU pixels");
            readback->Unmap(0,nullptr);
        }
        if(FAILED(upload->Map(0,nullptr,&mapped)))return 1;
        std::memset(mapped,0xc3,32);upload->Unmap(0,nullptr);
        bytes.pResource=upload.Get();
        if(FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(),nullptr)) ||
            begin_title_gpu_texture(texture,list.Get(),D3D12_RESOURCE_STATE_COPY_DEST)!=S_OK)return 1;
        list->CopyTextureRegion(&image,0,0,0,&bytes,nullptr);
        if(!submit())return 1;
        check(context->publications==0 && *static_cast<volatile BYTE*>(canonical+31)==0xc3 && context->publications==1,
            "1D GPU writes publish to canonical bytes on CPU access");
        // Two ordered fills replace every byte, including any metadata. Gaps and
        // ownership conflicts must leave the pending image intact.
        canonical[32]=0x6b;
        if(FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(),nullptr)) ||
            begin_title_gpu_texture(texture,list.Get(),D3D12_RESOURCE_STATE_COPY_DEST)!=S_OK)return 1;
        list->CopyTextureRegion(&image,0,0,0,&bytes,nullptr);
        if(!submit())return 1;
        auto* words=reinterpret_cast<UINT*>(canonical);
        const TitleDmaFill prefix{words,2,0xaabbccddu},tail{words+2,6,0x11223344u};
        UINT dma_consumed=99;
        check(try_fill_title_gpu_texture(prefix,{},dma_consumed)==S_FALSE && !dma_consumed &&
            try_fill_title_gpu_texture(prefix,{words+3,5,0},dma_consumed)==S_FALSE && !dma_consumed &&
            try_fill_title_gpu_texture(prefix,{words+1,7,0},dma_consumed)==S_FALSE && !dma_consumed &&
            try_fill_title_gpu_texture(prefix,{words+2,7,0},dma_consumed)==S_FALSE && !dma_consumed,
            "partial, discontiguous, overlapping and oversized DMA fills retain normal CPU publication");
        const TitleGpuQueuedAccess read_texture[]{{&texture,false}};
        std::shared_ptr<void> held_read;
        if(reserve_title_gpu_access(read_texture,context,[](void*){},nullptr,held_read)!=S_OK)return 1;
        check(try_fill_title_gpu_texture(prefix,tail,dma_consumed)==S_FALSE && !dma_consumed,"a queued texture reader blocks a full DMA overwrite");
        held_read.reset();
        check(try_fill_title_gpu_texture(prefix,tail,dma_consumed)==S_OK && dma_consumed==2 && context->publications==1 &&
            std::all_of(words,words+2,[&](UINT word){return word==prefix.pattern;}) &&
            std::all_of(words+2,words+8,[&](UINT word){return word==tail.pattern;}) &&
            canonical[32]==0x6b && context->publications==1,
            "two consecutive DMA fills replace a sealed DDR image without reading GPU pixels or touching padding");
        bytes.pResource=readback.Get();
        if(FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(),nullptr)) ||
            begin_title_gpu_texture(texture,list.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,false,nullptr,true)!=S_OK)return 1;
        list->CopyTextureRegion(&bytes,0,0,0,&image,nullptr);
        if(!submit() || FAILED(readback->Map(0,nullptr,&mapped)))return 1;
        check(!std::memcmp(mapped,canonical,32),"the next GPU read sees both DMA fills instead of the old resident image");
        readback->Unmap(0,nullptr);
        bytes.pResource=upload.Get();
        // Titles pack small images into one DDR page (FH2 luminance chain). A neighbour in disjoint
        // bytes keeps its own native image; only CPU access publishes the pending writer.
        for(UINT i=0;i<32;++i)canonical[256+i]=BYTE(0x90+i); // Before the GPU write: CPU stores publish sealed pages.
        if(FAILED(upload->Map(0,nullptr,&mapped)))return 1;
        std::memset(mapped,0x5e,32);upload->Unmap(0,nullptr);
        if(FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(),nullptr)) ||
            begin_title_gpu_texture(texture,list.Get(),D3D12_RESOURCE_STATE_COPY_DEST)!=S_OK)return 1;
        list->CopyTextureRegion(&image,0,0,0,&bytes,nullptr);
        if(!submit())return 1;
        auto neighbour_context=std::make_shared<LinearTextureFixture>();neighbour_context->height=1;
        auto neighbour_line=line;neighbour_line.context=neighbour_context;
        TitleGpuResource neighbour;
        check(acquire_title_gpu_texture(canonical+256,neighbour_line,device.Get(),neighbour)==S_OK && neighbour.resource,
            "a second 1D image binds disjoint bytes of the same page");
        if(!neighbour.resource)return 1;
        image.pResource=neighbour.resource;bytes.pResource=readback.Get();
        if(FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(),nullptr)) ||
            begin_title_gpu_texture(neighbour,list.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,false,nullptr,true)!=S_OK)return 1;
        list->CopyTextureRegion(&bytes,0,0,0,&image,nullptr);
        if(FAILED(end_title_gpu_texture(neighbour,list.Get())) || FAILED(list->Close()))return 1;
        queue->ExecuteCommandLists(1,lists);
        {
            HANDLE ready=CreateEventW(nullptr,FALSE,FALSE,nullptr);if(!ready)return 1;
            const UINT64 signal=value++;HRESULT result=queue->Signal(fence.Get(),signal);
            if(SUCCEEDED(result))result=fence->SetEventOnCompletion(signal,ready);
            const bool done=SUCCEEDED(result) && WaitForSingleObject(ready,3000)==WAIT_OBJECT_0;CloseHandle(ready);
            if(!done || complete_title_gpu_resource(neighbour,fence.Get(),signal)!=S_OK)return 1;
        }
        if(FAILED(readback->Map(0,nullptr,&mapped)))return 1;
        check(try_fill_title_gpu_texture(prefix,tail,dma_consumed)==S_FALSE && !dma_consumed,"a neighbour on a shared page retains normal DMA publication");
        check(context->publications==1 && neighbour_context->uploads==1 && !std::memcmp(mapped,canonical+256,32),
            "a byte-disjoint neighbour on a shared page uploads its own bytes without publishing the pending writer");
        readback->Unmap(0,nullptr);
        check(*static_cast<volatile BYTE*>(canonical)==0x5e && context->publications==2 && canonical[256]==0x90 && canonical[287]==0xaf,
            "CPU access still publishes the pending writer page-wide and keeps the neighbour's bytes");
        if(FAILED(release_title_gpu_resource(neighbour,fence.Get(),value-1)))return 1;
        if(FAILED(release_title_gpu_resource(texture,fence.Get(),value-1)))return 1;
        release(canonical,attributes);
    }
    {
        // Reclaim idle staging while two independent texture uploads are still queued.
        auto* canonical=static_cast<BYTE*>(allocate(2*65536,attributes));
        if(!canonical)return 1;
        ComPtr<ID3D12Fence> gate,queued;
        ComPtr<ID3D12CommandAllocator> allocators[2];
        ComPtr<ID3D12GraphicsCommandList> commands[2];
        if(FAILED(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&gate))) ||
            FAILED(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&queued))))return 1;
        TitleTextureLayout layout;layout.bytes=128;layout.alignment=16;
        layout.context=std::make_shared<LinearTextureFixture>();layout.copy=linear_texture_copy;layout.demand_coherence=true;
        auto& image=layout.resource_desc;image.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        image.Width=8;image.Height=4;image.DepthOrArraySize=image.MipLevels=1;
        image.Format=DXGI_FORMAT_R8G8B8A8_UNORM;image.SampleDesc.Count=1;
        TitleGpuResource textures[2];std::shared_ptr<void> leases[2];
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
        device->GetCopyableFootprints(&image,0,1,0,&footprint,nullptr,nullptr,nullptr);
        if(FAILED(queue->Wait(gate.Get(),1)))return 1;
        for(UINT i=0;i<2;++i) {
            std::memset(canonical+i*65536,i ? 0xd4:0x3b,128);
            if(FAILED(device->CreateCommandAllocator(q.Type,IID_PPV_ARGS(&allocators[i]))) ||
                FAILED(device->CreateCommandList(0,q.Type,allocators[i].Get(),nullptr,IID_PPV_ARGS(&commands[i]))) ||
                acquire_title_gpu_texture(canonical+i*65536,layout,device.Get(),textures[i])!=S_OK ||
                begin_title_gpu_texture(textures[i],commands[i].Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,false,nullptr,true,queue.Get())!=S_OK)return 1;
            D3D12_TEXTURE_COPY_LOCATION from{},to{};from.pResource=textures[i].resource;from.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            to.pResource=readback.Get();to.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;to.PlacedFootprint=footprint;
            to.PlacedFootprint.Offset=i*4096;commands[i]->CopyTextureRegion(&to,0,0,0,&from,nullptr);
            TitleGpuResource* resources[]{&textures[i]};
            if(end_title_gpu_texture(textures[i],commands[i].Get())!=S_OK || FAILED(commands[i]->Close()) ||
                prepare_title_gpu_submission(resources,leases[i])!=S_OK)return 1;
            ID3D12CommandList* pending[]{commands[i].Get()};queue->ExecuteCommandLists(1,pending);
            if(FAILED(queue->Signal(queued.Get(),i+1)) || publish_title_gpu_submission(leases[i],queue.Get(),queued.Get(),i+1)!=S_OK)return 1;
        }
        forget_title_gpu_pools(device.Get());
        check(queued->GetCompletedValue()==0,"texture upload staging remains in flight after bounded pool eviction");
        if(FAILED(gate->Signal(1)))return 1;
        HANDLE done=CreateEventW(nullptr,FALSE,FALSE,nullptr);if(!done)return 1;
        const bool completed=SUCCEEDED(queued->SetEventOnCompletion(2,done)) && WaitForSingleObject(done,3000)==WAIT_OBJECT_0;
        CloseHandle(done);if(!completed)return 1;
        void* pixels=nullptr;if(FAILED(readback->Map(0,nullptr,&pixels)))return 1;
        bool exact=true;
        for(UINT i=0;i<2;++i)for(UINT y=0;y<4;++y)for(UINT x=0;x<32;++x)
            exact=exact && static_cast<BYTE*>(pixels)[i*4096+y*footprint.Footprint.RowPitch+x]==(i ? 0xd4:0x3b);
        readback->Unmap(0,nullptr);
        check(exact,"submission leases preserve both immutable texture uploads after staging pool eviction");
        leases[0].reset();leases[1].reset();
        for(auto& texture:textures)if(release_title_gpu_resource(texture,queued.Get(),2)!=S_OK)return 1;
        release(canonical,attributes);
    }
    {
        auto* canonical=static_cast<BYTE*>(allocate(65536,attributes));
        if(!canonical)return 1;
        std::memset(canonical,0xa7,64);
        std::atomic<UINT> callback_frees{0};
        TitleGpuResource buffer;
        if(acquire_title_gpu_buffer(canonical,64,device.Get(),buffer,D3D12_RESOURCE_FLAG_NONE,true)!=S_OK)return 1;
        buffer.allocation_owner=std::shared_ptr<void>(canonical,[release,attributes,&callback_frees](void* address) {
            release(address,attributes);++callback_frees;
        });
        std::weak_ptr<void> lifetime=buffer.allocation_owner;
        ComPtr<ID3D12Fence> gate,queued;
        ComPtr<ID3D12CommandAllocator> second_allocator;
        ComPtr<ID3D12GraphicsCommandList> second_list;
        if(FAILED(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&gate))) ||
            FAILED(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&queued))) ||
            FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(&second_allocator))) ||
            FAILED(device->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,second_allocator.Get(),nullptr,IID_PPV_ARGS(&second_list))) ||
            FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(),nullptr)))return 1;
        std::shared_ptr<void> leases[2];TitleGpuResource* resources[]{&buffer};
        ID3D12GraphicsCommandList* commands[]{list.Get(),second_list.Get()};
        if(FAILED(queue->Wait(gate.Get(),1)))return 1;
        for(UINT epoch=0;epoch<2;++epoch) {
            auto* command=commands[epoch];
            if(begin_title_gpu_buffer(buffer,command,D3D12_RESOURCE_STATE_COPY_SOURCE,true,queue.Get())!=S_OK ||
                end_title_gpu_buffer(buffer,command)!=S_OK)return 1;
            barrier(command,buffer.resource,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COPY_SOURCE);
            command->CopyBufferRegion(readback.Get(),epoch*64,buffer.resource,0,64);
            barrier(command,buffer.resource,D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_COMMON);
            if(FAILED(command->Close()) || prepare_title_gpu_submission(resources,leases[epoch])!=S_OK)return 1;
            ID3D12CommandList* pending[]{command};queue->ExecuteCommandLists(1,pending);
            if(FAILED(queue->Signal(queued.Get(),epoch+1)) || publish_title_gpu_submission(leases[epoch],queue.Get(),queued.Get(),epoch+1)!=S_OK)return 1;
            void* current=nullptr;
            check(map_title_gpu_resource(buffer,&current)==S_OK && current==canonical,
                "CPU maps can reuse canonical bytes after a readonly native snapshot was captured");
            if(!current)return 1;
            std::memset(current,epoch ? 0x52:0x31,64);
            if(unmap_title_gpu_resource(buffer)!=S_OK)return 1;
        }
        check(queued->GetCompletedValue()==0 && release_title_gpu_resource(buffer,queued.Get(),2)==E_PENDING &&
            release_title_gpu_resource(buffer,queued.Get(),2,true)==S_OK && !callback_frees && !lifetime.expired(),
            "readonly buffer snapshots retain both queued versions and allocation callbacks after logical ownership is released");
        if(FAILED(gate->Signal(1)))return 1;
        HANDLE done=CreateEventW(nullptr,FALSE,FALSE,nullptr);if(!done)return 1;
        const bool completed=SUCCEEDED(queued->SetEventOnCompletion(2,done)) && WaitForSingleObject(done,3000)==WAIT_OBJECT_0;
        CloseHandle(done);if(!completed)return 1;
        void* bytes=nullptr;if(FAILED(readback->Map(0,nullptr,&bytes)))return 1;
        check(std::all_of(static_cast<BYTE*>(bytes),static_cast<BYTE*>(bytes)+64,[](BYTE value){return value==0xa7;}) &&
            std::all_of(static_cast<BYTE*>(bytes)+64,static_cast<BYTE*>(bytes)+128,[](BYTE value){return value==0x31;}) &&
            std::all_of(canonical,canonical+64,[](BYTE value){return value==0x52;}),
            "queued native buffer copies consume immutable snapshots and preserve later CPU writes");
        readback->Unmap(0,nullptr);leases[0].reset();leases[1].reset();
        check(callback_frees==1 && lifetime.expired(),"the original allocation callback runs exactly once after all queued fences retire");
    }
    {
        // Titles recreate transient buffers every frame; a retired native buffer is recycled for the
        // next window of the same size and still receives that window's canonical bytes.
        auto* first_bytes=static_cast<BYTE*>(allocate(65536,attributes));
        auto* second_bytes=static_cast<BYTE*>(allocate(65536,attributes));
        if(!first_bytes || !second_bytes)return 1;
        std::memset(first_bytes,0x3b,64);std::memset(second_bytes,0xd4,64);
        UINT64 value=fence->GetCompletedValue()+1;
        const auto read=[&](TitleGpuResource& buffer) {
            if(FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(),nullptr)) ||
                begin_title_gpu_buffer(buffer,list.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,true,nullptr)!=S_OK)return false;
            list->CopyBufferRegion(readback.Get(),0,buffer.resource,0,64);
            if(FAILED(end_title_gpu_buffer(buffer,list.Get())) || FAILED(list->Close()))return false;
            queue->ExecuteCommandLists(1,lists);
            HANDLE ready=CreateEventW(nullptr,FALSE,FALSE,nullptr);if(!ready)return false;
            const UINT64 signal=value++;HRESULT result=queue->Signal(fence.Get(),signal);
            if(SUCCEEDED(result))result=fence->SetEventOnCompletion(signal,ready);
            const bool done=SUCCEEDED(result) && WaitForSingleObject(ready,3000)==WAIT_OBJECT_0;CloseHandle(ready);
            return done && complete_title_gpu_resource(buffer,fence.Get(),signal)==S_OK;
        };
        TitleGpuResource first,second;
        if(acquire_title_gpu_buffer(first_bytes,64,device.Get(),first,D3D12_RESOURCE_FLAG_NONE,true)!=S_OK || !read(first))return 1;
        ID3D12Resource* const retired=first.resource;
        if(release_title_gpu_resource(first,fence.Get(),value-1)!=S_OK ||
            acquire_title_gpu_buffer(second_bytes,64,device.Get(),second,D3D12_RESOURCE_FLAG_NONE,true)!=S_OK || !read(second))return 1;
        void* mapped=nullptr;if(FAILED(readback->Map(0,nullptr,&mapped)))return 1;
        check(second.resource==retired,"a retired native buffer is recycled for the next window of its size");
        check(std::all_of(static_cast<BYTE*>(mapped),static_cast<BYTE*>(mapped)+64,[](BYTE b){return b==0xd4;}),
            "a recycled native buffer is refreshed with the new window's canonical bytes");
        readback->Unmap(0,nullptr);
        // Queued input snapshots vary in width; any width in the same 64-KiB committed class reuses it.
        TitleGpuResource third;std::memset(first_bytes,0x6e,65536);
        if(release_title_gpu_resource(second,fence.Get(),value-1)!=S_OK ||
            acquire_title_gpu_buffer(first_bytes,40000,device.Get(),third,D3D12_RESOURCE_FLAG_NONE,true)!=S_OK || !read(third))return 1;
        if(FAILED(readback->Map(0,nullptr,&mapped)))return 1;
        check(third.resource==retired,"a retired native buffer is recycled for a different width in its 64-KiB class");
        check(std::all_of(static_cast<BYTE*>(mapped),static_cast<BYTE*>(mapped)+64,[](BYTE b){return b==0x6e;}),
            "a native buffer recycled across widths is refreshed with the new window's canonical bytes");
        readback->Unmap(0,nullptr);
        if(release_title_gpu_resource(third,fence.Get(),value-1)!=S_OK)return 1;
        release(first_bytes,attributes);release(second_bytes,attributes);
    }
    {
        auto writer=std::make_shared<LinearTextureFixture>();writer->width=8;writer->height=4;
        writer->offsets.resize(32);for(UINT i=0;i<32;++i)writer->offsets[i]=16+i*4;
        auto reader=std::make_shared<LinearTextureFixture>();reader->width=4;reader->height=8;
        reader->offsets.resize(32);for(UINT i=0;i<32;++i)reader->offsets[i]=(31-i)*4;
        TitleTextureLayout layout;layout.bytes=160;layout.alignment=16;layout.context=writer;
        layout.copy=linear_texture_copy;layout.offsets=linear_texture_offsets;layout.demand_coherence=true;
        auto& desc=layout.resource_desc;desc.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width=8;desc.Height=4;desc.DepthOrArraySize=desc.MipLevels=1;
        desc.Format=DXGI_FORMAT_R8G8B8A8_UNORM;desc.SampleDesc.Count=1;desc.Flags=D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        auto alternate=layout;alternate.context=reader;alternate.resource_desc.Width=4;alternate.resource_desc.Height=8;
        alternate.resource_desc.Format=DXGI_FORMAT_R32_UINT;
        auto* canonical=pool_memory+3*65536+4096;
        std::memset(canonical-16,0x5a,layout.bytes+32);
        TitleGpuResource source,target;
        if(acquire_title_gpu_texture(canonical,layout,device.Get(),source)!=S_OK ||
            acquire_title_gpu_texture(canonical,alternate,device.Get(),target)!=S_OK)return 1;
        HANDLE begin_returned=nullptr;
        const auto transfer=[&](TitleGpuResource& resource,bool write,std::span<const UINT> pixels) {
            const auto native=resource.resource->GetDesc();
            D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};UINT rows=0;UINT64 row_bytes=0,total=0;
            device->GetCopyableFootprints(&native,0,1,0,&footprint,&rows,&row_bytes,&total);
            if(write) {
                void* mapped=nullptr;if(FAILED(upload->Map(0,nullptr,&mapped)))return false;
                for(UINT y=0;y<rows;++y)std::memcpy(static_cast<BYTE*>(mapped)+y*footprint.Footprint.RowPitch,
                    pixels.data()+y*native.Width,SIZE_T(row_bytes));
                upload->Unmap(0,nullptr);
            }
            if(FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(),nullptr)) ||
                begin_title_gpu_texture(resource,list.Get(),write ? D3D12_RESOURCE_STATE_COPY_DEST:D3D12_RESOURCE_STATE_COPY_SOURCE,
                    false,nullptr,!write,queue.Get())!=S_OK)return false;
            if(begin_returned)SetEvent(begin_returned);
            D3D12_TEXTURE_COPY_LOCATION buffer{},image{};buffer.pResource=write ? upload.Get():readback.Get();
            buffer.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;buffer.PlacedFootprint=footprint;
            image.pResource=resource.resource;image.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            list->CopyTextureRegion(write ? &image:&buffer,0,0,0,write ? &buffer:&image,nullptr);
            if(end_title_gpu_texture(resource,list.Get())!=S_OK || FAILED(list->Close()))return false;
            queue->ExecuteCommandLists(1,lists);const UINT64 value=fence->GetCompletedValue()+1;
            if(FAILED(queue->Signal(fence.Get(),value)) || FAILED(fence->SetEventOnCompletion(value,nullptr)) ||
                complete_title_gpu_resource(resource,fence.Get(),value)!=S_OK)return false;
            if(!write && !pixels.empty()) {
                void* mapped=nullptr;if(FAILED(readback->Map(0,nullptr,&mapped)))return false;
                bool exact=true;
                for(UINT y=0;y<rows;++y)exact=exact && !std::memcmp(static_cast<BYTE*>(mapped)+y*footprint.Footprint.RowPitch,
                    pixels.data()+y*native.Width,SIZE_T(row_bytes));
                readback->Unmap(0,nullptr);return exact;
            }
            return true;
        };
        // Initialize both layout helpers before the first pending GPU writer.
        if(!transfer(target,false,{})){check(false,"GPU alias reader initializes");return 1;}
        std::array<UINT,32> pixels{},reversed{};
        std::array<BYTE,160> expected_memory;expected_memory.fill(0x5a);
        const auto expected_reader=[&] {
            for(UINT i=0;i<32;++i)std::memcpy(&reversed[i],expected_memory.data()+reader->offsets[i],4);
        };
        for(UINT iteration=0;iteration<2;++iteration) {
            for(UINT i=0;i<32;++i)pixels[i]=i==0 ? 0x80000000u : i==1 ? 0x7fc01234u : 0x12340000u+iteration*256+i;
            for(UINT i=0;i<32;++i)std::memcpy(expected_memory.data()+writer->offsets[i],&pixels[i],4);
            expected_reader();
            if(!transfer(source,true,pixels)){check(false,"GPU alias source writes");return 1;}
            if(!transfer(target,false,reversed)){check(false,"GPU alias reader receives exact payload");return 1;}
            if(!transfer(target,false,reversed)){check(false,"GPU alias reader reuses its imported image");return 1;}
            MEMORY_BASIC_INFORMATION state{};
            check(VirtualQuery(canonical,&state,sizeof state) && state.Protect==PAGE_NOACCESS,
                "GPU alias transport preserves pending CPU publication while carrying exact XG bytes across formats and dimensions");
        }
        ComPtr<ID3D12CommandAllocator> producer_allocator;ComPtr<ID3D12GraphicsCommandList> producer_list;
        ComPtr<ID3D12Fence> gate,producer_fence;
        if(FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(&producer_allocator))) ||
            FAILED(device->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,producer_allocator.Get(),nullptr,IID_PPV_ARGS(&producer_list))) ||
            FAILED(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&gate))) ||
            FAILED(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&producer_fence))) ||
            begin_title_gpu_texture(source,producer_list.Get(),D3D12_RESOURCE_STATE_COPY_DEST,false,nullptr,false,queue.Get())!=S_OK)return 1;
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT producer_footprint{};
        device->GetCopyableFootprints(&desc,0,1,0,&producer_footprint,nullptr,nullptr,nullptr);
        D3D12_TEXTURE_COPY_LOCATION from{},to{};from.pResource=upload.Get();from.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;from.PlacedFootprint=producer_footprint;
        to.pResource=source.resource;to.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        producer_list->CopyTextureRegion(&to,0,0,0,&from,nullptr);
        if(end_title_gpu_texture(source,producer_list.Get())!=S_OK || FAILED(producer_list->Close()))return 1;
        std::shared_ptr<void> producer_lease;TitleGpuResource* produced[]{&source};
        if(prepare_title_gpu_submission(produced,producer_lease)!=S_OK || FAILED(queue->Wait(gate.Get(),1)))return 1;
        ID3D12CommandList* producer_lists[]{producer_list.Get()};queue->ExecuteCommandLists(1,producer_lists);
        if(FAILED(queue->Signal(producer_fence.Get(),1)) ||
            publish_title_gpu_submission(producer_lease,queue.Get(),producer_fence.Get(),1)!=S_OK ||
            release_title_gpu_resource(source,producer_fence.Get(),1,true)!=S_OK)return 1;
        begin_returned=CreateEventW(nullptr,FALSE,FALSE,nullptr);if(!begin_returned)return 1;
        bool registered_without_cpu_wait=false;
        std::thread release_gate([&] {
            registered_without_cpu_wait=WaitForSingleObject(begin_returned,1500)==WAIT_OBJECT_0;
            gate->Signal(1);
        });
        const bool queued_pixels=transfer(target,false,reversed);
        release_gate.join();CloseHandle(begin_returned);begin_returned=nullptr;
        check(registered_without_cpu_wait && queued_pixels,"GPU alias transport queues its dependency without a CPU wait and retains a released producer");
        producer_lease.reset();
        // A reader becoming the next writer must retain imported canonical padding.
        if(!transfer(target,true,pixels))return 1;
        for(UINT i=0;i<32;++i)std::memcpy(expected_memory.data()+reader->offsets[i],&pixels[i],4);
        check(!std::memcmp(canonical,expected_memory.data(),expected_memory.size()) &&
            std::all_of(canonical-16,canonical,[](BYTE b){return b==0x5a;}) &&
            std::all_of(canonical+160,canonical+176,[](BYTE b){return b==0x5a;}),
            "CPU publication after an imported alias becomes a writer preserves payload bits, padding and guards");
        canonical[16]=0x69;expected_memory[16]=0x69;expected_reader();
        check(transfer(target,false,reversed),"CPU writes invalidate a GPU-imported alias before its next read");
        check(release_title_gpu_resource(target,fence.Get(),fence->GetCompletedValue())==S_OK,
            "GPU alias transport retires both images through their real fences");
    }
    {
        auto context=std::make_shared<LinearTextureFixture>();context->width=32;context->height=96;
        context->offsets.resize(32*96);for(UINT i=0;i<context->offsets.size();++i)context->offsets[i]=i*4;
        TitleTextureLayout layout;layout.bytes=32*96*4;layout.alignment=16;layout.context=context;
        layout.copy=linear_texture_copy;layout.offsets=linear_texture_offsets;layout.demand_coherence=true;
        auto& desc=layout.resource_desc;desc.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width=context->width;desc.Height=context->height;desc.DepthOrArraySize=desc.MipLevels=1;
        desc.Format=DXGI_FORMAT_R8G8B8A8_UNORM;desc.SampleDesc.Count=1;desc.Flags=D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        auto* canonical=pool_memory+3*65536-8192;
        auto* alias=pool_alias+65536-8192;
        std::memset(canonical-16,0x5a,layout.bytes+32);
        TitleGpuResource texture;
        if(acquire_title_gpu_texture(canonical,layout,device.Get(),texture)!=S_OK)return 1;
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};UINT rows=0;UINT64 row_bytes=0,total=0;
        device->GetCopyableFootprints(&desc,0,1,0,&footprint,&rows,&row_bytes,&total);
        std::vector<BYTE> expected(layout.bytes);
        for(size_t i=0;i<expected.size();++i)expected[i]=BYTE(i*37+i/128);
        void* mapped=nullptr;if(FAILED(upload->Map(0,nullptr,&mapped)))return 1;
        for(UINT y=0;y<rows;++y)std::memcpy(static_cast<BYTE*>(mapped)+y*footprint.Footprint.RowPitch,expected.data()+y*row_bytes,SIZE_T(row_bytes));
        upload->Unmap(0,nullptr);
        HANDLE queued_wakeup=CreateEventW(nullptr,TRUE,FALSE,nullptr);if(!queued_wakeup)return 1;
        auto queued_owner=std::make_shared<int>(1);std::weak_ptr<int> queued_lifetime=queued_owner;
        std::shared_ptr<void> queued_lease;
        const TitleGpuQueuedAccess queued_access[]{ {&texture,true} };
        if(reserve_title_gpu_access(queued_access,queued_owner,[](void* p){SetEvent(static_cast<HANDLE>(p));},queued_wakeup,queued_lease)!=S_OK)return 1;
        queued_owner.reset();
        auto queued_reader=std::async(std::launch::async,[&] {
            SetLastError(0x1729);const BYTE value=*static_cast<volatile BYTE*>(alias+4096);
            return std::pair{value,GetLastError()};
        });
        check(WaitForSingleObject(queued_wakeup,1000)==WAIT_OBJECT_0 && !queued_lifetime.expired() &&
            queued_reader.wait_for(std::chrono::milliseconds(0))==std::future_status::timeout,
            "queued first ownership retains its owner and blocks physical-alias CPU reads before the worker starts");
        if(FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(),nullptr)) ||
            begin_title_gpu_texture(texture,list.Get(),D3D12_RESOURCE_STATE_COPY_DEST)!=S_OK)return 1;
        bool initially_sealed=true;MEMORY_BASIC_INFORMATION initial_state{};
        for(auto* address:{canonical,canonical+4096,canonical+8192,alias,alias+4096})
            initially_sealed=initially_sealed && VirtualQuery(address,&initial_state,sizeof initial_state) && initial_state.Protect==PAGE_NOACCESS;
        check(initially_sealed,"initial registration seals every mixed-view page and physical alias before GPU recording");
        D3D12_TEXTURE_COPY_LOCATION from{},to{};from.pResource=upload.Get();from.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;from.PlacedFootprint=footprint;
        to.pResource=texture.resource;to.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        list->CopyTextureRegion(&to,0,0,0,&from,nullptr);
        if(end_title_gpu_texture(texture,list.Get())!=S_OK || FAILED(list->Close()))return 1;
        queue->ExecuteCommandLists(1,lists);
        const UINT64 value=fence->GetCompletedValue()+1;
        HANDLE ready=CreateEventW(nullptr,FALSE,FALSE,nullptr);if(!ready)return 1;
        hr=queue->Signal(fence.Get(),value);if(SUCCEEDED(hr))hr=fence->SetEventOnCompletion(value,ready);
        const bool done=SUCCEEDED(hr) && WaitForSingleObject(ready,3000)==WAIT_OBJECT_0;CloseHandle(ready);
        if(!done || complete_title_gpu_resource(texture,fence.Get(),value)!=S_OK)return 1;
        check(queued_reader.wait_for(std::chrono::milliseconds(0))==std::future_status::timeout,
            "queued ownership stays sealed until its worker handoff even when the GPU fence has passed");
        bool sealed=true;MEMORY_BASIC_INFORMATION state{},left{},right{};
        for(auto* address:{canonical,canonical+4096,canonical+8192,alias,alias+4096})
            sealed=sealed && VirtualQuery(address,&state,sizeof state) && state.Protect==PAGE_NOACCESS;
        check(sealed && VirtualQuery(canonical,&left,sizeof left) && VirtualQuery(canonical+8192,&right,sizeof right) && left.AllocationBase!=right.AllocationBase,
            "batched protection seals contiguous aliases without crossing native view boundaries");
        queued_lease.reset();
        const auto queued_observed=queued_reader.get();CloseHandle(queued_wakeup);
        check(queued_lifetime.expired() && queued_observed.first==expected[4096] && queued_observed.second==0x1729,
            "promotion to the real GPU interval publishes new pixels through the blocked alias without losing LastError");
        SetLastError(0x2468);
        const BYTE observed=*static_cast<volatile BYTE*>(alias+4096);
        check(observed==expected[4096] && GetLastError()==0x2468 && !std::memcmp(canonical,expected.data(),expected.size()) &&
            !std::memcmp(alias,expected.data(),8192) && !context->uploads && !context->publications && canonical[-1]==0x5a && canonical[layout.bytes]==0x5a,
            "fault-driven publication preserves every page, physical alias, guard and last error across ESRAM/private views");
        auto overlapping_context=std::make_shared<LinearTextureFixture>();overlapping_context->width=overlapping_context->height=32;
        overlapping_context->offsets.resize(32*32);
        for(UINT i=0;i<overlapping_context->offsets.size();++i)overlapping_context->offsets[i]=i*4;
        auto overlapping_layout=layout;overlapping_layout.context=overlapping_context;overlapping_layout.bytes=4096;
        overlapping_layout.resource_desc.Height=32;
        TitleGpuResource overlapping;
        if(acquire_title_gpu_texture(canonical+8192,overlapping_layout,device.Get(),overlapping)!=S_OK ||
            FAILED(upload->Map(0,nullptr,&mapped)))return 1;
        for(UINT y=0;y<32;++y)std::memset(static_cast<BYTE*>(mapped)+y*footprint.Footprint.RowPitch,0x72,128);
        upload->Unmap(0,nullptr);
        if(FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(),nullptr)) ||
            begin_title_gpu_texture(overlapping,list.Get(),D3D12_RESOURCE_STATE_COPY_DEST)!=S_OK)return 1;
        from={};from.pResource=upload.Get();from.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;from.PlacedFootprint=footprint;
        from.PlacedFootprint.Footprint.Height=32;
        to={};to.pResource=overlapping.resource;to.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        list->CopyTextureRegion(&to,0,0,0,&from,nullptr);
        if(end_title_gpu_texture(overlapping,list.Get())!=S_OK || FAILED(list->Close()))return 1;
        queue->ExecuteCommandLists(1,lists);ready=CreateEventW(nullptr,FALSE,FALSE,nullptr);if(!ready)return 1;
        hr=queue->Signal(fence.Get(),value+1);if(SUCCEEDED(hr))hr=fence->SetEventOnCompletion(value+1,ready);
        const bool overlapping_done=SUCCEEDED(hr) && WaitForSingleObject(ready,3000)==WAIT_OBJECT_0;CloseHandle(ready);
        if(!overlapping_done || complete_title_gpu_resource(overlapping,fence.Get(),value+1)!=S_OK)return 1;
        SetLastError(0x1357);*static_cast<volatile BYTE*>(alias)=0x91;expected[0]=0x91;
        bool writable=GetLastError()==0x1357;
        for(auto* address:{canonical,canonical+4096,alias,alias+4096})
            writable=writable && VirtualQuery(address,&state,sizeof state) && state.Protect==PAGE_READWRITE;
        check(prepare_title_cpu_access(canonical,8192,true)==S_OK &&
            prepare_title_cpu_access(canonical,8192,true)==S_OK,
            "repeated explicit writes accept already retired unsealed pages through the existing registry");
        check(VirtualQuery(canonical+8192,&state,sizeof state) && state.Protect==PAGE_NOACCESS,
            "bulk CPU unsealing preserves the guard of an unpublished overlapping GPU image on another page");
        std::fill(expected.begin()+8192,expected.end(),0x72);
        check(writable && !std::memcmp(canonical,expected.data(),expected.size()) && canonical[-1]==0x5a && canonical[layout.bytes]==0x5a,
            "one CPU write unseals the entire invalidated texture across mixed views and aliases without losing GPU pixels or guards");
        if(release_title_gpu_resource(overlapping,fence.Get(),value+1)!=S_OK)return 1;
        if(FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(),nullptr)) ||
            begin_title_gpu_texture(texture,list.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,false,nullptr,true,queue.Get())!=S_OK)return 1;
        bool rearmed=true;
        for(auto* address:{canonical,canonical+4096,canonical+8192,alias,alias+4096})
            rearmed=rearmed && VirtualQuery(address,&state,sizeof state) && state.Protect==PAGE_READONLY;
        check(rearmed,"GPU reuse reseals every previously writable texture page and physical alias before recording");
        from={};from.pResource=texture.resource;from.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        to={};to.pResource=readback.Get();to.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;to.PlacedFootprint=footprint;
        list->CopyTextureRegion(&to,0,0,0,&from,nullptr);
        if(end_title_gpu_texture(texture,list.Get())!=S_OK || FAILED(list->Close()))return 1;
        queue->ExecuteCommandLists(1,lists);ready=CreateEventW(nullptr,FALSE,FALSE,nullptr);if(!ready)return 1;
        const UINT64 refreshed=value+2;
        hr=queue->Signal(fence.Get(),refreshed);if(SUCCEEDED(hr))hr=fence->SetEventOnCompletion(refreshed,ready);
        const bool refreshed_done=SUCCEEDED(hr) && WaitForSingleObject(ready,3000)==WAIT_OBJECT_0;CloseHandle(ready);
        if(!refreshed_done || complete_title_gpu_resource(texture,fence.Get(),refreshed)!=S_OK || FAILED(readback->Map(0,nullptr,&mapped)))return 1;
        bool exact=true;
        for(UINT y=0;y<rows;++y)exact=exact && !std::memcmp(static_cast<BYTE*>(mapped)+footprint.Offset+SIZE_T(y)*footprint.Footprint.RowPitch,
            expected.data()+y*row_bytes,SIZE_T(row_bytes));
        readback->Unmap(0,nullptr);
        check(exact,"GPU reuse after bulk CPU unsealing reloads the changed byte and preserves every untouched GPU-written pixel");
        check(release_title_gpu_resource(texture,fence.Get(),refreshed)==S_OK,"mixed-view tracked texture retires after its actual fence");
        bool restored=true;
        for(auto* address:{canonical,canonical+4096,canonical+8192,alias,alias+4096})
            restored=restored && VirtualQuery(address,&state,sizeof state) && state.Protect==PAGE_READWRITE;
        check(restored,"retirement restores all mixed-view pages and aliases");
    }
    if(original_xg && !bgra_only)for(const auto format:{DXGI_FORMAT_R32G8X24_TYPELESS,DXGI_FORMAT_R11G11B10_FLOAT,DXGI_FORMAT_R16G16B16A16_FLOAT}) {
        TitleTextureLayout layout;
        const UINT bind=format==DXGI_FORMAT_R32G8X24_TYPELESS ? D3D11_BIND_DEPTH_STENCIL|D3D11_BIND_SHADER_RESOURCE:D3D11_BIND_RENDER_TARGET;
        hr=create_xg_texture_layout(3,5,1,1,format,1,layout,bind,4);
        if(FAILED(hr))return 1;
        const SIZE_T bytes=layout.bytes+layout.alignment+32;
        auto* region=static_cast<BYTE*>(virtual_allocate(nullptr,bytes,0x30002000,PAGE_READWRITE));
        if(!region || virtual_allocate(region,bytes,0x30001000,PAGE_READWRITE)!=region)return 1;
        auto* canonical=reinterpret_cast<BYTE*>((reinterpret_cast<std::uintptr_t>(region)+16+layout.alignment-1)&~(layout.alignment-1));
        check(sample_fixture(std::move(layout),fence->GetCompletedValue()+1,canonical),
            "tracked raw GPU publication preserves original MSAA samples, metadata, guards and CPU reuse");
        check(virtual_free(region,0,MEM_RELEASE),"tracked MSAA fixture retires its owned graphics reservation");
    }
    check(virtual_free(pool_memory, 0, MEM_RELEASE) && virtual_free(pool_alias, 0, MEM_RELEASE), "GPU ESRAM fixtures release every owned reservation after retirement");
    if(original_xg && !bgra_only) {
        TitleTextureLayout layouts[3];
        for(UINT i=0;i<3;++i)
            if(FAILED(create_xg_texture_layout(32,16,1,1,DXGI_FORMAT_R8G8B8A8_UNORM,1,layouts[i],
                D3D11_BIND_SHADER_RESOURCE|(i==2 ? 0:D3D11_BIND_RENDER_TARGET))))return 1;
        auto* allocation=static_cast<BYTE*>(allocate(3*65536,attributes));if(!allocation)return 1;
        auto* canonical=allocation+65536;std::memset(allocation,0x5a,3*65536);
        std::vector<BYTE> pixels(32*16*4,0x69);
        if(FAILED(layouts[0].copy(layouts[0].context.get(),true,pixels.data(),canonical,0,128,2048,nullptr)))return 1;
        TitleGpuResource first,shared,other_flags,other_range;
        if(acquire_title_gpu_texture(canonical,layouts[0],device.Get(),first)!=S_OK ||
            acquire_title_gpu_texture(canonical,layouts[1],device.Get(),shared)!=S_OK ||
            acquire_title_gpu_texture(canonical,layouts[2],device.Get(),other_flags)!=S_OK ||
            acquire_title_gpu_texture(allocation+2*65536,layouts[1],device.Get(),other_range)!=S_OK)return 1;
        check(first.resource==shared.resource && first.representation==shared.representation && layouts[0].context!=layouts[1].context,
            "independently created original XG layouts reuse live native storage for the same description and pinned range");
        check(first.resource!=other_flags.resource && first.resource!=other_range.resource,
            "native storage keys distinguish resource capabilities and physical ranges");
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};device->GetCopyableFootprints(&layouts[0].resource_desc,0,1,0,&footprint,nullptr,nullptr,nullptr);
        const auto capture=[&](TitleGpuResource& texture,UINT64 value,BYTE expected,bool release_first=false) {
            if(FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(),nullptr)) ||
                begin_title_gpu_texture(texture,list.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,false,nullptr,true)!=S_OK)return false;
            check(transition_title_gpu_texture_subresource(texture,nullptr,0,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)==E_INVALIDARG &&
                transition_title_gpu_texture_subresource(texture,list.Get(),1,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)==E_INVALIDARG &&
                transition_title_gpu_texture_subresource(texture,list.Get(),0,D3D12_RESOURCE_STATE_UNORDERED_ACCESS)==E_INVALIDARG,
                "subresource transitions reject a foreign interval, missing mip and writes through a read-only owner");
            if(release_first && (release_title_gpu_resource(first,fence.Get(),fence->GetCompletedValue(),true)!=S_OK || first.resource))return false;
            D3D12_TEXTURE_COPY_LOCATION from{},to{};from.pResource=texture.resource;from.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            to.pResource=readback.Get();to.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;to.PlacedFootprint=footprint;
            list->CopyTextureRegion(&to,0,0,0,&from,nullptr);
            if(transition_title_gpu_texture_subresource(texture,list.Get(),0,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)!=S_OK ||
                end_title_gpu_texture(texture,list.Get())!=S_OK || FAILED(list->Close()))return false;
            check(transition_title_gpu_texture_subresource(texture,list.Get(),0,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)==E_INVALIDARG,
                "closed texture intervals reject further state changes before submission");
            queue->ExecuteCommandLists(1,lists);HANDLE done=CreateEventW(nullptr,FALSE,FALSE,nullptr);if(!done)return false;
            const bool completed=SUCCEEDED(queue->Signal(fence.Get(),value)) && SUCCEEDED(fence->SetEventOnCompletion(value,done)) &&
                WaitForSingleObject(done,3000)==WAIT_OBJECT_0;CloseHandle(done);
            if(!completed || complete_title_gpu_resource(texture,fence.Get(),value)!=S_OK)return false;
            void* mapped=nullptr;if(FAILED(readback->Map(0,nullptr,&mapped)))return false;
            bool exact=true;
            for(UINT y=0;y<16;++y) {
                const auto* row=static_cast<BYTE*>(mapped)+footprint.Offset+SIZE_T(y)*footprint.Footprint.RowPitch;
                exact=exact && std::all_of(row,row+128,[expected](BYTE value){return value==expected;});
            }
            readback->Unmap(0,nullptr);return exact;
        };
        check(capture(first,6000,0x69) && capture(shared,6001,0x69),"cached native aliases preserve exact GPU pixels on reuse");
        std::fill(pixels.begin(),pixels.end(),0x31);
        if(FAILED(layouts[1].copy(layouts[1].context.get(),true,pixels.data(),canonical,0,128,2048,nullptr)))return 1;
        check(capture(shared,6002,0x31) && canonical[-1]==0x5a && canonical[layouts[0].bytes]==0x5a,
            "CPU writes invalidate cached native aliases without changing canonical guards");
        check(capture(shared,6003,0x31,true),"releasing a cached logical owner preserves another alias's active command list and exact pixels");
        if(first.resource || release_title_gpu_resource(other_flags,fence.Get(),6003)!=S_OK ||
            release_title_gpu_resource(other_range,fence.Get(),6003)!=S_OK)return 1;
        release(allocation,attributes);MEMORY_BASIC_INFORMATION state{};
        check(VirtualQuery(allocation,&state,sizeof state) && state.State==MEM_COMMIT,
            "a remaining cached alias retains the allocation after its first logical owner is released");
        check(release_title_gpu_resource(shared,fence.Get(),6003)==S_OK && VirtualQuery(allocation,&state,sizeof state) && state.State==MEM_FREE,
            "last cached native alias retires its storage and original allocation exactly once");
    }
    if(original_xg && !bgra_only) for(const UINT width:{3u,513u})for(const UINT height:{5u,513u})for(const auto format:{DXGI_FORMAT_R32G8X24_TYPELESS,DXGI_FORMAT_R11G11B10_FLOAT,DXGI_FORMAT_R16G16B16A16_FLOAT}) {
        if(width==513 && (height!=513 || format!=DXGI_FORMAT_R32G8X24_TYPELESS))continue;
        constexpr UINT samples=4;
        const bool depth_stencil=format==DXGI_FORMAT_R32G8X24_TYPELESS;
        const UINT element=format==DXGI_FORMAT_R11G11B10_FLOAT ? 4:8;
        const UINT bind=(depth_stencil ? D3D11_BIND_DEPTH_STENCIL:D3D11_BIND_RENDER_TARGET)|D3D11_BIND_SHADER_RESOURCE;
        TitleTextureLayout xg;
        hr=create_xg_texture_layout(width,height,1,1,format,1,xg,
            bind,samples);
        if(FAILED(hr))return 1;
        std::vector<BYTE> canonical(xg.bytes+32,0x5a),linear(width*height*samples*element);
        for(UINT iteration=0;iteration<2;++iteration)
            if(FAILED(xg.copy(xg.context.get(),true,linear.data(),canonical.data()+16,0,width*samples*element,UINT(linear.size()),nullptr)))return 1;
        TitleTextureSampleOffsets offsets;
        check(xg.sample_offsets && xg.sample_offsets(xg.context.get(),&offsets)==S_OK,
            "original XG exposes immutable addresses for each raw sample representation");
        if(!offsets.count)return 1;
        D3D12_RESOURCE_DESC image{};image.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;image.Width=width;image.Height=height;
        image.DepthOrArraySize=samples;image.MipLevels=1;image.Format=depth_stencil ? DXGI_FORMAT_R32G32_UINT : element==4 ? DXGI_FORMAT_R11G11B10_FLOAT : DXGI_FORMAT_R16G16B16A16_UINT;image.SampleDesc.Count=1;
        D3D12_HEAP_PROPERTIES image_heap{};image_heap.Type=D3D12_HEAP_TYPE_DEFAULT;
        ComPtr<ID3D12Resource> array;
        if(FAILED(device->CreateCommittedResource(&image_heap,D3D12_HEAP_FLAG_NONE,&image,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&array))))return 1;
        std::array<D3D12_PLACED_SUBRESOURCE_FOOTPRINT,samples> footprints;
        UINT64 bytes=0;device->GetCopyableFootprints(&image,0,samples,0,footprints.data(),nullptr,nullptr,&bytes);
        ComPtr<ID3D12Resource> sample_upload=upload,sample_readback=readback;
        if(bytes>sample_upload->GetDesc().Width) {
            auto staging=sample_upload->GetDesc();staging.Width=bytes;
            D3D12_HEAP_PROPERTIES staging_heap{};staging_heap.Type=D3D12_HEAP_TYPE_UPLOAD;
            if(FAILED(device->CreateCommittedResource(&staging_heap,D3D12_HEAP_FLAG_NONE,&staging,D3D12_RESOURCE_STATE_GENERIC_READ,nullptr,IID_PPV_ARGS(&sample_upload))))return 1;
            staging_heap.Type=D3D12_HEAP_TYPE_READBACK;
            if(FAILED(device->CreateCommittedResource(&staging_heap,D3D12_HEAP_FLAG_NONE,&staging,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&sample_readback))))return 1;
        }
        TextureLayoutTransfer transfer;
        auto map_owner=xg.context;std::weak_ptr<void> retained_owner=map_owner;
        hr=transfer.initialize_samples(device.Get(),offsets,width,height,footprints,xg.bytes,map_owner);
        if(FAILED(hr))std::cerr<<"sample layout initialize 0x"<<std::hex<<hr<<std::dec<<'\n';
        check(hr==S_OK,"GPU sample layout creates a byte-exact raw transport from original XG tables");if(hr!=S_OK)return 1;
        const UINT plane=depth_stencil ? 1:0;
        auto invalid=offsets;std::vector<UINT32> duplicate(offsets.planes[plane],offsets.planes[plane]+offsets.count);duplicate[1]=duplicate[0];
        invalid.planes[plane]=duplicate.data();TextureLayoutTransfer rejected;
        check(rejected.initialize_samples(device.Get(),invalid,width,height,footprints,xg.bytes,map_owner)==HRESULT_FROM_WIN32(ERROR_INVALID_DATA),
            "sample layout rejects duplicate byte destinations before a racy scatter");
        if(depth_stencil) {
            invalid=offsets;duplicate[0]=offsets.planes[0][0];invalid.planes[1]=duplicate.data();
            check(rejected.initialize_samples(device.Get(),invalid,width,height,footprints,xg.bytes,map_owner)==HRESULT_FROM_WIN32(ERROR_INVALID_DATA),
                "sample layout rejects overlapping depth and stencil destinations");
            auto bad=canonical;bad[16+offsets.htile_offset]^=1;
            check(transfer.validate_samples(bad.data()+16,false)==DXGI_ERROR_UNSUPPORTED && transfer.validate_samples(bad.data()+16,true)==S_OK,
                "GPU sample ingress preserves expanded-HTILE validation and the verified texture-unit bypass");
            bad=canonical;const UINT32 nan=0x7fc00001u;std::memcpy(bad.data()+16+offsets.planes[0][0],&nan,4);
            check(transfer.validate_samples(bad.data()+16,true)==DXGI_ERROR_UNSUPPORTED,
                "GPU sample ingress refuses unrepresentable depth payloads before submitting work");
        }
        xg.context.reset();map_owner.reset();
        check(!retained_owner.expired(),"GPU sample validation retains its immutable original-XG table after producer release");
        for(UINT iteration=0;iteration<3;++iteration) {
            for(UINT i=0;i<width*height*samples;++i) {
                const UINT32 value=(depth_stencil ? 0x3e000000u:0x7fc00001u)+i*17+iteration;
                std::memcpy(linear.data()+i*element,&value,4);
                if(element==8) {
                    const UINT32 second=depth_stencil ? BYTE(i*13+iteration):0xfe01fc00u^(i*257+iteration);
                    std::memcpy(linear.data()+i*element+4,&second,4);
                }
            }
            canonical[16+xg.bytes-1]=BYTE(0x61+iteration);
            TitleTextureLayout oracle;
            hr=create_xg_texture_layout(width,height,1,1,format,1,oracle,
                bind,samples);
            if(FAILED(hr) || FAILED(oracle.copy(oracle.context.get(),true,linear.data(),canonical.data()+16,0,width*samples*element,UINT(linear.size()),nullptr)))return 1;
            const auto ingress=linear;
            if(FAILED(transfer.validate_samples(canonical.data()+16,false)) || FAILED(transfer.prepare(canonical.data()+16)) ||
                FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(),nullptr)))return 1;
            transfer.detile_samples(list.Get(),array.Get());
            barrier(list.Get(),array.Get(),D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_COPY_SOURCE);
            for(UINT sample=0;sample<samples;++sample) {
                D3D12_TEXTURE_COPY_LOCATION from{},to{};from.pResource=array.Get();from.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;from.SubresourceIndex=sample;
                to.pResource=sample_readback.Get();to.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;to.PlacedFootprint=footprints[sample];
                list->CopyTextureRegion(&to,0,0,0,&from,nullptr);
            }
            barrier(list.Get(),array.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_COPY_DEST);
            for(UINT i=0;i<width*height*samples;++i){linear[i*element]^=1;if(element==8)linear[i*element+4]^=0x5a;}
            auto expected=canonical;TitleTextureLayout expected_layout;
            hr=create_xg_texture_layout(width,height,1,1,format,1,expected_layout,
                bind,samples);
            if(FAILED(hr) || FAILED(expected_layout.copy(expected_layout.context.get(),true,linear.data(),expected.data()+16,0,width*samples*element,UINT(linear.size()),nullptr)))return 1;
            void* mapped=nullptr;if(FAILED(sample_upload->Map(0,nullptr,&mapped)))return 1;std::memset(mapped,0xa7,SIZE_T(bytes));
            for(UINT sample=0;sample<samples;++sample)for(UINT y=0;y<height;++y)for(UINT x=0;x<width;++x) {
                auto* destination=static_cast<BYTE*>(mapped)+footprints[sample].Offset+SIZE_T(y)*footprints[sample].Footprint.RowPitch+x*element;
                std::memcpy(destination,linear.data()+((y*width+x)*samples+sample)*element,element);
                if(depth_stencil){destination[5]=0xab;destination[6]=0xcd;destination[7]=0xef;}
            }
            sample_upload->Unmap(0,nullptr);
            for(UINT sample=0;sample<samples;++sample) {
                D3D12_TEXTURE_COPY_LOCATION from{},to{};from.pResource=sample_upload.Get();from.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;from.PlacedFootprint=footprints[sample];
                to.pResource=array.Get();to.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;to.SubresourceIndex=sample;
                list->CopyTextureRegion(&to,0,0,0,&from,nullptr);
            }
            barrier(list.Get(),array.Get(),D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_COPY_SOURCE);
            transfer.retile_samples(list.Get(),array.Get());
            barrier(list.Get(),array.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_COPY_DEST);
            if(FAILED(list->Close()))return 1;queue->ExecuteCommandLists(1,lists);
            const UINT64 value=fence->GetCompletedValue()+1;HANDLE ready=CreateEventW(nullptr,FALSE,FALSE,nullptr);if(!ready)return 1;
            hr=queue->Signal(fence.Get(),value);if(SUCCEEDED(hr))hr=fence->SetEventOnCompletion(value,ready);
            const bool completed=SUCCEEDED(hr) && WaitForSingleObject(ready,3000)==WAIT_OBJECT_0;CloseHandle(ready);if(!completed)return 1;
            if(FAILED(sample_readback->Map(0,nullptr,&mapped)))return 1;
            bool exact=true;
            for(UINT sample=0;sample<samples;++sample)for(UINT y=0;y<height;++y)for(UINT x=0;x<width;++x)
                exact=exact && !std::memcmp(static_cast<BYTE*>(mapped)+footprints[sample].Offset+SIZE_T(y)*footprints[sample].Footprint.RowPitch+x*element,
                    ingress.data()+((y*width+x)*samples+sample)*element,element);
            check(exact,"GPU sample detile preserves every raw bit in independent color or depth/stencil slices");sample_readback->Unmap(0,nullptr);
            if(FAILED(transfer.readback()->Map(0,nullptr,&mapped)))return 1;
            check(!std::memcmp(mapped,expected.data()+16,xg.bytes),"GPU sample retile matches uncached original XG, metadata, padding and CPU edits");
            std::memcpy(canonical.data()+16,mapped,xg.bytes);transfer.readback()->Unmap(0,nullptr);
            check(canonical==expected,"GPU sample publication preserves every neighboring guard byte");
        }
        TitleTextureLayout narrow_layout;
        hr=create_xg_texture_layout(width,height,1,1,format,1,narrow_layout,
            bind,samples);
        check(SUCCEEDED(hr) && sample_fixture(std::move(narrow_layout),fence->GetCompletedValue()+1),
            "GPU sample transport preserves native clear, fence gating, CPU reuse and the original format validation");
    }
    for(const bool sparse:{false,true}) {
        const auto fail=[&](int line){
            std::cerr<<"scatter failed line="<<line<<" hr=0x"<<std::hex<<hr<<" device=0x"<<device->GetDeviceRemovedReason()<<std::dec<<'\n';
            ComPtr<ID3D12InfoQueue> info;
            if(SUCCEEDED(device.As(&info))) {
                const auto count=info->GetNumStoredMessages();
                for(UINT64 i=count>12 ? count-12:0;i<count;++i) {
                    SIZE_T size=0;info->GetMessage(i,nullptr,&size);if(size>8192)continue;
                    std::vector<BYTE> storage(size);auto* message=reinterpret_cast<D3D12_MESSAGE*>(storage.data());
                    if(SUCCEEDED(info->GetMessage(i,message,&size)))std::cerr<<message->pDescription<<'\n';
                }
            }
            return 1;
        };
        ComPtr<ID3D12Fence> fixture_fence;
        if(FAILED(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&fixture_fence))))return fail(__LINE__);
        HANDLE drained=CreateEventW(nullptr,FALSE,FALSE,nullptr);if(!drained)return fail(__LINE__);
        hr=queue->Signal(fixture_fence.Get(),1);if(SUCCEEDED(hr))hr=fixture_fence->SetEventOnCompletion(1,drained);
        const bool idle=SUCCEEDED(hr) && WaitForSingleObject(drained,3000)==WAIT_OBJECT_0;CloseHandle(drained);if(!idle)return fail(__LINE__);
        struct Addresses { std::array<UINT32,2> depth{12,16},stencil{8,22}; };
        auto owner=std::make_shared<Addresses>();if(sparse)owner->stencil[1]=1000;
        const SIZE_T bytes=sparse ? 1024:64;
        TitleTextureSampleOffsets map;map.planes={owner->depth.data(),owner->stencil.data()};map.count=2;
        map.htile_offset=bytes-4;map.htile_bytes=4;map.expanded_htile=0xfffff3ffu;
        D3D12_RESOURCE_DESC desc{};desc.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;desc.Width=desc.Height=1;
        desc.DepthOrArraySize=2;desc.MipLevels=1;desc.Format=DXGI_FORMAT_R32G32_UINT;desc.SampleDesc.Count=1;
        D3D12_HEAP_PROPERTIES heap{};heap.Type=D3D12_HEAP_TYPE_DEFAULT;
        ComPtr<ID3D12Resource> array;
        if(FAILED(device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&desc,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&array))))return fail(__LINE__);
        std::array<D3D12_PLACED_SUBRESOURCE_FOOTPRINT,2> footprints;
        device->GetCopyableFootprints(&desc,0,2,0,footprints.data(),nullptr,nullptr,nullptr);
        TextureLayoutTransfer transfer;
        hr=transfer.initialize_samples(device.Get(),map,1,1,footprints,bytes,owner);
        if(hr!=S_OK)return fail(__LINE__);
        std::vector<BYTE> canonical(bytes,0x5a);
        for(UINT sample=0;sample<2;++sample){const UINT depth=0x3e800000u+sample*0x800000u;std::memcpy(canonical.data()+owner->depth[sample],&depth,4);canonical[owner->stencil[sample]]=BYTE(sample*37+5);}
        std::memcpy(canonical.data()+map.htile_offset,&map.expanded_htile,4);
        if(FAILED(transfer.prepare(canonical.data())) || FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(),nullptr)))return fail(__LINE__);
        transfer.detile_samples(list.Get(),array.Get());barrier(list.Get(),array.Get(),D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_COPY_SOURCE);
        for(UINT sample=0;sample<2;++sample) {
            D3D12_TEXTURE_COPY_LOCATION from{},to{};from.pResource=array.Get();from.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;from.SubresourceIndex=sample;
            to.pResource=readback.Get();to.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;to.PlacedFootprint=footprints[sample];list->CopyTextureRegion(&to,0,0,0,&from,nullptr);
        }
        auto expected=canonical;void* mapped=nullptr;if(FAILED(upload->Map(0,nullptr,&mapped)))return fail(__LINE__);
        for(UINT sample=0;sample<2;++sample) {
            const UINT values[]{0x3e000000u+sample*0x1000000u,0xaabbcc00u+sample*71+13};
            std::memcpy(static_cast<BYTE*>(mapped)+footprints[sample].Offset,values,sizeof values);
            std::memcpy(expected.data()+owner->depth[sample],values,4);expected[owner->stencil[sample]]=BYTE(values[1]);
        }
        upload->Unmap(0,nullptr);barrier(list.Get(),array.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_COPY_DEST);
        for(UINT sample=0;sample<2;++sample) {
            D3D12_TEXTURE_COPY_LOCATION from{},to{};from.pResource=upload.Get();from.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;from.PlacedFootprint=footprints[sample];
            to.pResource=array.Get();to.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;to.SubresourceIndex=sample;list->CopyTextureRegion(&to,0,0,0,&from,nullptr);
        }
        barrier(list.Get(),array.Get(),D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_COPY_SOURCE);transfer.retile_samples(list.Get(),array.Get());
        if(FAILED(list->Close()))return fail(__LINE__);queue->ExecuteCommandLists(1,lists);
        const UINT64 value=2;HANDLE ready=CreateEventW(nullptr,FALSE,FALSE,nullptr);if(!ready)return fail(__LINE__);
        hr=queue->Signal(fixture_fence.Get(),value);if(SUCCEEDED(hr))hr=fixture_fence->SetEventOnCompletion(value,ready);
        const bool done=SUCCEEDED(hr) && WaitForSingleObject(ready,3000)==WAIT_OBJECT_0;CloseHandle(ready);
        if(!done){std::cerr<<"scatter fence="<<fixture_fence->GetCompletedValue()<<" requested="<<value<<'\n';return fail(__LINE__);}
        if(FAILED(readback->Map(0,nullptr,&mapped)))return fail(__LINE__);bool exact=true;
        for(UINT sample=0;sample<2;++sample){UINT values[2]{};std::memcpy(values,static_cast<BYTE*>(mapped)+footprints[sample].Offset,sizeof values);exact=exact && values[0]==0x3e800000u+sample*0x800000u && values[1]==sample*37+5;}
        readback->Unmap(0,nullptr);check(exact,"two-sample depth/stencil detile preserves the independent address planes");
        if(FAILED(transfer.readback()->Map(0,nullptr,&mapped)))return fail(__LINE__);
        check(!std::memcmp(mapped,expected.data(),bytes),sparse ? "sparse atomic stencil scatter preserves every unmapped byte" :
            "stencil scatter preserves partial words and intervening depth words");
        transfer.readback()->Unmap(0,nullptr);
        // Only layout padding survives a full overwrite. Split a gap between
        // two different mirror views, with a nonzero offset in the second.
        auto left=std::make_shared<std::vector<BYTE>>(expected.begin(),expected.begin()+3);
        auto right=std::make_shared<std::vector<BYTE>>(expected.begin()+2,expected.end());
        const TextureBackingSpan spans[]{
            {std::shared_ptr<void>(left,left->data()),0,3,0},
            {std::shared_ptr<void>(right,right->data()),1,bytes-3,3}};
        check(transfer.prepare(nullptr,true,{spans,1})==E_INVALIDARG,"missing padding backing is rejected");
        (*left)[2]=expected[2]=0xb4;(*right)[1]=expected[3]=0x83;
        if(transfer.prepare(nullptr,true,spans)!=S_OK || FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(),nullptr)))return fail(__LINE__);
        transfer.retile_samples(list.Get(),array.Get());
        if(FAILED(list->Close()))return fail(__LINE__);
        queue->ExecuteCommandLists(1,lists);
        if(FAILED(queue->Signal(fixture_fence.Get(),value+1)) || FAILED(fixture_fence->SetEventOnCompletion(value+1,nullptr)) ||
            FAILED(transfer.readback()->Map(0,nullptr,&mapped)))return fail(__LINE__);
        check(!std::memcmp(mapped,expected.data(),bytes),"discarded multisample images preserve padding across disjoint physical views");
        transfer.readback()->Unmap(0,nullptr);
    }
    if(!bgra_only) {
        constexpr SIZE_T image_bytes=4u<<20,region_bytes=image_bytes+65536;
        auto* image_region=static_cast<BYTE*>(virtual_allocate(nullptr,region_bytes,0x30002000,PAGE_READWRITE));
        if(!image_region || virtual_allocate(image_region,region_bytes,0x30001000,PAGE_READWRITE)!=image_region)return 1;
        std::memset(image_region,0x5a,region_bytes);
        auto image_context=std::make_shared<LinearTextureFixture>();image_context->width=image_context->height=1024;
        TitleTextureLayout image_layout;image_layout.bytes=image_bytes;image_layout.alignment=16;image_layout.context=image_context;
        image_layout.copy=linear_texture_copy;image_layout.demand_coherence=true;
        auto& image_desc=image_layout.resource_desc;image_desc.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        image_desc.Width=image_desc.Height=1024;image_desc.DepthOrArraySize=image_desc.MipLevels=1;
        image_desc.Format=DXGI_FORMAT_R8G8B8A8_UNORM;image_desc.SampleDesc.Count=1;
        TitleGpuResource queued_image;
        if(acquire_title_gpu_texture(image_region+16,image_layout,device.Get(),queued_image)!=S_OK)return 1;
        const TitleGpuQueuedAccess image_access[]{ {&queued_image,false} };
        auto image_owner=std::make_shared<int>(1);std::shared_ptr<void> first_reservation,second_reservation;
        const UINT iterations=argc==3 && std::strcmp(argv[2],"--coherence-churn")==0 ? 128:8;
        const auto reservation_start=std::chrono::steady_clock::now();
        bool reservations_exact=true;
        for(UINT i=0;i<iterations;++i) {
            if(reserve_title_gpu_access(image_access,image_owner,[](void*){},nullptr,first_reservation)!=S_OK ||
                reserve_title_gpu_access(image_access,image_owner,[](void*){},nullptr,second_reservation)!=S_OK)return 1;
            first_reservation.reset();MEMORY_BASIC_INFORMATION info{};
            reservations_exact=reservations_exact && VirtualQuery(image_region+16,&info,sizeof info) && info.Protect==PAGE_READONLY;
            second_reservation.reset();
            reservations_exact=reservations_exact && *static_cast<volatile BYTE*>(image_region+16)==0x5a;
        }
        std::cout<<"queued-ownership reservations="<<iterations*2<<" wall_ms="<<
            std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-reservation_start).count()<<'\n';
        *static_cast<volatile BYTE*>(image_region+16)=0x69;
        check(reservations_exact && image_region[16]==0x69 && image_region[15]==0x5a && image_region[image_bytes+16]==0x5a,
            "overlapping queued readers preserve exclusion until the final lease, including repeated large-image reservations and guards");
        if(release_title_gpu_resource(queued_image,fence.Get(),fence->GetCompletedValue())!=S_OK || !virtual_free(image_region,0,MEM_RELEASE))return 1;
    }
    if(!bgra_only) {
        // Packets reading one large input share its guard pages; distinct live guards still share one 256-MiB page budget.
        constexpr SIZE_T large_bytes=192u<<20,other_bytes=68u<<20;
        auto* large_region=static_cast<BYTE*>(virtual_allocate(nullptr,large_bytes+other_bytes,0x30002000,PAGE_READWRITE));
        if(!large_region || virtual_allocate(large_region,large_bytes+other_bytes,0x30001000,PAGE_READWRITE)!=large_region)return 1;
        TitleGpuResource large_input,other_input;
        if(acquire_title_gpu_buffer(large_region,large_bytes,device.Get(),large_input,D3D12_RESOURCE_FLAG_NONE,true)!=S_OK ||
            acquire_title_gpu_buffer(large_region+large_bytes,other_bytes,device.Get(),other_input,D3D12_RESOURCE_FLAG_NONE,true)!=S_OK)return 1;
        auto budget_owner=std::make_shared<int>(2);std::vector<std::shared_ptr<void>> large_leases(8);std::shared_ptr<void> other_lease;
        TitleGpuQueuedFallback reason{};
        const TitleGpuQueuedAccess large_access[]{ {&large_input,false} },other_access[]{ {&other_input,false} };
        const auto start=std::chrono::steady_clock::now();
        bool shared=true;
        for(auto& lease:large_leases)shared=shared && reserve_title_gpu_access(large_access,budget_owner,[](void*){},nullptr,lease,&reason)==S_OK && lease;
        std::cout<<"queued-page-budget shared_reservations="<<large_leases.size()<<" wall_ms="<<
            std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count()<<'\n';
        check(shared,"eight packets reading one 192-MiB input share its guarded pages");
        check(reserve_title_gpu_access(other_access,budget_owner,[](void*){},nullptr,other_lease,&reason)==S_FALSE && !other_lease &&
              reason==TitleGpuQueuedFallback::page_budget,"a distinct guard beyond 256 MiB of live guarded pages is declined");
        large_leases.resize(1);
        check(reserve_title_gpu_access(other_access,budget_owner,[](void*){},nullptr,other_lease,&reason)==S_FALSE && !other_lease,
              "a shared guard stays charged while any packet still holds it");
        large_leases.clear();
        check(reserve_title_gpu_access(other_access,budget_owner,[](void*){},nullptr,other_lease,&reason)==S_OK && other_lease,
              "the last release returns the shared guard's pages");
        other_lease.reset();
        if(release_title_gpu_resource(large_input,fence.Get(),fence->GetCompletedValue())!=S_OK ||
            release_title_gpu_resource(other_input,fence.Get(),fence->GetCompletedValue())!=S_OK || !virtual_free(large_region,0,MEM_RELEASE))return 1;
    }
    if(!bgra_only) {
        for(const bool physical : {false,true}) {
            auto* canonical=static_cast<BYTE*>(virtual_allocate(nullptr,physical ? 131072:65536,0x30002000,PAGE_READWRITE));
            auto* alias=physical ? static_cast<BYTE*>(virtual_allocate(nullptr,65536,0x30002000,PAGE_READWRITE)):canonical;
            const UINT page=506;
            if(!canonical || !alias || (physical ? map_title_esram(1,canonical,1,&page)!=S_OK || map_title_esram(1,alias,1,&page)!=S_OK :
                virtual_allocate(canonical,65536,0x30001000,PAGE_READWRITE)!=canonical))return 1;
            if(physical && virtual_allocate(canonical+65536,65536,0x30001000,PAGE_READWRITE)!=canonical+65536)return 1;
            std::memset(canonical,0x42,256);
            TitleGpuResource output;
            if(acquire_title_gpu_buffer(canonical+128,64,device.Get(),output,D3D12_RESOURCE_FLAG_NONE,true)!=S_OK)return 1;
            UINT frees=0;
            output.allocation_owner=std::shared_ptr<void>(canonical,[&](void*){++frees;});
            std::weak_ptr<void> lifetime=output.allocation_owner;
            TitleGpuBufferToken input_proof;
            std::array<BYTE,64> input_snapshot{};
            if(!physical)check(copy_title_gpu_batch_input(output,0,input_snapshot.size(),input_snapshot.data(),&input_proof)==S_OK &&
                input_proof.unchanged() && std::all_of(input_snapshot.begin(),input_snapshot.end(),[](BYTE value){return value==0x42;}),
                "a DDR input snapshot has a current page-generation proof before writer admission");
            else {
                check(copy_title_gpu_batch_input(output,0,input_snapshot.size(),input_snapshot.data(),&input_proof)==S_OK &&
                    !input_proof.unchanged() && input_snapshot[0]==0x42,
                    "an ESRAM input copy never grants a DDR-only virtual page proof");
                alias[128]=0x63;
                check(!input_proof.unchanged() && canonical[128]==0x63,
                    "a write through a distinct physical alias cannot leave a reusable input proof");
                check(copy_title_gpu_batch_input(output,0,input_snapshot.size(),input_snapshot.data(),&input_proof)==S_OK &&
                    !input_proof.unchanged() && input_snapshot[0]==0x63,
                    "a later ESRAM input capture reads current physical alias bytes");
                alias[128]=0x42;
                TitleGpuResource alias_input;
                if(acquire_title_gpu_buffer(alias+128,64,device.Get(),alias_input,D3D12_RESOURCE_FLAG_NONE,true)!=S_OK)return 1;
                void* cpu=nullptr;
                if(map_title_gpu_resource(alias_input,&cpu,false,true)!=S_OK)return 1;
                input_snapshot.fill(0xa5);
                check(copy_title_gpu_batch_input(output,0,input_snapshot.size(),input_snapshot.data(),&input_proof)==HRESULT_FROM_WIN32(ERROR_BUSY) &&
                    !input_proof.unchanged() && std::all_of(input_snapshot.begin(),input_snapshot.end(),[](BYTE value){return value==0xa5;}),
                    "ESRAM capture refuses a CPU owner at another virtual address before copying any bytes");
                if(unmap_title_gpu_resource(alias_input)!=S_OK ||
                    release_title_gpu_resource(alias_input,fence.Get(),fence->GetCompletedValue())!=S_OK)return 1;
                std::memset(canonical+65504,0x73,64);
                TitleGpuResource mixed_input;
                if(acquire_title_gpu_buffer(canonical+65504,64,device.Get(),mixed_input,D3D12_RESOURCE_FLAG_NONE,true)!=S_OK)return 1;
                check(copy_title_gpu_batch_input(mixed_input,0,input_snapshot.size(),input_snapshot.data(),&input_proof)==S_OK &&
                    !input_proof.unchanged() && std::all_of(input_snapshot.begin(),input_snapshot.end(),[](BYTE value){return value==0x73;}),
                    "mixed DDR and ESRAM snapshots retain physical ownership and never grant a DDR-only proof");
                alias[65535]=0x74;
                check(copy_title_gpu_batch_input(mixed_input,0,input_snapshot.size(),input_snapshot.data(),&input_proof)==S_OK &&
                    !input_proof.unchanged() && input_snapshot[31]==0x74 && input_snapshot[32]==0x73,
                    "mixed snapshots observe a physical alias edit without altering the DDR tail");
                if(release_title_gpu_resource(mixed_input,fence.Get(),fence->GetCompletedValue())!=S_OK)return 1;
            }
            auto owner=std::make_shared<int>(1);std::shared_ptr<void> reservation,submission;
            const TitleGpuQueuedAccess access[]{ {&output,true} };
            check(reserve_title_gpu_access(access,owner,[](void*){},nullptr,reservation)==S_OK,
                "writable buffers reserve physical pages and a private canonical mirror before enqueue");
            if(!reservation)return 1;
            const auto hooks=reinterpret_cast<void(WINAPI*)(void*,void*)>(resolve_kernelx({"kernelx.dll","XMemSetAllocationHooks",0}));
            queued_free_metadata=canonical+16;queued_free_calls=0;
            hooks(nullptr,reinterpret_cast<void*>(&queued_metadata_free));
            release_title_gpu_allocation(canonical+512,attributes,true);
            check(queued_free_calls==0,"worker allocation hooks defer metadata writes while later buffer writers protect the same page");
            std::shared_ptr<void> refused_reservation;
            TitleGpuQueuedFallback reason{};
            check(reserve_title_gpu_access(access,owner,[](void*){},nullptr,refused_reservation,&reason)==S_FALSE && !refused_reservation && reason==TitleGpuQueuedFallback::allocator_callback,
                "pending allocator callbacks stop new writable reservations while the admitted worker drains");
            void* refused=nullptr;
            check(map_title_gpu_resource(output,&refused,false,false)==E_PENDING && !refused,
                "queued writable buffers refuse CPU reads before the worker publishes a fence");
            if(!physical)check(!input_proof.unchanged(),
                "writer admission invalidates the earlier input proof before native execution starts");
            ComPtr<ID3D12Resource> input;ComPtr<ID3D12Fence> gate,done;
            D3D12_HEAP_PROPERTIES heap{};heap.Type=D3D12_HEAP_TYPE_UPLOAD;
            D3D12_RESOURCE_DESC desc{};desc.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;desc.Width=256;
            desc.Height=desc.DepthOrArraySize=desc.MipLevels=1;desc.SampleDesc.Count=1;desc.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            if(FAILED(device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&desc,D3D12_RESOURCE_STATE_GENERIC_READ,nullptr,IID_PPV_ARGS(&input))) ||
                FAILED(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&gate))) ||
                FAILED(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&done))))return 1;
            void* bytes=nullptr;if(FAILED(input->Map(0,nullptr,&bytes)))return 1;
            std::memset(bytes,0xa7,64);input->Unmap(0,nullptr);
            if(FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(),nullptr)) ||
                begin_title_gpu_buffer(output,list.Get(),D3D12_RESOURCE_STATE_COPY_DEST,false,queue.Get())!=S_OK)return 1;
            list->CopyBufferRegion(output.resource,16,input.Get(),0,32);
            if(end_title_gpu_buffer(output,list.Get())!=S_OK || FAILED(list->Close()))return 1;
            TitleGpuResource* resources[]{&output};
            check(prepare_title_gpu_submission(resources,submission)==S_OK && submission,
                "mirrored writable buffers retain native ownership for asynchronous submission");
            if(!submission || FAILED(queue->Wait(gate.Get(),1)))return 1;
            queue->ExecuteCommandLists(1,lists);
            if(FAILED(queue->Signal(done.Get(),1)) || publish_title_gpu_submission(submission,queue.Get(),done.Get(),1)!=S_OK) {
                gate->Signal(1);return 1;
            }
            reservation.reset();
            check(map_title_gpu_resource(output,&refused,false,false)==E_PENDING && !refused,
                "CPU reads remain pending after queued ownership hands off to the actual GPU fence");
            check(release_title_gpu_resource(output,done.Get(),1,true)==S_OK && !lifetime.expired() && frees==0,
                "a writable submission retains the allocation callback after its original logical owner is released");
            auto reader=std::async(std::launch::async,[&]{return *static_cast<volatile BYTE*>(alias+144);});
            const bool blocked=reader.wait_for(std::chrono::milliseconds(20))==std::future_status::timeout;
            gate->Signal(1);
            const auto value=reader.get();
            check(blocked && value==0xa7 && std::all_of(alias+128,alias+144,[](BYTE value){return value==0x42;}) &&
                std::all_of(alias+144,alias+176,[](BYTE value){return value==0xa7;}) &&
                std::all_of(alias+176,alias+192,[](BYTE value){return value==0x42;}) &&
                alias[127]==0x42 && alias[192]==0x42,
                "DDR and ESRAM CPU aliases wait for the GPU fence and receive exact writes without changing neighbors");
            submission.reset();
            check(lifetime.expired() && frees==1,"the writable allocation callback runs exactly once after final fence retirement");
            drain_title_gpu_allocation_callbacks();
            check(queued_free_calls==1 && canonical[16]==0x79,"retired writable guards release the original metadata callback exactly once");
            TitleGpuResource read_input;
            if(acquire_title_gpu_buffer(canonical+128,64,device.Get(),read_input,D3D12_RESOURCE_FLAG_NONE,true)!=S_OK)return 1;
            const TitleGpuQueuedAccess read_access[]{ {&read_input,false} };
            if(reserve_title_gpu_access(read_access,owner,[](void*){},nullptr,reservation)!=S_OK)return 1;
            queued_free_calls=0;
            release_title_gpu_allocation(canonical+512,attributes,true);
            check(queued_free_calls==0,"static buffer readers defer allocator metadata writes sharing their guarded page");
            check(reserve_title_gpu_access(read_access,owner,[](void*){},nullptr,refused_reservation,&reason)==S_FALSE &&
                !refused_reservation && reason==TitleGpuQueuedFallback::allocator_callback,
                "pending allocator callbacks also stop new static buffer readers");
            TitleGpuCaptureWatch pending_capture;
            check(observe_title_gpu_capture(read_input,0,owner,pending_capture)==S_FALSE && !pending_capture.state && !queued_free_calls,
                "capture cannot drain an allocator callback while a real reader still owns its pages");
            auto* read_alias=physical ? alias+128:canonical+128;
            const BYTE observed=*read_alias;
            auto writer=std::async(std::launch::async,[&]{*static_cast<volatile BYTE*>(read_alias)=0x61;});
            const bool read_excludes_write=writer.wait_for(std::chrono::milliseconds(20))==std::future_status::timeout;
            reservation.reset();writer.get();
            check(observe_title_gpu_capture(read_input,0,owner,pending_capture)==S_OK && pending_capture.state,
                "capture drains retired allocation callbacks before acquiring its observation guard");
            check(observed==0x42 && read_excludes_write && canonical[128]==0x61 && queued_free_calls==1,
                "DDR and ESRAM static read leases allow CPU reads, exclude alias writes and release callbacks after handoff");
            pending_capture.state.reset();
            {
                TitleGpuCaptureWatch callback_watch;std::vector<TitleGpuCaptureSpan> callback_spans;
                auto callback_owner=std::make_shared<int>(2);std::weak_ptr<void> callback_lifetime=callback_owner;
                SynchronousCaptureCallback callback;callback.resource=&read_input;callback.owner=callback_owner;callback.watch=&callback_watch;callback.spans=&callback_spans;
                synchronous_capture_callback=&callback;hooks(nullptr,reinterpret_cast<void*>(&synchronous_capture_free));
                void* cpu=nullptr;if(map_title_gpu_resource(read_input,&cpu,false,false)!=S_OK)return 1;
                release_title_gpu_allocation(canonical+512,attributes,false);
                check(callback.observed==S_FALSE && !callback_watch.state,
                    "an active allocator callback cannot observe a CPU-mapped resource or alias");
                if(unmap_title_gpu_resource(read_input)!=S_OK)return 1;
                if(reserve_title_gpu_access(read_access,owner,[](void*){},nullptr,reservation)!=S_OK)return 1;
                release_title_gpu_allocation(canonical+512,attributes,false);
                check(callback.observed==S_FALSE && !callback_watch.state,
                    "an active callback still refuses capture while any buffer access remains enqueued");
                reservation.reset();
                callback.write_after=physical ? alias+16:canonical+16;
                release_title_gpu_allocation(canonical+512,attributes,false);
                UINT64 changed=0;
                check(callback.read==S_FALSE && callback.write==S_FALSE && callback.read_reason==TitleGpuQueuedFallback::allocator_callback &&
                    callback.write_reason==TitleGpuQueuedFallback::allocator_callback && callback.observed==S_OK && callback.snapshot==S_OK &&
                    callback.rearmed==S_OK && callback.copied==S_OK && callback_spans.size()==1 && callback_spans[0].bytes[0]==0x61 &&
                    title_gpu_capture_cpu_generation(callback_watch,changed)==S_OK && changed>callback.generation,
                    "same-thread allocator capture releases each synchronous lease before callback writes while ordinary reservations stay refused");
                callback_owner.reset();callback.owner.reset();
                check(!callback_lifetime.expired(),"the synchronous capture watch retains its owner after all transient leases retire");
                callback_watch.state.reset();check(callback_lifetime.expired(),"capture retirement releases the retained owner without a queued lease leak");
                hooks(nullptr,reinterpret_cast<void*>(&queued_metadata_free));synchronous_capture_callback=nullptr;
            }
            TitleGpuResource watched_input;
            if(acquire_title_gpu_buffer(canonical+128,8192,device.Get(),watched_input,D3D12_RESOURCE_FLAG_NONE,true)!=S_OK)return 1;
            auto capture_owner=std::make_shared<int>(1);std::weak_ptr<void> capture_lifetime=capture_owner;
            TitleGpuCaptureWatch capture_watch;
            if(observe_title_gpu_capture(watched_input,0,capture_owner,capture_watch)!=S_OK)return 1;
            capture_owner.reset();UINT64 generation=0,clean_generation=0;
            check(!capture_lifetime.expired() && title_gpu_capture_cpu_generation(capture_watch,clean_generation)==S_OK,
                "capture observation retains its owner and starts with a valid CPU generation");
            std::vector<TitleGpuCaptureSpan> captured;
            if(snapshot_title_gpu_capture_observed(capture_watch,captured,8192,generation)!=S_OK)return 1;
            const BYTE clean_read=*static_cast<volatile BYTE*>(read_alias);
            check(clean_read==0x61 && generation==clean_generation && title_gpu_capture_cpu_generation(capture_watch,generation)==S_OK && generation==clean_generation,
                "clean DDR and ESRAM reads and capture snapshots do not invent CPU write events");
            *static_cast<volatile BYTE*>(read_alias)=0x62;
            *static_cast<volatile BYTE*>(read_alias+5000)=0x66;
            check(title_gpu_capture_cpu_generation(capture_watch,generation)==S_OK && generation>clean_generation &&
                snapshot_title_gpu_capture_observed(capture_watch,captured,8192,generation)==S_OK && captured.size()==1 &&
                captured[0].bytes.size()==8192 && captured[0].bytes[0]==0x62 && captured[0].bytes[5000]==0x66,
                "capture observes raw alias writes after the first fault unseals multiple pages");
            clean_generation=generation;const auto retained_bytes=captured[0].bytes;UINT64 refused_generation=UINT64_MAX;
            check(snapshot_title_gpu_capture_observed(capture_watch,captured,8191,refused_generation)==E_OUTOFMEMORY &&
                refused_generation==UINT64_MAX && captured.size()==1 && captured[0].bytes==retained_bytes,
                "an insufficient capture budget never publishes partial bytes or a new generation");
            if(reserve_title_gpu_access(read_access,owner,[](void*){},nullptr,reservation)!=S_OK)return 1;
            auto observed_writer=std::async(std::launch::async,[&]{*static_cast<volatile BYTE*>(read_alias)=0x72;});
            const bool observed_blocked=observed_writer.wait_for(std::chrono::milliseconds(20))==std::future_status::timeout;
            check(observed_blocked && title_gpu_capture_cpu_generation(capture_watch,generation)==S_OK && generation==clean_generation,
                "capture observation cannot bypass a queued GPU reader or label its blocked CPU writer prematurely");
            reservation.reset();observed_writer.get();
            if(snapshot_title_gpu_capture_observed(capture_watch,captured,8192,generation)!=S_OK)return 1;
            check(generation>clean_generation && captured[0].bytes[0]==0x72,
                "a CPU writer changes the capture generation only after its real ownership handoff");
            clean_generation=generation;
            const TitleGpuQueuedAccess write_access[]{ {&read_input,true} };
            if(FAILED(input->Map(0,nullptr,&bytes)))return 1;
            std::memset(bytes,0xb6,16);input->Unmap(0,nullptr);
            if(reserve_title_gpu_access(write_access,owner,[](void*){},nullptr,reservation)!=S_OK || FAILED(allocator->Reset()) ||
                FAILED(list->Reset(allocator.Get(),nullptr)) || begin_title_gpu_buffer(read_input,list.Get(),D3D12_RESOURCE_STATE_COPY_DEST,false,queue.Get())!=S_OK)return 1;
            list->CopyBufferRegion(read_input.resource,16,input.Get(),0,16);
            if(end_title_gpu_buffer(read_input,list.Get())!=S_OK || FAILED(list->Close()))return 1;
            TitleGpuResource* watched_outputs[]{&read_input};
            if(prepare_title_gpu_submission(watched_outputs,submission)!=S_OK || FAILED(queue->Wait(gate.Get(),2)))return 1;
            queue->ExecuteCommandLists(1,lists);
            if(FAILED(queue->Signal(done.Get(),2)) || publish_title_gpu_submission(submission,queue.Get(),done.Get(),2)!=S_OK){gate->Signal(2);return 1;}
            reservation.reset();
            check(title_gpu_capture_cpu_generation(capture_watch,generation)==S_OK && generation==clean_generation,
                "a native GPU writer does not become a CPU publication in the frame trace");
            SynchronousCaptureCallback callback;callback.resource=&watched_input;callback.owner=owner;callback.watch=&capture_watch;callback.spans=&captured;
            synchronous_capture_callback=&callback;hooks(nullptr,reinterpret_cast<void*>(&synchronous_capture_free));
            auto observed_snapshot=std::async(std::launch::async,[&]{release_title_gpu_allocation(canonical+512,attributes,false);return callback.snapshot;});
            const bool snapshot_waited=observed_snapshot.wait_for(std::chrono::milliseconds(20))==std::future_status::timeout;
            gate->Signal(2);const auto snapshot_result=observed_snapshot.get();
            generation=callback.generation;
            check(snapshot_waited && snapshot_result==S_OK && generation==clean_generation && captured[0].bytes[16]==0xb6 &&
                captured[0].bytes[0]==0x72 && captured[0].bytes[5000]==0x66 && callback.rearmed==S_OK &&
                callback.read==S_FALSE && callback.write==S_FALSE,
                "capture inside an active allocator callback waits for the real GPU fence without a worker/callback deadlock or fabricated CPU writes");
            hooks(nullptr,reinterpret_cast<void*>(&queued_metadata_free));synchronous_capture_callback=nullptr;
            submission.reset();
            UINT64 publications=UINT64_MAX;
            check(title_gpu_capture_cpu_epochs(capture_watch,generation,publications)==S_OK && publications==0,
                "diagnostic snapshots do not invent guest CPU readback events");
            if(FAILED(input->Map(0,nullptr,&bytes)))return 1;
            std::memset(bytes,0xc7,16);input->Unmap(0,nullptr);
            if(reserve_title_gpu_access(write_access,owner,[](void*){},nullptr,reservation)!=S_OK || FAILED(allocator->Reset()) ||
                FAILED(list->Reset(allocator.Get(),nullptr)) || begin_title_gpu_buffer(read_input,list.Get(),D3D12_RESOURCE_STATE_COPY_DEST,false,queue.Get())!=S_OK)return 1;
            list->CopyBufferRegion(read_input.resource,32,input.Get(),0,16);
            if(end_title_gpu_buffer(read_input,list.Get())!=S_OK || FAILED(list->Close()) ||
                prepare_title_gpu_submission(watched_outputs,submission)!=S_OK || FAILED(queue->Wait(gate.Get(),3)))return 1;
            queue->ExecuteCommandLists(1,lists);
            if(FAILED(queue->Signal(done.Get(),3)) || publish_title_gpu_submission(submission,queue.Get(),done.Get(),3)!=S_OK){gate->Signal(3);return 1;}
            reservation.reset();
            auto guest_read=std::async(std::launch::async,[&]{return *static_cast<volatile BYTE*>(read_alias+32);});
            const bool read_waited=guest_read.wait_for(std::chrono::milliseconds(20))==std::future_status::timeout;
            gate->Signal(3);const auto read_result=guest_read.get();
            check(read_waited && read_result==0xc7 && title_gpu_capture_cpu_epochs(capture_watch,generation,publications)==S_OK &&
                generation==clean_generation && publications>0,
                "actual CPU reads retain the GPU fence and advance readback epochs without inventing CPU writes");
            submission.reset();
            if(physical) {
                const UINT replacement=507;
                check(map_title_esram(1,alias,1,&replacement)==S_OK &&
                    title_gpu_capture_cpu_generation(capture_watch,generation)==HRESULT_FROM_WIN32(ERROR_REVISION_MISMATCH),
                    "an ESRAM alias remap invalidates an active capture observation explicitly");
            }
            capture_watch.state.reset();
            check(capture_lifetime.expired(),"capture observation releases its retained owner exactly at retirement");
            if(physical && map_title_esram(1,alias,1,&page)!=S_OK)return 1;
            if(release_title_gpu_resource(watched_input,done.Get(),3)!=S_OK || release_title_gpu_resource(read_input,done.Get(),3)!=S_OK)return 1;
            hooks(nullptr,nullptr);queued_free_metadata=nullptr;
            if(physical)virtual_free(alias,0,MEM_RELEASE);
            virtual_free(canonical,0,MEM_RELEASE);
        }
        // Open-buffer batch token: clean reads skip dirty scans and stay valid until CPU write or release_dirty_pages.
        constexpr SIZE_T bytes=16384;
        auto* region=static_cast<BYTE*>(virtual_allocate(nullptr,65536,0x30002000,PAGE_READWRITE));
        if(!region || virtual_allocate(region,65536,0x30001000,PAGE_READWRITE)!=region)return 1;
        std::memset(region,0x42,bytes);
        TitleGpuResource buf;
        if(acquire_title_gpu_buffer(region,bytes,device.Get(),buf,D3D12_RESOURCE_FLAG_NONE,true)!=S_OK)return 1;
        HANDLE queued_wakeup=CreateEventW(nullptr,TRUE,FALSE,nullptr);if(!queued_wakeup)return 1;
        auto queued_owner=std::make_shared<int>(1);std::shared_ptr<void> queued_lease;
        const auto notify=[](void* p){SetEvent(static_cast<HANDLE>(p));};
        const TitleGpuQueuedAccess invalid_access[]{ {&buf,false},{nullptr,true} };
        check(reserve_title_gpu_access(invalid_access,queued_owner,notify,queued_wakeup,queued_lease)==E_INVALIDARG && !queued_lease &&
            prepare_title_cpu_access(region,bytes,true)==S_OK,
            "a rejected queued reservation rolls back every registered page before CPU access resumes");
        const TitleGpuQueuedAccess queued_access[]{ {&buf,false} };
        auto mixed_context=std::make_shared<LinearTextureFixture>();mixed_context->width=mixed_context->height=4;
        TitleTextureLayout mixed_layout;mixed_layout.bytes=64;mixed_layout.alignment=16;mixed_layout.context=mixed_context;
        mixed_layout.copy=linear_texture_copy;mixed_layout.demand_coherence=true;
        auto& mixed_desc=mixed_layout.resource_desc;mixed_desc.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        mixed_desc.Width=mixed_desc.Height=4;mixed_desc.DepthOrArraySize=mixed_desc.MipLevels=1;
        mixed_desc.Format=DXGI_FORMAT_R8G8B8A8_UNORM;mixed_desc.SampleDesc.Count=1;
        TitleGpuResource mixed_texture;
        if(acquire_title_gpu_texture(region+8192,mixed_layout,device.Get(),mixed_texture)!=S_OK)return 1;
        TitleGpuResource page_sibling;
        if(acquire_title_gpu_buffer(region+8192+256,216,device.Get(),page_sibling,D3D12_RESOURCE_FLAG_NONE,true)!=S_OK)return 1;
        bool exact_alias=false,protected_alias=false;
        check(title_gpu_resources_overlap(page_sibling,mixed_texture,exact_alias)==S_OK && !exact_alias &&
            title_gpu_resources_overlap(page_sibling,mixed_texture,protected_alias,true)==S_OK && protected_alias,
            "disjoint buffer and texture bytes still share a protected allocator page for queued-input safety");
        const TitleGpuQueuedAccess guarded_texture[]{ {&mixed_texture,true} };
        check(check_title_gpu_snapshot(page_sibling,guarded_texture,true)==S_FALSE &&
            check_title_gpu_snapshot(page_sibling,guarded_texture,false)==S_OK,
            "snapshot allocator protection includes disjoint bytes on the same page while constants check only written bytes");
        const TitleGpuQueuedAccess sibling_access[]{ {&page_sibling,false} };
        if(reserve_title_gpu_access(sibling_access,queued_owner,notify,queued_wakeup,queued_lease)!=S_OK)return 1;
        queued_lease.reset(); // Warm the alias cache before a texture guard joins the same physical page.
        const TitleGpuQueuedAccess sibling_mixed_access[]{ {&page_sibling,false},{&mixed_texture,true} };
        TitleGpuQueuedFallback sibling_reason{};
        check(reserve_title_gpu_access(sibling_mixed_access,queued_owner,notify,queued_wakeup,queued_lease,&sibling_reason)==S_FALSE &&
            !queued_lease && sibling_reason==TitleGpuQueuedFallback::mixed_alias,
            "queued alias cache invalidates on attachment and includes disjoint bytes on the same page");
        const TitleGpuQueuedAccess mixed_access[]{ {&buf,false},{&mixed_texture,true} };
        TitleGpuQueuedFallback reason{};
        check(reserve_title_gpu_access(mixed_access,queued_owner,notify,queued_wakeup,queued_lease,&reason)==S_FALSE && !queued_lease && reason==TitleGpuQueuedFallback::mixed_alias &&
            prepare_title_cpu_access(region,bytes,true)==S_OK,
            "buffer and writable texture aliases in one call retain synchronous ownership without exposing a partial reservation");
        if(release_title_gpu_resource(mixed_texture,fence.Get(),fence->GetCompletedValue())!=S_OK)return 1;
        check(reserve_title_gpu_access(sibling_access,queued_owner,notify,queued_wakeup,queued_lease)==S_OK,
            "queued alias cache invalidates when the conflicting texture guard is removed");
        queued_lease.reset();
        if(release_title_gpu_resource(page_sibling,fence.Get(),fence->GetCompletedValue())!=S_OK)return 1;
        TitleGpuResource cpu_alias;
        if(acquire_title_gpu_buffer(region+4096,4096,device.Get(),cpu_alias,D3D12_RESOURCE_FLAG_NONE,true)!=S_OK)return 1;
        void* aliased_map=nullptr;
        if(map_title_gpu_resource(cpu_alias,&aliased_map,false,true)!=S_OK)return 1;
        check(reserve_title_gpu_access(queued_access,queued_owner,notify,queued_wakeup,queued_lease,&reason)==S_FALSE && !queued_lease && reason==TitleGpuQueuedFallback::cpu_owner && aliased_map==region+4096,
            "a CPU map through another logical buffer prevents queued ownership before the producer returns");
        if(unmap_title_gpu_resource(cpu_alias)!=S_OK || release_title_gpu_resource(cpu_alias,fence.Get(),fence->GetCompletedValue())!=S_OK)return 1;
        if(reserve_title_gpu_access(queued_access,queued_owner,notify,queued_wakeup,queued_lease)!=S_OK)return 1;
        check(*static_cast<volatile BYTE*>(region)==0x42,"queued read ownership preserves clean CPU reads");
        void* queued_map=nullptr;
        check(map_title_gpu_resource(buf,&queued_map,false,true)==E_PENDING && !queued_map,
            "nonblocking Map refuses writes through a queued read reservation");
        ResetEvent(queued_wakeup);
        auto queued_writer=std::async(std::launch::async,[&] {*static_cast<volatile BYTE*>(region)=0x43;});
        check(WaitForSingleObject(queued_wakeup,1000)==WAIT_OBJECT_0 && queued_writer.wait_for(std::chrono::milliseconds(0))==std::future_status::timeout,
            "queued buffer readers block CPU writes and request the existing worker without waiting for queue capacity");
        queued_lease.reset();queued_writer.get();CloseHandle(queued_wakeup);
        check(*region==0x43,"cancelling an unstarted read reservation restores CPU writes");
        if(!original_xg) {
            // An allocator header can share a protected page with an unrelated small buffer.
            // Its callback waits for the recorder, which must be able to enter XMemFree meanwhile.
            using SetHooks=void (WINAPI*)(void* (WINAPI*)(SIZE_T,ULONGLONG),void (WINAPI*)(void*,ULONGLONG));
            const auto set_hooks=reinterpret_cast<SetHooks>(resolve_kernelx({"kernelx.dll","XMemSetAllocationHooks",0}));
            const auto hooked_allocate=reinterpret_cast<Allocate>(resolve_kernelx({"kernelx.dll","XMemAlloc",0}));
            const auto hooked_release=reinterpret_cast<Release>(resolve_kernelx({"kernelx.dll","XMemFree",0}));
            if(!set_hooks || !hooked_allocate || !hooked_release)return 1;
            TitleGpuResource small_buffer;
            if(acquire_title_gpu_buffer(region+512,216,device.Get(),small_buffer,D3D12_RESOURCE_FLAG_NONE,true)!=S_OK)return 1;
            const TitleGpuQueuedAccess small_access[]{ {&small_buffer,false} };
            HANDLE wakeup=CreateEventW(nullptr,TRUE,FALSE,nullptr);
            AllocationHookCycle cycle{region+256,CreateEventW(nullptr,TRUE,FALSE,nullptr),CreateEventW(nullptr,TRUE,FALSE,nullptr)};
            if(!wakeup || !cycle.entered || !cycle.retired)return 1;
            std::shared_ptr<void> first_reader,second_reader;
            if(reserve_title_gpu_access(small_access,queued_owner,notify,wakeup,first_reader)!=S_OK ||
               reserve_title_gpu_access(small_access,queued_owner,notify,wakeup,second_reader)!=S_OK)return 1;
            allocation_hook_cycle=&cycle;set_hooks(cycle_allocate,cycle_release);
            auto recorder=std::async(std::launch::async,[&] {
                const auto entered=WaitForSingleObject(wakeup,2000); // The CPU fault has requested this recorder.
                if(entered==WAIT_OBJECT_0)hooked_release(nullptr,0);
                first_reader.reset();second_reader.reset();return entered;
            });
            const auto result=hooked_allocate(1,0);
            const auto entered=recorder.get();
            set_hooks(nullptr,nullptr);allocation_hook_cycle=nullptr;
            check(entered==WAIT_OBJECT_0 && WaitForSingleObject(cycle.entered,0)==WAIT_OBJECT_0 && WaitForSingleObject(cycle.retired,0)==WAIT_OBJECT_0 &&
                cycle.copied==S_OK && result==cycle.address && *cycle.address==0x79,
                "allocation hooks release their registry lock before a CPU page fault waits for a recorder calling the paired free hook");
            CloseHandle(wakeup);CloseHandle(cycle.entered);CloseHandle(cycle.retired);
            if(release_title_gpu_resource(small_buffer,fence.Get(),fence->GetCompletedValue())!=S_OK)return 1;
        }
        // Two small GPU arguments occupy disjoint bytes on the same protected DDR page.
        // Record the writer first. Reading the second input via the guest mapping
        // would fault on the recording thread before it can submit the writer.
        {
            BYTE* page=region+32768;
            std::memset(page,0xcd,4096);
            constexpr UINT pattern=0x81623a7b;
            std::memcpy(page+256,&pattern,sizeof pattern);
            TitleGpuResource writer,reader;
            if(acquire_title_gpu_buffer(page+224,4,device.Get(),writer,D3D12_RESOURCE_FLAG_NONE,true)!=S_OK ||
               acquire_title_gpu_buffer(page+256,4,device.Get(),reader,D3D12_RESOURCE_FLAG_NONE,true)!=S_OK)return 1;
            const TitleGpuQueuedAccess writes[]{{&writer,true}};
            HANDLE completed=CreateEventW(nullptr,FALSE,FALSE,nullptr);
            if(!completed || reserve_title_gpu_access(writes,queued_owner,notify,completed,queued_lease)!=S_OK ||
               FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(),nullptr)) ||
               begin_title_gpu_buffer(writer,list.Get(),D3D12_RESOURCE_STATE_COPY_DEST,false,queue.Get())!=S_OK)return 1;
            MEMORY_BASIC_INFORMATION info{};
            check(VirtualQuery(page,&info,sizeof info) && info.Protect==PAGE_NOACCESS,
                "recording a queued GPU writer seals its entire page");
            if(begin_title_gpu_buffer(reader,list.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,true,queue.Get())!=S_OK)return 1;
            check(VirtualQuery(page,&info,sizeof info) && info.Protect==PAGE_NOACCESS,
                "a disjoint native read keeps the writer's CPU protection intact");
            list->CopyBufferRegion(writer.resource,0,reader.resource,0,4);
            if(end_title_gpu_buffer(reader,list.Get())!=S_OK || end_title_gpu_buffer(writer,list.Get())!=S_OK ||
               FAILED(list->Close()))return 1;
            TitleGpuResource* pair[]{&writer,&reader};
            std::shared_ptr<void> retained;
            if(prepare_title_gpu_submission(pair,retained)!=S_OK)return 1;
            queue->ExecuteCommandLists(1,lists);
            const auto signal=fence->GetCompletedValue()+1;
            ResetEvent(completed);
            if(FAILED(queue->Signal(fence.Get(),signal)) || publish_title_gpu_submission(retained,queue.Get(),fence.Get(),signal)!=S_OK ||
               FAILED(fence->SetEventOnCompletion(signal,completed)) || WaitForSingleObject(completed,3000)!=WAIT_OBJECT_0)return 1;
            queued_lease.reset();retained.reset();CloseHandle(completed);
            check(!std::memcmp(page+224,&pattern,4) && !std::memcmp(page+256,&pattern,4) &&
                page[223]==0xcd && page[228]==0xcd && page[255]==0xcd && page[260]==0xcd,
                "packed GPU arguments retain distinct data and adjacent guards through the real fence");
            if(release_title_gpu_resource(reader,fence.Get(),signal)!=S_OK ||
               release_title_gpu_resource(writer,fence.Get(),signal)!=S_OK)return 1;
        }
        *region=0x42;
        UINT64 uploaded=0;TitleGpuBufferToken token;
        if(FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(),nullptr)))return 1;
        check(begin_title_gpu_buffer(buf,list.Get(),D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,true,queue.Get(),true,&uploaded,&token)==S_OK &&
            uploaded==bytes && token.can_stay_open && token.unchanged(),
            "tracked read-only buffer returns a valid open-batch token after initial upload");
        if(end_title_gpu_buffer(buf,list.Get())!=S_OK || FAILED(list->Close()))return 1;
        std::shared_ptr<void> lease;
        TitleGpuResource* resources[]{&buf};
        if(prepare_title_gpu_submission(resources,lease)!=S_OK)return 1;
        queue->ExecuteCommandLists(1,lists);
        const UINT64 first_fence=fence->GetCompletedValue()+1;
        if(FAILED(queue->Signal(fence.Get(),first_fence)) || publish_title_gpu_submission(lease,queue.Get(),fence.Get(),first_fence)!=S_OK)return 1;
        // Wait for fence before reusing allocator.
        HANDLE done=CreateEventW(nullptr,FALSE,FALSE,nullptr);if(!done)return 1;
        const bool ok1=SUCCEEDED(fence->SetEventOnCompletion(first_fence,done)) && WaitForSingleObject(done,3000)==WAIT_OBJECT_0;
        if(!ok1){CloseHandle(done);return 1;}
        // Second clean begin: zero bytes uploaded, token stays unchanged.
        TitleGpuBufferToken token2;uploaded=UINT64_MAX;
        if(FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(),nullptr)))return 1;
        check(begin_title_gpu_buffer(buf,list.Get(),D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,true,queue.Get(),true,&uploaded,&token2)==S_OK &&
            uploaded==0 && token2.can_stay_open && token2.unchanged(),
            "clean read-only buffer skips dirty upload via O(1) generation fast path");
        // CPU write immediately invalidates the open token without taking any GPU lock.
        region[8192]=0x77;
        check(!token2.unchanged(),"CPU write fault immediately invalidates the open-buffer batch token");
        if(end_title_gpu_buffer(buf,list.Get())!=S_OK || FAILED(list->Close()))return 1;
        if(prepare_title_gpu_submission(resources,lease)!=S_OK)return 1;
        queue->ExecuteCommandLists(1,lists);
        const UINT64 second_fence=first_fence+1;
        if(FAILED(queue->Signal(fence.Get(),second_fence)) || publish_title_gpu_submission(lease,queue.Get(),fence.Get(),second_fence)!=S_OK)return 1;
        const bool ok2=SUCCEEDED(fence->SetEventOnCompletion(second_fence,done)) && WaitForSingleObject(done,3000)==WAIT_OBJECT_0;
        if(!ok2){CloseHandle(done);return 1;}
        // Next begin uploads only the single dirtied 4-KiB page (4096 bytes) and produces a fresh clean token.
        TitleGpuBufferToken token3;uploaded=0;
        if(FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(),nullptr)))return 1;
        check(begin_title_gpu_buffer(buf,list.Get(),D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,true,queue.Get(),true,&uploaded,&token3)==S_OK &&
            uploaded==4096 && token3.can_stay_open && token3.unchanged(),
            "re-opened buffer uploads only the dirty 4-KiB page and refreshes its clean token");
        // Kernel I/O preparation also invalidates the open token.
        check(prepare_title_cpu_access(region+4096,16,true)==S_OK && !token3.unchanged(),
            "prepare_title_cpu_access(write=true) invalidates the open-buffer batch token");
        if(end_title_gpu_buffer(buf,list.Get())!=S_OK || FAILED(list->Close()))return 1;
        if(prepare_title_gpu_submission(resources,lease)!=S_OK)return 1;
        queue->ExecuteCommandLists(1,lists);
        const UINT64 third_fence=second_fence+1;
        if(FAILED(queue->Signal(fence.Get(),third_fence)) || publish_title_gpu_submission(lease,queue.Get(),fence.Get(),third_fence)!=S_OK)return 1;
        const bool ok3=SUCCEEDED(fence->SetEventOnCompletion(third_fence,done)) && WaitForSingleObject(done,3000)==WAIT_OBJECT_0;
        CloseHandle(done);
        if(!ok3)return 1;
        lease.reset();
        check(release_title_gpu_resource(buf,fence.Get(),third_fence)==S_OK && virtual_free(region,0,MEM_RELEASE),
            "open-buffer token fixture releases cleanly");
        // Lazy ESRAM alias remap: mapping another virtual alias to the same physical ESRAM page
        // keeps the tracked resident texture alive and seals the new alias against CPU access.
        {
            auto* esram_a=static_cast<BYTE*>(virtual_allocate(nullptr,65536,0x30002000,PAGE_READWRITE));
            auto* esram_b=static_cast<BYTE*>(virtual_allocate(nullptr,65536,0x30002000,PAGE_READWRITE));
            const UINT phys_page=10;
            if(!esram_a || !esram_b || map_title_esram(1,esram_a,1,&phys_page)!=S_OK)return 1;
            std::memset(esram_a,0x22,65536);
            LinearTextureFixture tex_fix{};
            TitleTextureLayout tex_layout;
            tex_layout.resource_desc.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            tex_layout.resource_desc.Width=8;tex_layout.resource_desc.Height=4;
            tex_layout.resource_desc.DepthOrArraySize=1;tex_layout.resource_desc.MipLevels=1;
            tex_layout.resource_desc.Format=DXGI_FORMAT_R8G8B8A8_UNORM;tex_layout.resource_desc.SampleDesc.Count=1;
            tex_layout.resource_desc.Flags=D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
            tex_layout.bytes=128;tex_layout.alignment=256;tex_layout.demand_coherence=true;
            tex_layout.context=std::shared_ptr<void>(&tex_fix,[](void*){});
            tex_layout.copy=&linear_texture_copy;
            TitleGpuResource esram_tex;
            if(acquire_title_gpu_texture(esram_a,tex_layout,device.Get(),esram_tex)!=S_OK)return 1;
            D3D12_HEAP_PROPERTIES up_heap{};up_heap.Type=D3D12_HEAP_TYPE_UPLOAD;
            D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};UINT64 fp_bytes=0;
            device->GetCopyableFootprints(&tex_layout.resource_desc,0,1,0,&fp,nullptr,nullptr,&fp_bytes);
            D3D12_RESOURCE_DESC up_desc{};up_desc.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;up_desc.Width=fp_bytes;
            up_desc.Height=1;up_desc.DepthOrArraySize=1;up_desc.MipLevels=1;up_desc.SampleDesc.Count=1;up_desc.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            ComPtr<ID3D12Resource> tex_up;
            if(FAILED(device->CreateCommittedResource(&up_heap,D3D12_HEAP_FLAG_NONE,&up_desc,D3D12_RESOURCE_STATE_GENERIC_READ,nullptr,IID_PPV_ARGS(&tex_up))))return 1;
            void* up_ptr=nullptr;if(FAILED(tex_up->Map(0,nullptr,&up_ptr)))return 1;
            std::memset(up_ptr,0xcd,SIZE_T(fp_bytes));tex_up->Unmap(0,nullptr);
            if(FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(),nullptr)))return 1;
            check(begin_title_gpu_texture(esram_tex,list.Get(),D3D12_RESOURCE_STATE_COPY_DEST,false,nullptr,false)==S_OK,
                "tracked ESRAM texture begins GPU write");
            D3D12_TEXTURE_COPY_LOCATION src_loc{},dst_loc{};
            src_loc.pResource=tex_up.Get();src_loc.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;src_loc.PlacedFootprint=fp;
            dst_loc.pResource=esram_tex.resource;dst_loc.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            list->CopyTextureRegion(&dst_loc,0,0,0,&src_loc,nullptr);
            if(end_title_gpu_texture(esram_tex,list.Get())!=S_OK || FAILED(list->Close()))return 1;
            std::shared_ptr<void> tex_lease;
            TitleGpuResource* tex_res[]{&esram_tex};
            check(prepare_title_gpu_submission(tex_res,tex_lease)==S_OK,"tracked ESRAM texture prepares async submission");
            ComPtr<ID3D12Fence> alias_gate;
            if(FAILED(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&alias_gate))) ||
                FAILED(queue->Wait(alias_gate.Get(),1)))return 1;
            queue->ExecuteCommandLists(1,lists);
            const UINT64 tf=fence->GetCompletedValue()+1;
            check(SUCCEEDED(queue->Signal(fence.Get(),tf)) && publish_title_gpu_submission(tex_lease,queue.Get(),fence.Get(),tf)==S_OK,
                "tracked ESRAM texture publishes async submission");
            const auto noaccess=[](void* p) { MEMORY_BASIC_INFORMATION m{};return VirtualQuery(p,&m,sizeof m) && m.Protect==PAGE_NOACCESS; };
            const auto pending_alias=map_title_esram(1,esram_b,1,&phys_page);
            const bool still_pending=fence->GetCompletedValue()<tf;
            if(FAILED(alias_gate->Signal(1)))return 1;
            check(pending_alias==S_OK && still_pending && noaccess(esram_a) && noaccess(esram_b),
                "mapping an external alias preserves in-flight GPU work without waiting for its fence");
            HANDLE ev=CreateEventW(nullptr,FALSE,FALSE,nullptr);if(!ev)return 1;
            const bool tok=SUCCEEDED(fence->SetEventOnCompletion(tf,ev)) && WaitForSingleObject(ev,3000)==WAIT_OBJECT_0;
            CloseHandle(ev);if(!tok)return 1;
            tex_lease.reset();
            check(noaccess(esram_a),
                "tracked ESRAM texture is sealed PAGE_NOACCESS before alias remap");
            UINT dma_consumed=0;
            check(try_fill_title_gpu_texture({reinterpret_cast<UINT*>(esram_a),32,0},{},dma_consumed)==S_FALSE && !dma_consumed && noaccess(esram_a),
                "a full DMA fill keeps ESRAM on the physical alias path");
            // Map a second virtual range to the same physical ESRAM page; esram_tex must stay resident & sealed.
            check(map_title_esram(1,esram_b,1,&phys_page)==S_OK && noaccess(esram_a) && noaccess(esram_b),
                "ESRAM alias-only remap preserves residency and PAGE_NOACCESS seal on unaffected virtual range");
            const UINT other_page=11;
            check(map_title_esram(1,esram_b,1,&other_page)==S_OK && noaccess(esram_a) && !noaccess(esram_b),
                "remapping an external alias away preserves the original GPU image and removes its old watch");
            check(map_title_esram(1,esram_b,1,&phys_page)==S_OK && noaccess(esram_a) && noaccess(esram_b),
                "remapping an external alias back reseals its newly mapped pages");
            check(tex_fix.publications==0,"alias remaps do not publish the unchanged native image to CPU memory");
            if(FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(),nullptr)) ||
                begin_title_gpu_texture(esram_tex,list.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,false,nullptr,true,queue.Get())!=S_OK)return 1;
            check(prepare_title_cpu_access(esram_b,1,false)==E_PENDING && tex_fix.publications==0,
                "an active GPU reader does not expose stale canonical pixels from a preceding GPU writer");
            if(end_title_gpu_texture(esram_tex,list.Get())!=S_OK || FAILED(list->Close()))return 1;
            queue->ExecuteCommandLists(1,lists);
            HANDLE prior_read=CreateEventW(nullptr,FALSE,FALSE,nullptr);if(!prior_read)return 1;
            const bool prior_done=SUCCEEDED(queue->Signal(fence.Get(),tf+1)) &&
                SUCCEEDED(fence->SetEventOnCompletion(tf+1,prior_read)) && WaitForSingleObject(prior_read,3000)==WAIT_OBJECT_0;
            CloseHandle(prior_read);
            if(!prior_done || complete_title_gpu_resource(esram_tex,fence.Get(),tf+1)!=S_OK)return 1;
            // Reading the newly mapped alias must fault through VEH, flush esram_tex, and observe 0xcd.
            BYTE observed=0;
            check(copy_title_cpu_memory(&observed,esram_b,1)==S_OK && observed==0xcd && !noaccess(esram_a),
                "CPU read on newly mapped ESRAM alias traps via VEH and observes GPU-written pixels");
            esram_b[0]=0x7a;
            const auto uploads=tex_fix.uploads;
            if(FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(),nullptr)))return 1;
            check(begin_title_gpu_texture(esram_tex,list.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,false,nullptr,true)==S_OK &&
                tex_fix.uploads==uploads+1 && esram_a[0]==0x7a,
                "CPU write through a newly mapped alias invalidates the native image for its next GPU read");
            if(end_title_gpu_texture(esram_tex,list.Get())!=S_OK || FAILED(list->Close()))return 1;
            queue->ExecuteCommandLists(1,lists);
            const UINT64 rf=tf+2;
            HANDLE done=CreateEventW(nullptr,FALSE,FALSE,nullptr);if(!done)return 1;
            const bool read_done=SUCCEEDED(queue->Signal(fence.Get(),rf)) &&
                SUCCEEDED(fence->SetEventOnCompletion(rf,done)) && WaitForSingleObject(done,3000)==WAIT_OBJECT_0;
            CloseHandle(done);if(!read_done)return 1;
            check(complete_title_gpu_resource(esram_tex,fence.Get(),rf)==S_OK,"aliased CPU update completes on the real GPU fence");
            ComPtr<ID3D12Fence> read_gate,read_fence;
            if(FAILED(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&read_gate))) ||
                FAILED(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&read_fence))) ||
                FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(),nullptr)))return 1;
            if(begin_title_gpu_texture(esram_tex,list.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,false,nullptr,true,queue.Get())!=S_OK ||
                end_title_gpu_texture(esram_tex,list.Get())!=S_OK || FAILED(list->Close()))return 1;
            std::shared_ptr<void> read_lease;
            if(prepare_title_gpu_submission(tex_res,read_lease)!=S_OK || FAILED(queue->Wait(read_gate.Get(),1)))return 1;
            queue->ExecuteCommandLists(1,lists);
            if(FAILED(queue->Signal(read_fence.Get(),1)) || publish_title_gpu_submission(read_lease,queue.Get(),read_fence.Get(),1)!=S_OK)return 1;
            void* current_cpu=nullptr;
            const auto read_map=map_title_gpu_resource(esram_tex,&current_cpu,false,false);
            const bool current_pixels=read_map==S_OK && current_cpu==esram_a && *static_cast<BYTE*>(current_cpu)==0x7a;
            if(read_map==S_OK && unmap_title_gpu_resource(esram_tex)!=S_OK)return 1;
            void* blocked_write=nullptr;
            const auto write_map=map_title_gpu_resource(esram_tex,&blocked_write,false,true);
            if(write_map==S_OK && unmap_title_gpu_resource(esram_tex)!=S_OK)return 1;
            check(current_pixels && read_fence->GetCompletedValue()==0,
                "CPU read maps current canonical texture pixels without waiting for an in-flight GPU reader");
            check(write_map==E_PENDING && !blocked_write && release_title_gpu_resource(esram_tex,read_fence.Get(),1)==E_PENDING,
                "CPU writes and resource retirement still require the in-flight read fence");
            if(FAILED(read_gate->Signal(1)))return 1;
            HANDLE read_event=CreateEventW(nullptr,FALSE,FALSE,nullptr);if(!read_event)return 1;
            const bool read_retired=SUCCEEDED(read_fence->SetEventOnCompletion(1,read_event)) && WaitForSingleObject(read_event,3000)==WAIT_OBJECT_0;
            CloseHandle(read_event);if(!read_retired)return 1;
            read_lease.reset();
            check(release_title_gpu_resource(esram_tex,read_fence.Get(),1)==S_OK &&
                map_title_esram(1,esram_b,1,nullptr)==S_OK && map_title_esram(1,esram_a,1,nullptr)==S_OK &&
                virtual_free(esram_b,0,MEM_RELEASE) && virtual_free(esram_a,0,MEM_RELEASE),
                "ESRAM alias-only remap fixture releases cleanly");
        }
    }
    return failures ? 1 : 0;
}
