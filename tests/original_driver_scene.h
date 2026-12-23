// SPDX-License-Identifier: BSD-3-Clause
// A small scene drawn through a title package's own d3d11_x.dll and umd.dll (device revision 6.2.11295).
#pragma once
#include "../include/xboxone_native/era_loader.h"
#include "../src/era/loader/title_modules.h"
#include "../src/era/memory/era_memory.h"
#include "../src/graphics/device/native_device.h"
#include "../src/graphics/original/command_processor.h"
#include "../src/graphics/original/driver_host.h"

#include <d3d11.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <cstring>
#include <utility>
#include <vector>

namespace original_driver_scene {
template <class R = void, class... A> R method(void* object, unsigned slot, A... a) { return reinterpret_cast<R(*)(void*, A...)>((*static_cast<void***>(object))[slot])(object, a...); }
struct BufferDesc { D3D11_BUFFER_DESC d; UINT64 x; };
struct TextureDesc { D3D11_TEXTURE2D_DESC d; UINT x[2]; };

template <class Check> void run(const Check& check) {
    using namespace xboxone::era;
    namespace original = graphics::original;
    const auto create = reinterpret_cast<HRESULT(WINAPI*)(void*, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL*, UINT, UINT, void**, D3D_FEATURE_LEVEL*, void**)>(
        resolve_title_import({"d3d11_x.dll", "D3D11CreateDevice", 0}));
    check(create && initialize_title_modules(), "the package's own graphics libraries are mapped and started");
    if (!create) return;
    void *device = nullptr, *context = nullptr;
    check(SUCCEEDED(create(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, 0x1000b, &device, nullptr, &context)) && device && context, "the original driver creates its device");
    if (!device || !context) return;

    static const char source[] = R"(cbuffer A:register(b0){float4 place;float4 tint;};Texture2D t:register(t0);SamplerState s:register(s0);
        Texture2D c0:register(t3);Texture2D c1:register(t6);Texture2D c2:register(t9);Texture2D c3:register(t12);Texture2D c4:register(t15);Texture2D c5:register(t18);
        Texture2D c6:register(t21);Texture2D c7:register(t24);Texture2D c8:register(t27);Texture2D c9:register(t30);Texture1D row:register(t33);cbuffer B:register(b5){float4 unused_place;float4 tint_too;};
        struct V{float4 p:SV_Position;float2 u:TEXCOORD;};
        V vs(float2 p:POSITION,float2 u:TEXCOORD){V o;o.p=float4(p*place.xy+place.zw,0.5,1);o.u=u;return o;}
        float4 ps(V v):SV_Target{float4 c=t.Sample(s,v.u); // slots far apart: the driver names each group of them on its own
            c=min(c,min(c0.Sample(s,v.u),c1.Sample(s,v.u)));c=min(c,min(c2.Sample(s,v.u),c3.Sample(s,v.u)));c=min(c,min(c4.Sample(s,v.u),c5.Sample(s,v.u)));
            c=min(c,min(c6.Sample(s,v.u),c7.Sample(s,v.u)));c=min(c,min(c8.Sample(s,v.u),c9.Sample(s,v.u)));return c*min(tint,tint_too)*row.Sample(s,v.u.x);})";
    ID3DBlob *vs = nullptr, *ps = nullptr;
    const auto compile = reinterpret_cast<decltype(&D3DCompile)>(GetProcAddress(LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32), "D3DCompile"));
    compile(source, sizeof source - 1, nullptr, nullptr, nullptr, "vs", "vs_5_0", 0, 0, &vs, nullptr);
    compile(source, sizeof source - 1, nullptr, nullptr, nullptr, "ps", "ps_5_0", 0, 0, &ps, nullptr);
    void *vertex = nullptr, *pixel = nullptr, *layout = nullptr, *corners = nullptr, *indices = nullptr, *constants[2]{}, *fixed[2]{}, *target = nullptr, *target_view = nullptr, *image = nullptr, *image_view = nullptr, *point = nullptr, *line = nullptr, *line_view = nullptr;
    bool made = SUCCEEDED(method<HRESULT>(device, 12, vs->GetBufferPointer(), vs->GetBufferSize(), static_cast<void*>(nullptr), &vertex)) &&
                SUCCEEDED(method<HRESULT>(device, 15, ps->GetBufferPointer(), ps->GetBufferSize(), static_cast<void*>(nullptr), &pixel));
    const D3D11_INPUT_ELEMENT_DESC elements[]{{"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0}, {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0}};
    made = made && SUCCEEDED(method<HRESULT>(device, 11, elements, 2u, vs->GetBufferPointer(), vs->GetBufferSize(), &layout));
    static const float corner_data[]{0, 0, 0, 0, 1, 0, 1, 0, 0, 1, 0, 1, 1, 1, 1, 1};
    static const UINT16 index_data[]{0, 1, 2, 2, 1, 3};
    D3D11_SUBRESOURCE_DATA init{corner_data, 0, 0};
    BufferDesc b{{sizeof corner_data, D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER, 0, 0, 0}, 0};
    made = made && SUCCEEDED(method<HRESULT>(device, 3, &b, &init, &corners));
    init.pSysMem = index_data; b.d.ByteWidth = sizeof index_data; b.d.BindFlags = D3D11_BIND_INDEX_BUFFER;
    made = made && SUCCEEDED(method<HRESULT>(device, 3, &b, &init, &indices));
    b.d = {32, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
    for (auto& c : constants) made = made && SUCCEEDED(method<HRESULT>(device, 3, &b, static_cast<void*>(nullptr), &c));
    // Two quads of 80x80 pixels: the picture as it is at (10,10), and at half strength at (110,10).
    static const float quads[2][8]{{0.8f, -1.6f, -0.9f, 0.8f, 1, 1, 1, 1}, {0.8f, -1.6f, 0.1f, 0.8f, 0.5f, 0.5f, 0.5f, 1}};
    b.d = {32, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0}; // the driver finishes no bundle that uses dynamic ones
    for (int i = 0; i < 2; ++i) { init = {quads[i], 0, 0}; made = made && SUCCEEDED(method<HRESULT>(device, 3, &b, &init, &fixed[i])); }
    static UINT texels[16 * 16];
    for (UINT y = 0; y < 16; ++y) for (UINT x = 0; x < 16; ++x) texels[y * 16 + x] = 0xFF000000 | (x * 16) | (y * 16) << 8 | 0x800000;
    init = {texels, 64, 0};
    TextureDesc t{{16, 16, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0}, {}};
    made = made && SUCCEEDED(method<HRESULT>(device, 5, &t, &init, &image)) && SUCCEEDED(method<HRESULT>(device, 7, image, static_cast<void*>(nullptr), &image_view));
    t.d.Width = 200; t.d.Height = 100; t.d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    made = made && SUCCEEDED(method<HRESULT>(device, 5, &t, static_cast<void*>(nullptr), &target)) && SUCCEEDED(method<HRESULT>(device, 9, target, static_cast<void*>(nullptr), &target_view));
    static UINT whites[64];
    std::memset(whites, 0xFF, sizeof whites);
    init = {whites, sizeof whites, 0};
    struct { D3D11_TEXTURE1D_DESC d; UINT x[2]; } one{{64, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0}, {}};
    made = made && SUCCEEDED(method<HRESULT>(device, 4, &one, &init, &line)) && SUCCEEDED(method<HRESULT>(device, 7, line, static_cast<void*>(nullptr), &line_view));
    D3D11_SAMPLER_DESC sampler{D3D11_FILTER_MIN_MAG_MIP_POINT, D3D11_TEXTURE_ADDRESS_CLAMP, D3D11_TEXTURE_ADDRESS_CLAMP, D3D11_TEXTURE_ADDRESS_CLAMP, 0, 1, D3D11_COMPARISON_NEVER, {}, 0, D3D11_FLOAT32_MAX};
    made = made && SUCCEEDED(method<HRESULT>(device, 23, &sampler, &point));
    check(made, "it creates shaders, buffers and textures");
    if (!made) return;

    const float background[]{0.25f, 0.5f, 0.75f, 1};
    const D3D11_VIEWPORT view{0, 0, 200, 100, 0, 1};
    const UINT stride = 16, offset = 0;
    const auto draw = [&](void* on, bool bundle) { // a bundle draws to the targets of the context that runs it, and may take slots from it
        if (!bundle) {
            method(on, 33, 1u, &target_view, static_cast<void*>(nullptr));
            method(on, 44, 1u, &view);
            method(on, 50, target_view, background);
        }
        method(on, 18, layout); method(on, 19, 0u, 1u, &corners, &stride, &offset); method(on, 20, 0u, indices, 0u); // 0: 16-bit indices
        *reinterpret_cast<UINT64*>(static_cast<char*>(on) + 0x170) = 0x000009ffc0009e00ull; // triangle list, written inline by titles
        method(on, 12, vertex); method(on, 10, pixel); for (UINT slot = 0; slot <= 30; slot += 3) if (!bundle || slot != 30) method(on, 9, slot, 1u, &image_view);
        if (bundle) method(on, 157, 4u, 30u, 4u, 30u); // the pixel stage, t30
        method(on, 9, 33u, 1u, &line_view);
        method(on, 11, 0u, 1u, &point);
        for (int i = 0; i < 2; ++i) {
            void* const values = bundle ? fixed[i] : constants[i];
            D3D11_MAPPED_SUBRESOURCE map{};
            if (!bundle) {
                if (FAILED(method<HRESULT>(on, 15, values, 0u, D3D11_MAP_WRITE_DISCARD, 0u, &map)) || !map.pData) { check(false, "constants are writable"); return false; }
                std::memcpy(map.pData, quads[i], sizeof quads[i]);
                method(on, 16, values, 0u);
            }
            method(on, 8, 0u, 1u, &values); method(on, 17, 0u, 1u, &values); method(on, 17, 5u, 1u, &values);
            method(on, 13, UINT64{6} << 32, 0);
        }
        return true;
    };
    const auto verify = [&](const char* what) {
        const UINT64 address = (static_cast<UINT64>(reinterpret_cast<const UINT*>(static_cast<char*>(target_view) + 0x60)[0])) << 8; // the view's CB_COLOR0_BASE
        std::vector<std::uint8_t> pixels;
        original::Word row = 0;
        const bool read = original::read_target(address, pixels, row);
        check(read && row == 800 && pixels.size() == 80000, what);
        if (!read) return;
        const auto at = [&](UINT x, UINT y) { UINT out; std::memcpy(&out, pixels.data() + y * row + x * 4, 4); return out; };
        const auto near_color = [&](UINT x, UINT y, UINT wanted) {
            const UINT got = at(x, y);
            for (int i = 0; i < 4; ++i) if (std::abs(int(got >> i * 8 & 255) - int(wanted >> i * 8 & 255)) > 1) { std::printf("  pixel %u,%u is %08X, not %08X\n", x, y, got, wanted); return false; }
            return true;
        };
        check(near_color(2, 2, 0xFFBF8040) && near_color(100, 50, 0xFFBF8040) && near_color(197, 97, 0xFFBF8040), "the clear color stays around the picture");
        bool same = true;
        for (UINT y = 0; y < 16; ++y) for (UINT x = 0; x < 16; ++x) {
            const UINT texel = texels[y * 16 + x];
            same = same && near_color(10 + x * 5 + 2, 10 + y * 5 + 2, texel) && near_color(110 + x * 5 + 2, 10 + y * 5 + 2, 0xFF000000 | (texel >> 1 & 0x7F7F7F));
        }
        check(same, "every texel lands where Direct3D puts it, with each draw's own constants");
    };
    if (!draw(context, false)) return;
    method(context, 111);
    original::wait_idle();
    verify("the target the commands named was drawn");

    for (const UINT kind : {0x60000u, 0xA0000u}) { // the two kinds of bundle: replayed by the driver, or run by the GPU as they are
        void *recording = nullptr, *list = nullptr;
        method(context, 33, 1u, &target_view, static_cast<void*>(nullptr));
        method(context, 44, 1u, &view);
        method(context, 50, target_view, background);
        check(SUCCEEDED(method<HRESULT>(device, 27, kind, &recording)) && recording, "the driver records commands for later");
        if (!recording || !draw(recording, true)) return;
        check(SUCCEEDED(method<HRESULT>(recording, 114, 0, &list)) && list, "a recording is finished");
        if (!list) return;
        method(context, 58, list, 1);
        method(context, 111);
        original::wait_idle();
        verify("a recorded list draws to the same target");
    }

    // The console names a level of a texture by its own address when it draws to it, and by the first level's when it
    // samples it. The picture goes to the second level of a texture twice the size, and from there to the target.
    void *levels = nullptr, *level_target = nullptr, *levels_view = nullptr, *whole = nullptr;
    t.d.Width = 400; t.d.Height = 200; t.d.MipLevels = 2;
    const D3D11_RENDER_TARGET_VIEW_DESC second{.Format = t.d.Format, .ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D, .Texture2D = {1}};
    static const float everywhere[]{2, -2, -1, 1, 1, 1, 1, 1};
    b.d = {32, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    init = {everywhere, 0, 0};
    made = SUCCEEDED(method<HRESULT>(device, 3, &b, &init, &whole)) && SUCCEEDED(method<HRESULT>(device, 5, &t, static_cast<void*>(nullptr), &levels)) &&
           SUCCEEDED(method<HRESULT>(device, 9, levels, &second, &level_target)) && SUCCEEDED(method<HRESULT>(device, 7, levels, static_cast<void*>(nullptr), &levels_view));
    check(made, "it creates a texture with levels");
    if (!made) return;
    void* const nothing = nullptr;
    for (int round = 0; round < 2; ++round) { // the second time the texture is known
        method(context, 50, target_view, quads[1]);
        std::swap(target_view, level_target);
        const bool drawn = draw(context, false);
        std::swap(target_view, level_target);
        if (!drawn) return;
        method(context, 33, 1u, &target_view, nothing);
        for (UINT slot = 0; slot <= 30; slot += 3) method(context, 9, slot, 1u, &levels_view);
        method(context, 8, 0u, 1u, &whole); method(context, 17, 0u, 1u, &whole); method(context, 17, 5u, 1u, &whole);
        method(context, 13, UINT64{6} << 32, 0);
        for (UINT slot = 0; slot <= 30; slot += 3) method(context, 9, slot, 1u, &nothing);
        method(context, 111);
        original::wait_idle();
        verify("a level drawn by its own address is part of its texture");
    }
    check(!original::failed(), "no command was left out");
}

// Memory the title fills, gives back and takes again at one address while the renderer knows it.
template <class Check> void memory(const Check& check) {
    using namespace xboxone::era;
    namespace original = graphics::original;
    constexpr SIZE_T block = 65536, bytes = 4 * block, pieces = 16;
    constexpr DWORD graphics_memory = 0x10000000 | MEM_LARGE_PAGES;
    const auto allocate = reinterpret_cast<decltype(&VirtualAlloc)>(resolve_kernelx({"kernelx.dll", "VirtualAlloc", 0}));
    const auto release = reinterpret_cast<decltype(&VirtualFree)>(resolve_kernelx({"kernelx.dll", "VirtualFree", 0}));
    auto* const at = allocate ? static_cast<std::uint8_t*>(allocate(nullptr, pieces * block, graphics_memory | MEM_RESERVE, PAGE_READWRITE)) : nullptr;
    check(at && release, "graphics memory is reserved");
    if (!at || !release) return;
    for (std::uint8_t round = 1; round <= 3; ++round) {
        if (!allocate(at, bytes, graphics_memory | MEM_COMMIT, PAGE_READWRITE)) { check(false, "graphics memory is given at the same address again"); return; }
        std::memset(at, round, bytes);
        const auto from = reinterpret_cast<std::uintptr_t>(at), to = from + 3 * block;
        const std::array<original::Word, 7> copy{0xC0055000, 0, original::Word(from), original::Word(from >> 32), original::Word(to), original::Word(to >> 32), block};
        std::memset(at + 3 * block, 0, block);
        original::submit({reinterpret_cast<std::uintptr_t>(copy.data()), original::Word(copy.size())}, {});
        original::wait_idle();
        check(at[3 * block] == round && at[4 * block - 1] == round, "the GPU reads and writes the title's own memory");
        check(release(at, bytes, MEM_DECOMMIT), "memory the GPU used is given back");
    }
    // The same request again and again, as titles make it every frame: new memory each time, to the title and to the GPU.
    std::uint8_t* before = nullptr;
    for (std::uint8_t round = 1; round <= 4; ++round) {
        auto* const piece = static_cast<std::uint8_t*>(allocate(nullptr, 2 * block, graphics_memory | MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        if (!piece) { check(false, "a piece of graphics memory is given"); return; }
        check(std::all_of(piece, piece + 2 * block, [](std::uint8_t b) { return !b; }), "memory given again is zero");
        check(!before || piece == before, "what the GPU has open is used again");
        before = piece;
        std::memset(piece, round, block);
        const auto from = reinterpret_cast<std::uintptr_t>(piece), to = from + block;
        const std::array<original::Word, 7> copy{0xC0055000, 0, original::Word(from), original::Word(from >> 32), original::Word(to), original::Word(to >> 32), block};
        original::submit({reinterpret_cast<std::uintptr_t>(copy.data()), original::Word(copy.size())}, {});
        original::wait_idle();
        check(piece[block] == round && piece[2 * block - 1] == round, "the GPU reads what was written last");
        check(release(piece, 0, MEM_RELEASE), "it is given back");
    }
    auto* const part = static_cast<std::uint8_t*>(allocate(nullptr, 2 * block, graphics_memory | MEM_RESERVE, PAGE_READWRITE));
    check(part && allocate(part + block, block, graphics_memory | MEM_COMMIT, PAGE_READWRITE) && !part[block] && !part[2 * block - 1], "only a part of it is asked for again");
    MEMORY_BASIC_INFORMATION rest{};
    check(part && VirtualQuery(part, &rest, sizeof rest) && rest.State == MEM_RESERVE, "the rest of it is not there");
    check(part && release(part, 0, MEM_RELEASE), "that is given back too");
    // Opened for the GPU ahead of use and given back at once, while the GPU works on something else.
    Microsoft::WRL::ComPtr<ID3D12Device> device; // the one of the renderer: Direct3D 12 has one for each GPU
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator;
    std::array<Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList>, pieces> lists;
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, 2> large;
    const D3D12_COMMAND_QUEUE_DESC direct{};
    const D3D12_HEAP_PROPERTIES local{D3D12_HEAP_TYPE_DEFAULT};
    const D3D12_RESOURCE_DESC buffer{D3D12_RESOURCE_DIMENSION_BUFFER, 0, UINT64{256} << 20, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    bool ready = SUCCEEDED(graphics::create_native_device(&device)) && SUCCEEDED(device->CreateCommandQueue(&direct, IID_PPV_ARGS(&queue))) &&
        SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) && SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
    for (auto& each : large) ready = ready && SUCCEEDED(device->CreateCommittedResource(&local, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&each)));
    for (auto& list : lists) {
        ready = ready && SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));
        for (int i = 0; ready && i < 32; ++i) list->CopyBufferRegion(large[0].Get(), 0, large[1].Get(), 0, buffer.Width);
        ready = ready && SUCCEEDED(list->Close());
    }
    check(ready, "work for the GPU is prepared");
    if (!ready) return;
    bool given = true;
    UINT64 sent = 0;
    for (SIZE_T i = 0; i < pieces; ++i) {
        ID3D12CommandList* const work[]{lists[i].Get()};
        queue->ExecuteCommandLists(1, work);
        queue->Signal(fence.Get(), ++sent);
        auto piece = reinterpret_cast<std::uintptr_t>(at + i * block);
        given = given && allocate(at + i * block, block, graphics_memory | MEM_COMMIT, PAGE_READWRITE) && prepare_title_memory_buffer(piece, device.Get(), 0) && release(at + i * block, block, MEM_DECOMMIT);
    }
    check(given, "memory the GPU could have used is given back while it works");
    fence->SetEventOnCompletion(sent, nullptr);
    original::wait_idle();
    check(release(at, 0, MEM_RELEASE) && !original::failed(), "the reservation is given back");
}
} // namespace original_driver_scene
