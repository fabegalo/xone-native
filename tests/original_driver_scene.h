// SPDX-License-Identifier: BSD-3-Clause
// A small scene drawn through a title package's own d3d11_x.dll and umd.dll (device revision 6.2.11295).
#pragma once
#include "../include/xboxone_native/era_loader.h"
#include "../src/era/loader/title_modules.h"
#include "../src/era/memory/era_memory.h"
#include "../src/graphics/xg/layout.h"
#include "../src/graphics/device/native_device.h"
#include "../src/graphics/original/command_processor.h"
#include "../src/graphics/original/driver_host.h"

#include <d3d11.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <thread>
#include <utility>
#include <vector>

namespace original_driver_scene {
template <class R = void, class... A> R method(void* object, unsigned slot, A... a) { return reinterpret_cast<R(*)(void*, A...)>((*static_cast<void***>(object))[slot])(object, a...); }
inline void primitive(void* context, UINT type) { // titles write it inline, with a note that it changed
    *reinterpret_cast<UINT64*>(static_cast<char*>(context) + 0x170) = UINT64{type} << 32 | 0xC0009E00;
    *reinterpret_cast<UINT*>(static_cast<char*>(context) + 0x168) |= 0x46;
}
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
    void* depth_view = nullptr;
    const auto draw = [&](void* on, bool bundle) { // a bundle draws to the targets of the context that runs it, and may take slots from it
        if (!bundle) {
            method(on, 33, 1u, &target_view, depth_view);
            if (depth_view) method(on, 53, depth_view, UINT{D3D11_CLEAR_DEPTH}, 1.0f, UINT8{0});
            method(on, 44, 1u, &view);
            method(on, 50, target_view, background);
        }
        method(on, 18, layout); method(on, 19, 0u, 1u, &corners, &stride, &offset); method(on, 20, 0u, indices, 0u); // 0: 16-bit indices
        primitive(on, 0x9FF); // triangle list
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
    // The same picture as patches: the hull program reads how finely to divide them, the domain program where they go.
    static const char patches[] = R"(cbuffer A:register(b0){float4 place;float4 tint;};struct C{float2 p:POSITION;float2 u:TEXCOORD;};struct V{float4 p:SV_Position;float2 u:TEXCOORD;};
        struct F{float e[4]:SV_TessFactor;float i[2]:SV_InsideTessFactor;};
        C vs(float2 p:POSITION,float2 u:TEXCOORD){C o;o.p=p;o.u=u;return o;}
        F fs(InputPatch<C,4> c){F f;f.e[0]=f.e[1]=f.e[2]=f.e[3]=f.i[0]=f.i[1]=5*tint.w;return f;}
        [domain("quad")][partitioning("integer")][outputtopology("triangle_cw")][outputcontrolpoints(4)][patchconstantfunc("fs")]C hs(InputPatch<C,4> c,uint i:SV_OutputControlPointID){return c[i];}
        [domain("quad")]V ds(F f,float2 w:SV_DomainLocation,const OutputPatch<C,4> c){V o;float2 p=lerp(lerp(c[0].p,c[1].p,w.x),lerp(c[2].p,c[3].p,w.x),w.y);
            o.u=lerp(lerp(c[0].u,c[1].u,w.x),lerp(c[2].u,c[3].u,w.x),w.y);o.p=float4(p*place.xy+place.zw,0.5,1);return o;})";
    void *local = nullptr, *hull = nullptr, *domain = nullptr, *local_layout = nullptr, *four = nullptr;
    ID3DBlob *local_code = nullptr, *hull_code = nullptr, *domain_code = nullptr;
    compile(patches, sizeof patches - 1, nullptr, nullptr, nullptr, "vs", "vs_5_0", 0, 0, &local_code, nullptr);
    compile(patches, sizeof patches - 1, nullptr, nullptr, nullptr, "hs", "hs_5_0", 0, 0, &hull_code, nullptr);
    compile(patches, sizeof patches - 1, nullptr, nullptr, nullptr, "ds", "ds_5_0", 0, 0, &domain_code, nullptr);
    static const UINT16 in_order[]{0, 1, 2, 3};
    b.d = {sizeof in_order, D3D11_USAGE_DEFAULT, D3D11_BIND_INDEX_BUFFER, 0, 0, 0};
    init = {in_order, 0, 0};
    made = local_code && hull_code && domain_code && SUCCEEDED(method<HRESULT>(device, 3, &b, &init, &four)) &&
        SUCCEEDED(method<HRESULT>(device, 12, local_code->GetBufferPointer(), local_code->GetBufferSize(), static_cast<void*>(nullptr), &local)) &&
        SUCCEEDED(method<HRESULT>(device, 16, hull_code->GetBufferPointer(), hull_code->GetBufferSize(), static_cast<void*>(nullptr), &hull)) &&
        SUCCEEDED(method<HRESULT>(device, 17, domain_code->GetBufferPointer(), domain_code->GetBufferSize(), static_cast<void*>(nullptr), &domain)) &&
        SUCCEEDED(method<HRESULT>(device, 11, elements, 2u, local_code->GetBufferPointer(), local_code->GetBufferSize(), &local_layout));
    check(made, "it creates the programs of patches");
    if (!made) return;
    if (!draw(context, false)) return; // leaves the pixel program and its textures bound
    method(context, 50, target_view, background);
    method(context, 18, local_layout); method(context, 20, 0u, four, 0u);
    method(context, 12, local); method(context, 60, hull); method(context, 64, domain);
    primitive(context, 0x0040133F); // patches of four corners
    for (int i = 0; i < 2; ++i) {
        method(context, 62, 0u, 1u, &fixed[i]); method(context, 66, 0u, 1u, &fixed[i]); method(context, 17, 0u, 1u, &fixed[i]); method(context, 17, 5u, 1u, &fixed[i]);
        method(context, 13, UINT64{4} << 32, 0);
    }
    method(context, 60, nothing); method(context, 64, nothing);
    method(context, 111);
    original::wait_idle();
    verify("patches are divided and drawn");

    // The title reads what was drawn from a texture for the processor, as soon as the driver says it is there.
    void* readable = nullptr;
    TextureDesc for_reading{{200, 100, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0}, {}};
    check(SUCCEEDED(method<HRESULT>(device, 5, &for_reading, static_cast<void*>(nullptr), &readable)) && readable, "it creates a texture to read");
    if (!readable) return;
    for (int round = 0; round < 3; ++round) { // each time the target holds something else
        const float color[]{round / 2.0f, 0.5f, 1 - round / 2.0f, 1};
        const UINT wanted = 0xFF008000 | UINT(round * 255 / 2.0f + 0.5f) | UINT((2 - round) * 255 / 2.0f + 0.5f) << 16;
        method(context, 50, target_view, color);
        method(context, 47, readable, target);
        D3D11_MAPPED_SUBRESOURCE map{};
        const bool mapped = SUCCEEDED(method<HRESULT>(context, 15, readable, 0u, D3D11_MAP_READ, 0u, &map)) && map.pData;
        UINT first = 0, last = 0;
        if (mapped) { std::memcpy(&first, map.pData, 4); std::memcpy(&last, static_cast<char*>(map.pData) + SIZE_T{99} * map.RowPitch + 199 * 4, 4); method(context, 16, readable, 0u); }
        if (first != wanted || last != wanted) std::printf("  round %d: the title reads %08X and %08X, not %08X (pitch %u)\n", round, first, last, wanted, map.RowPitch);
        check(mapped && first == wanted && last == wanted, "the title reads what the GPU drew");
    }

    // Several draws from one command: their amounts lie apart in memory, and so may their number, which the GPU can write.
    // The indexed ones draw a half of the right quad each; of the others only the second draws.
    static const UINT many[32]{3, 1, 0, 0, 0, 1, 2, 0, 3, 1, 3, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 3, 1, 0, 0};
    void* amounts = nullptr;
    b.d = {sizeof many, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS, 0};
    init = {many, 0, 0};
    made = SUCCEEDED(method<HRESULT>(device, 3, &b, &init, &amounts));
    check(made, "it creates amounts for indirect draws");
    if (!made) return;
    for (int kind = 0; kind < 6; ++kind) {
        if (!draw(context, false)) return;
        method(context, 50, target_view, background);
        switch (kind) {
        case 0: method(context, 232, 2u, amounts, 0u, 32u, 0u); break;
        case 1: method(context, 232, 1u, amounts, 0u, 32u, 0u); break;
        case 2: method(context, 234, amounts, 0u, amounts, 20u, 32u, 0u); break; // 1 there
        case 3: method(context, 234, amounts, 0u, amounts, 24u, 32u, 0u); break; // 2 there
        case 4: method(context, 233, 2u, amounts, 64u, 32u, 0u); break;
        default: method(context, 235, amounts, 64u, amounts, 24u, 32u, 0u); break;
        }
        method(context, 111);
        original::wait_idle();
        std::vector<std::uint8_t> pixels;
        original::Word row = 0;
        if (!original::read_target((static_cast<UINT64>(reinterpret_cast<const UINT*>(static_cast<char*>(target_view) + 0x60)[0])) << 8, pixels, row) || pixels.size() != 80000) { check(false, "it reads the indirect draws"); break; }
        const auto drawn = [&](UINT x, UINT y) { UINT got; std::memcpy(&got, pixels.data() + y * row + x * 4, 4); return got != 0xFFBF8040; };
        const bool first = drawn(120, 20), second = drawn(180, 80), wanted = kind == 0 || kind == 3;
        if (!first || second != wanted) std::printf("  kind %d draws %d and %d\n", kind, first, second);
        check(first && second == wanted, "one command draws as many times as it says");
    }

    // A title puts a new texture where a level of an old, compressed one was. The driver makes its levels, and the
    // address is all that both have in common.
    const auto allocate = reinterpret_cast<decltype(&VirtualAlloc)>(resolve_kernelx({"kernelx.dll", "VirtualAlloc", 0}));
    auto* const room = allocate ? static_cast<std::uint8_t*>(allocate(nullptr, 65536, 0x10000000 | MEM_LARGE_PAGES | MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)) : nullptr;
    TitleTextureLayout old_layout;
    TitleTextureRange third;
    constexpr UINT rows_of_tiles = 13;
    made = room && SUCCEEDED(create_xg_texture_layout(128, 128, 4, 1, DXGI_FORMAT_BC5_UNORM, rows_of_tiles, old_layout, D3D11_BIND_SHADER_RESOURCE, 1)) && old_layout.subresource_range &&
        SUCCEEDED(old_layout.subresource_range(old_layout.context.get(), 3, &third)) && third.offset % 256 == 0;
    void *old_texture = nullptr, *old_view = nullptr, *new_texture = nullptr, *new_view = nullptr, *small_view = nullptr;
    TextureDesc placed{{128, 128, 4, 1, DXGI_FORMAT_BC5_UNORM, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0}, {}};
    made = made && SUCCEEDED(method<HRESULT>(device, 64, &placed, rows_of_tiles, 0u, static_cast<void*>(room), &old_texture)) && SUCCEEDED(method<HRESULT>(device, 7, old_texture, static_cast<void*>(nullptr), &old_view));
    placed.d.Width = placed.d.Height = 16; placed.d.Format = DXGI_FORMAT_R8G8B8A8_UNORM; placed.d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET; placed.d.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
    const D3D11_SHADER_RESOURCE_VIEW_DESC smaller{.Format = placed.d.Format, .ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D, .Texture2D = {1, 1}};
    made = made && SUCCEEDED(method<HRESULT>(device, 64, &placed, rows_of_tiles, 0u, static_cast<void*>(room + third.offset), &new_texture)) && SUCCEEDED(method<HRESULT>(device, 7, new_texture, static_cast<void*>(nullptr), &new_view)) &&
        SUCCEEDED(method<HRESULT>(device, 7, new_texture, &smaller, &small_view));
    check(made, "it creates textures in memory of the title");
    if (!made) return;
    std::swap(image_view, old_view);
    bool shown = draw(context, false); // the renderer knows the old one
    std::swap(image_view, old_view);
    method(context, 111);
    original::wait_idle();
    constexpr UINT paint = 0xFF4080C0;
    for (UINT i = 0; i < 16 * 16; ++i) std::memcpy(room + third.offset + i * 4, &paint, 4); // its first level, whatever the order of the texels
    method(context, 54, new_view); // makes the levels
    std::swap(image_view, small_view);
    shown = shown && draw(context, false);
    std::swap(image_view, small_view);
    if (!shown) return;
    method(context, 111);
    original::wait_idle();
    std::vector<std::uint8_t> pixels;
    original::Word row = 0;
    UINT got = 0;
    if (original::read_target((static_cast<UINT64>(reinterpret_cast<const UINT*>(static_cast<char*>(target_view) + 0x60)[0])) << 8, pixels, row) && pixels.size() == 80000) std::memcpy(&got, pixels.data() + 50 * row + 50 * 4, 4);
    if (got != paint) std::printf("  the level shows %08X, not %08X\n", got, paint);
    check(got == paint, "the levels of a new texture are made where an old one was");

    // What was drawn as one texture is read as another that shares its memory, and copied from there as plain bytes.
    void *drawn_as = nullptr, *drawn_view = nullptr, *read_as = nullptr, *read_view = nullptr;
    placed.d = {64, 64, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, 0, 0};
    made = SUCCEEDED(method<HRESULT>(device, 64, &placed, rows_of_tiles, 0u, static_cast<void*>(room), &drawn_as)) && SUCCEEDED(method<HRESULT>(device, 9, drawn_as, static_cast<void*>(nullptr), &drawn_view));
    placed.d.Width = 32; placed.d.Height = 32; placed.d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    made = made && SUCCEEDED(method<HRESULT>(device, 64, &placed, rows_of_tiles, 0u, static_cast<void*>(room), &read_as)) && SUCCEEDED(method<HRESULT>(device, 7, read_as, static_cast<void*>(nullptr), &read_view));
    static const float weaker[]{2, -2, -1, 1, 0.5f, 0.5f, 0.5f, 1};
    void* half = nullptr;
    b.d = {32, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    init = {weaker, 0, 0};
    made = made && SUCCEEDED(method<HRESULT>(device, 3, &b, &init, &half));
    check(made, "two textures share memory");
    if (!made) return;
    const D3D11_VIEWPORT all_of_it{0, 0, 64, 64, 0, 1};
    const auto fill = [&](void* values) { // drawn, for a cleared one stays compressed until the driver ends that
        method(context, 33, 1u, &drawn_view, nothing); method(context, 44, 1u, &all_of_it);
        for (UINT slot = 0; slot <= 30; slot += 3) method(context, 9, slot, 1u, &small_view);
        method(context, 8, 0u, 1u, &values); method(context, 17, 0u, 1u, &values); method(context, 17, 5u, 1u, &values);
        method(context, 13, UINT64{6} << 32, 0);
        method(context, 111);
    };
    for (int round = 0; round < 2; ++round) { // the second time both are known
        const UINT wanted = round ? 0xFF204060 : paint;
        fill(round ? half : whole);
        std::swap(image_view, read_view);
        shown = draw(context, false);
        std::swap(image_view, read_view);
        if (!shown) return;
        method(context, 111);
        const auto from = reinterpret_cast<std::uintptr_t>(room), into = from + 32768;
        fill(round ? whole : half); // drawn again, so the memory is behind
        const std::array<original::Word, 7> plain_copy{0xC0055000, 0, original::Word(from), original::Word(from >> 32), original::Word(into), original::Word(into >> 32), 4096};
        original::submit({reinterpret_cast<std::uintptr_t>(plain_copy.data()), original::Word(plain_copy.size())}, {});
        original::wait_idle();
        got = 0;
        if (original::read_target((static_cast<UINT64>(reinterpret_cast<const UINT*>(static_cast<char*>(target_view) + 0x60)[0])) << 8, pixels, row) && pixels.size() == 80000) std::memcpy(&got, pixels.data() + 50 * row + 50 * 4, 4);
        if (got != wanted) std::printf("  round %d: the other texture shows %08X, not %08X\n", round, got, wanted);
        check(got == wanted, "a texture shows what was drawn there as another one");
        std::memcpy(&got, room + 32768, 4);
        const UINT copied = round ? paint : 0xFF204060;
        if (got != copied) std::printf("  round %d: the copy holds %08X, not %08X\n", round, got, copied);
        check(got == copied, "drawn memory can be copied as bytes");
    }

    // Titles read how the console compressed their depth, and clear that memory with a command of the GPU. Nothing is
    // compressed here, so after the next draw it has to say that again, though the processor still sees the last time's.
    TextureDesc depth_desc{{200, 100, 1, 1, DXGI_FORMAT_D32_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_DEPTH_STENCIL, 0, 0}, {}};
    void* depth = nullptr;
    made = SUCCEEDED(method<HRESULT>(device, 5, &depth_desc, static_cast<void*>(nullptr), &depth)) && SUCCEEDED(method<HRESULT>(device, 10, depth, static_cast<void*>(nullptr), &depth_view));
    check(made, "it creates a depth target");
    if (!made) return;
    constexpr UINT nothing_compressed = 0xFFFC000F, tile_bytes = 1024;
    const auto render = [&] { const bool drawn = draw(context, false); method(context, 111); return drawn; };
    if (!render()) return;
    original::wait_idle();
    const UINT* tiles = nullptr;
    TitleMemoryBlock block;
    for (std::uintptr_t at = 0; !tiles && title_memory_block(at, UINTPTR_MAX, block); at = block.address + block.bytes) {
        const auto *const first = reinterpret_cast<const UINT*>(block.address), *const end = first + block.bytes / 4;
        if (const auto* const found = std::search_n(first, end, tile_bytes / 4, nothing_compressed); found != end) tiles = found;
    }
    check(tiles, "the memory for compressed depth says that nothing is");
    if (!tiles) return;
    const auto place = reinterpret_cast<std::uintptr_t>(tiles);
    const std::array<original::Word, 7> clear{0xC0055000, 0x40000000, 0, 0, original::Word(place), original::Word(place >> 32), tile_bytes};
    bool said = true;
    for (int i = 0; i < 4; ++i) {
        original::submit({reinterpret_cast<std::uintptr_t>(clear.data()), original::Word(clear.size())}, {});
        if (!render()) return;
        original::wait_idle();
        said = said && std::all_of(tiles, tiles + tile_bytes / 4, [](UINT word) { return word == nothing_compressed; });
    }
    check(said, "it says so after every clear");
    // ESRAM is one memory: what the driver places in it is what the title finds through a window of its own.
    constexpr UINT part = 131072, first_place = 0x30000, second_place = 0x60000;
    const auto reserve = reinterpret_cast<decltype(&VirtualAlloc)>(resolve_title_import({"kernelx.dll", "VirtualAlloc", 0}));
    auto* const window = reserve ? static_cast<std::uint8_t*>(reserve(nullptr, 32u << 20, 0x30002000, PAGE_READWRITE)) : nullptr;
    std::vector<UINT> pages(512), written(part / 4);
    for (UINT i = 0; i < pages.size(); ++i) pages[i] = i;
    for (UINT i = 0; i < written.size(); ++i) written[i] = i * 2654435761u;
    init = {written.data(), 0, 0};
    void *ordinary = nullptr, *first_part = nullptr, *second_part = nullptr;
    const auto in_esram = [&](UINT place, void** out) {
        const BufferDesc desc{{part, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS | 0x20000, 0}, place | UINT64{part} << 32};
        return SUCCEEDED(method<HRESULT>(device, 3, &desc, static_cast<void*>(nullptr), out)) && *out;
    };
    const BufferDesc plain{{part, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, 0}, 0};
    const bool shared = window && SUCCEEDED(map_title_esram(1, window, 512, pages.data())) && SUCCEEDED(method<HRESULT>(device, 3, &plain, &init, &ordinary)) &&
                        in_esram(first_place, &first_part) && in_esram(second_place, &second_part);
    check(shared, "the driver places buffers in ESRAM and the title maps it too");
    if (!shared) return;
    const auto copy = [&](void* to, void* from) { method(context, 47, to, from); method(context, 111); original::wait_idle(); };
    copy(first_part, ordinary);
    check(!std::memcmp(window + first_place, written.data(), part), "the title sees what the GPU wrote to ESRAM");
    for (UINT& word : written) word = ~word;
    std::memcpy(window + first_place, written.data(), part);
    copy(second_part, first_part);
    check(!std::memcmp(window + second_place, written.data(), part), "the GPU sees what the title wrote to ESRAM");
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
    // Giving it back waits for the GPU. The title's other threads allocate meanwhile and must not wait with it.
    using Clock = std::chrono::steady_clock;
    const auto since = [](Clock::time_point start) { return std::chrono::duration<double, std::milli>(Clock::now() - start).count(); };
    std::atomic<bool> over{false};
    double kept = 0, waited = 0;
    std::thread other([&] {
        while (!over) {
            const auto start = Clock::now();
            if (void* const page = allocate(nullptr, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)) release(page, 0, MEM_RELEASE);
            waited = (std::max)(waited, since(start));
        }
    });
    bool given = true;
    UINT64 sent = 0;
    for (SIZE_T i = 0; i < pieces; ++i) {
        ID3D12CommandList* const work[]{lists[i].Get()};
        queue->ExecuteCommandLists(1, work);
        queue->Signal(fence.Get(), ++sent);
        auto piece = reinterpret_cast<std::uintptr_t>(at + i * block);
        given = given && allocate(at + i * block, block, graphics_memory | MEM_COMMIT, PAGE_READWRITE) && prepare_title_memory_buffer(piece, device.Get(), 0);
        const auto start = Clock::now();
        given = given && release(at + i * block, block, MEM_DECOMMIT);
        kept = (std::max)(kept, since(start));
    }
    over = true;
    other.join();
    std::printf("memory given back in %.1f ms at most; another thread waited %.1f ms at most\n", kept, waited);
    check(waited < 5 || waited < kept / 2, "one thread giving memory back does not hold up the others");
    check(given, "memory the GPU could have used is given back while it works");
    fence->SetEventOnCompletion(sent, nullptr);
    original::wait_idle();
    check(release(at, 0, MEM_RELEASE) && !original::failed(), "the reservation is given back");
}

// Several threads take textures out of title memory through one layout, and every level lies where its range says.
template <class Check> void layouts(const Check& check) {
    using namespace xboxone::era;
    struct Shape { UINT width, height, mips, layers; DXGI_FORMAT format; UINT block, element; };
    constexpr Shape shapes[]{{256, 256, 9, 1, DXGI_FORMAT_BC1_TYPELESS, 4, 8}, {300, 100, 5, 2, DXGI_FORMAT_BC7_TYPELESS, 4, 16}, {130, 70, 8, 1, DXGI_FORMAT_R8G8B8A8_UNORM, 1, 4}, {64, 64, 1, 6, DXGI_FORMAT_R8_UNORM, 1, 1}, {512, 256, 10, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, 1, 8}};
    bool same = true, placed = true, known = true, levels = true;
    for (const Shape& s : shapes) for (const UINT tile_mode : {UINT_MAX, 8u}) { // the best one, and one row after the other
        if (tile_mode == 8 && s.block > 1) continue; // it keeps no compressed textures that way
        TitleTextureLayout layout;
        if (FAILED(create_xg_texture_layout(s.width, s.height, s.mips, s.layers, s.format, tile_mode, layout, D3D11_BIND_SHADER_RESOURCE, 1))) { known = false; continue; }
        std::vector<std::uint8_t> tiled(layout.bytes);
        for (SIZE_T i = 0; i < tiled.size(); ++i) tiled[i] = std::uint8_t(i * 2654435761ull >> 13);
        const auto size_of = [&](UINT i) {
            const UINT rows = ((std::max)(1u, s.height >> i % s.mips) + s.block - 1) / s.block, pitch = ((std::max)(1u, s.width >> i % s.mips) + s.block - 1) / s.block * s.element;
            return std::pair{pitch, rows};
        };
        const auto take = [&](UINT i, std::vector<std::uint8_t>& out) {
            const auto [pitch, rows] = size_of(i);
            out.assign(SIZE_T{pitch} * rows, 0);
            return SUCCEEDED(layout.copy(layout.context.get(), false, out.data(), tiled.data(), i, pitch, pitch * rows, nullptr));
        };
        const UINT count = s.mips * s.layers;
        std::vector<std::vector<std::uint8_t>> alone(count);
        for (UINT i = 0; i < count; ++i) same = take(i, alone[i]) && same;
        std::atomic<bool> alike{true};
        std::vector<std::thread> threads;
        for (UINT t = 0; t < 8; ++t) threads.emplace_back([&, t] { std::vector<std::uint8_t> mine; for (UINT i = 0; i < count * 8; ++i) if (const UINT at = (i + t) % count; !take(at, mine) || mine != alone[at]) alike = false; });
        for (auto& thread : threads) thread.join();
        same = same && alike;
        for (UINT i = 0; i < count; ++i) {
            const auto [pitch, rows] = size_of(i);
            TitleTextureRange range;
            std::fill(tiled.begin(), tiled.end(), std::uint8_t{0});
            std::fill(alone[i].begin(), alone[i].end(), std::uint8_t{0xff});
            if (!layout.subresource_range || FAILED(layout.subresource_range(layout.context.get(), i, &range)) ||
                FAILED(layout.copy(layout.context.get(), true, alone[i].data(), tiled.data(), i, pitch, pitch * rows, nullptr))) { placed = false; continue; }
            const auto first = std::find(tiled.begin(), tiled.end(), std::uint8_t{0xff}) - tiled.begin(), last = tiled.rend() - std::find(tiled.rbegin(), tiled.rend(), std::uint8_t{0xff});
            placed = placed && SIZE_T(first) == range.offset && SIZE_T(last - first) == range.size;
            if (UINT64 offset = 0; i < layout.resource_desc.MipLevels)
                levels = levels && SUCCEEDED(xboxone::era::graphics::texture_level_offset(layout, i, offset)) && offset == range.offset;
        }
    }
    check(known, "the package's library lays out textures of all these shapes");
    check(same, "several threads read textures as one does");
    check(placed, "every part of a texture lies where its range says");
    check(levels, "the package's library says itself where a level starts");
}
} // namespace original_driver_scene
