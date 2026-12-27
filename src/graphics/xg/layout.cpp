// SPDX-License-Identifier: BSD-3-Clause
#include "xboxone_native/era_loader.h"
#include "layout.h"
#include "../diagnostics/timing.h"
#include "../../platform/file_path.h"
#include "../../content/sha256.h"
#include <wrl/wrappers/corewrappers.h>
#include <d3d11.h>
#include <algorithm>
#include <bit>
#include <cstdio>
#include <map>
#include <mutex>
#include <unordered_set>
#include <intrin.h>

namespace xboxone::era {
using graphics::timing_tick;
using graphics::timing_ms;
using graphics::frame_timing;
namespace {
std::atomic<std::shared_ptr<Image>> xg_module;
std::atomic<bool> xg_initialized{false};
std::atomic<bool> xg_modern{false};
std::string xg_identity;
std::mutex xg_module_mutex;
}

HRESULT bind_xg_module(const std::wstring& original_xg) {
    std::lock_guard lock(xg_module_mutex);
    try {
        const auto path = detail::file_path(std::filesystem::path(original_xg));
        Microsoft::WRL::Wrappers::FileHandle file(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ,
            nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
        if (!file.IsValid()) return HRESULT_FROM_WIN32(GetLastError());
        LARGE_INTEGER size{};
        if (!GetFileSizeEx(file.Get(), &size)) return HRESULT_FROM_WIN32(GetLastError());
        if (size.QuadPart <= 0 || size.QuadPart > (1u << 20)) return HRESULT_FROM_WIN32(ERROR_FILE_TOO_LARGE);
        std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size.QuadPart));
        DWORD read = 0;
        if (!ReadFile(file.Get(), bytes.data(), static_cast<DWORD>(bytes.size()), &read, nullptr)) return HRESULT_FROM_WIN32(GetLastError());
        if (read != bytes.size()) return HRESULT_FROM_WIN32(ERROR_HANDLE_EOF);
        detail::Sha256 hash;
        hash.update(bytes);
        const auto identity = hash.finish();
        const bool modern = identity == "044dbeedef84002976166ae964439159ed83a0b31feb6d185bee4f37af0d92bc";
        if (!modern && identity != "9e3a06d02784699c252bea271090b9e2a04ef2cb29b5b0647c6ce6e73b19db67")
            return HRESULT_FROM_WIN32(ERROR_CRC);
        if (!graphics::display_abi_bound(modern)) return DXGI_ERROR_UNSUPPORTED;
        if (xg_module.load()) return xg_identity == identity ? S_FALSE : DXGI_ERROR_INVALID_CALL;
        auto module = std::make_shared<Image>();
        LoadResult result;
        if (!module->load(bytes, resolve_title_import, result, ImageKind::module)) {
            for (const auto& missing : result.unresolved)
                std::fprintf(stderr, "xone-era: XG unresolved %s!%s ordinal=%u\n", missing.library.c_str(), missing.name.c_str(), missing.ordinal);
            for (const auto& error : result.errors) std::fprintf(stderr, "xone-era: XG module blocked: %s\n", error.c_str());
            return HRESULT_FROM_WIN32(ERROR_BAD_EXE_FORMAT);
        }
        for (const auto* name : {"XGCreateTexture2DComputer", "XGComputeTexture2DLayout", "XGComputeOptimalTileMode"})
            if (!module->find_export(name)) return HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
        xg_identity = identity; xg_modern = modern;
        xg_module.store(std::move(module));
        return S_OK;
    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
}

HRESULT initialize_xg_module() {
    std::lock_guard lock(xg_module_mutex);
    const auto module = xg_module.load();
    if (!module) return S_FALSE;
    if (!module->attach_module()) return HRESULT_FROM_WIN32(ERROR_DLL_INIT_FAILED);
    xg_initialized = true;
    std::fprintf(stderr,"xone-era: original XG %s CPU layout module initialized (pinned SHA-256)\n",xg_modern ? "10.0.16299.5104" : "6.2.11295.0");
    return S_OK;
}

void* resolve_xg_module(const ImportRequest& request) {
    if (!same_library(request.library, "xg_x.dll")) return nullptr;
    const auto module = xg_module.load();
    if (!module) return nullptr;
    void* address = module->find_export(request.name, request.ordinal);
    if (!address) return nullptr;
    for (const auto* name : {"XGCreateTexture1DComputer", "XGCreateTexture2DComputer", "XGCreateTexture3DComputer",
        "XGComputeOptimalDepthStencilTileModes", "XGComputeOptimalTileMode", "XGComputeTexture2DLayout", "XGComputeTexture3DLayout"})
        if (address == module->find_export(name)) return address;
    return nullptr;
}

namespace {
// Reference 14016abc0/14016eb30: 8x8 relative offsets plus one base per tile,
// or the complete address table when the microtile pattern is not reusable.
struct XgTileOffsets {
    std::array<INT32,64> relative{};
    std::vector<UINT32> bases;
    bool initialize(std::span<const UINT32> offsets,UINT width,UINT height,UINT samples) {
        if(width<8 || height<8 || offsets.size()!=SIZE_T(width)*height*samples)return false;
        std::array<INT32,64> pattern{};
        for(UINT y=0;y<8;++y)for(UINT x=0;x<8;++x) {
            const INT64 delta=INT64(offsets[(SIZE_T(y)*width+x)*samples])-offsets[0];
            if(delta<INT32_MIN || delta>INT32_MAX)return false;
            pattern[y*8+x]=INT32(delta);
        }
        const UINT columns=(width+7)/8;
        std::vector<UINT32> compact(SIZE_T(columns)*((height+7)/8)*samples);
        for(UINT y=0;y<height;++y)for(UINT x=0;x<width;++x)for(UINT sample=0;sample<samples;++sample) {
            const auto base=offsets[(SIZE_T(y&~7u)*width+(x&~7u))*samples+sample];
            if(INT64(base)+pattern[(y%8)*8+x%8]!=offsets[(SIZE_T(y)*width+x)*samples+sample])return false;
            compact[(SIZE_T(y/8)*columns+x/8)*samples+sample]=base;
        }
        relative=pattern;bases=std::move(compact);return true;
    }
    // The same for one sample, asking only for some of the addresses: where a tile starts, its corners and one inside.
    // Depth surfaces may split their 8x8 tiles between memory banks, which leaves smaller equal parts.
    // False when the surface is not made of equal tiles.
    template<class Address>
    bool initialize(const Address& address,UINT width,UINT height,UINT element,SIZE_T limit) {
        return width>=8 && height>=8 && limit<=INT32_MAX && (equal_tiles(address,width,height,element,limit,8) || equal_tiles(address,width,height,element,limit,4));
    }
    template<class Address>
    bool equal_tiles(const Address& address,UINT width,UINT height,UINT element,SIZE_T limit,UINT size) {
        const UINT64 origin=address(0,0);
        std::array<INT32,64> pattern{};
        for(UINT y=0;y<size;++y)for(UINT x=0;x<size;++x) {
            const INT64 delta=INT64(address(x,y))-INT64(origin);
            if(delta<INT32_MIN || delta>INT32_MAX)return false;
            pattern[y*size+x]=INT32(delta);
        }
        const UINT columns=(width+size-1)/size,rows=(height+size-1)/size;
        std::vector<UINT32> compact(SIZE_T(columns)*rows);
        for(UINT ty=0;ty<rows;++ty)for(UINT tx=0;tx<columns;++tx) {
            const UINT right=(std::min)(size-1,width-1-tx*size),bottom=(std::min)(size-1,height-1-ty*size);
            const UINT64 base=address(tx*size,ty*size);
            const auto holds=[&](UINT x,UINT y) {
                const UINT64 at=address(tx*size+x,ty*size+y);
                return at<=limit && limit-at>=element && INT64(base)+pattern[y*size+x]==INT64(at);
            };
            if(base>limit || !holds(right,0) || !holds(0,bottom) || !holds(right,bottom) ||
                !holds((std::min)(right,(tx*5+ty*3+1)%size),(std::min)(bottom,(tx*3+ty*5+2)%size)))return false;
            compact[SIZE_T(ty)*columns+tx]=UINT32(base);
        }
        run=edge=size;
        for(UINT at=0;at<size*size;++at)while(run>1 && at%run && pattern[at]!=pattern[at-1]+INT32(element))run/=2;
        relative=pattern;bases=std::move(compact);return true;
    }
    UINT edge=8; // elements along a tile
    UINT run=1; // elements that always lie side by side
    // Rows of the linear side in order: it is often memory that only takes writes well.
    void copy_rows(bool into_tiled,void* linear,void* tiled,UINT width,UINT height,UINT pitch,UINT element) const {
        const auto rows=[&]<UINT Bytes>() {
            const UINT columns=(width+edge-1)/edge,steps=edge/run,whole=width/edge,rest=width%edge;
            std::array<INT32,8> from;
            for(UINT y=0;y<height;++y) {
                auto* a=static_cast<BYTE*>(linear)+SIZE_T(y)*pitch;
                const auto* base=bases.data()+SIZE_T(y/edge)*columns;
                const auto* within=relative.data()+(y%edge)*edge;
                for(UINT i=0;i<steps;++i)from[i]=within[i*run];
                for(UINT tx=0;tx<whole;++tx)for(UINT i=0;i<steps;++i,a+=Bytes) {
                    auto* b=static_cast<BYTE*>(tiled)+(INT64(base[tx])+from[i]);
                    into_tiled ? std::memcpy(b,a,Bytes):std::memcpy(a,b,Bytes);
                }
                for(UINT x=0;x<rest;++x,a+=element) {
                    auto* b=static_cast<BYTE*>(tiled)+(INT64(base[whole])+within[x]);
                    into_tiled ? std::memcpy(b,a,element):std::memcpy(a,b,element);
                }
            }
        };
        switch(run*element) {
        case 1:rows.template operator()<1>();break;
        case 2:rows.template operator()<2>();break;
        case 4:rows.template operator()<4>();break;
        case 8:rows.template operator()<8>();break;
        case 16:rows.template operator()<16>();break;
        case 32:rows.template operator()<32>();break;
        case 64:rows.template operator()<64>();break;
        default:rows.template operator()<128>();break;
        }
    }
    template<UINT Element>
    void copy(bool into_tiled,void* linear,void* tiled,UINT width,UINT height,UINT samples,UINT pitch,UINT stride,bool stencil) const {
        const UINT columns=(width+7)/8;
        for(UINT ty=0;ty<(height+7)/8;++ty)for(UINT tx=0;tx<columns;++tx)for(UINT sample=0;sample<samples;++sample) {
            const auto base=bases[(SIZE_T(ty)*columns+tx)*samples+sample];
            const UINT rows=(std::min)(8u,height-ty*8),count=(std::min)(8u,width-tx*8);
            for(UINT y=0;y<rows;++y) {
                auto* row=static_cast<BYTE*>(linear)+SIZE_T(ty*8+y)*pitch+(SIZE_T(tx*8)*samples+sample)*stride;
                const auto element=[&](UINT x) {
                    auto* a=row+SIZE_T(x)*samples*stride;
                    auto* b=static_cast<BYTE*>(tiled)+SIZE_T(INT64(base)+relative[y*8+x]);
                    std::memcpy(into_tiled ? b:a,into_tiled ? a:b,Element);
                    if(stencil && !into_tiled)std::memset(a+1,0,3);
                };
                if(count==8) {element(0);element(1);element(2);element(3);element(4);element(5);element(6);element(7);}
                else for(UINT x=0;x<count;++x)element(x);
            }
        }
    }
};
struct XgTextureContext {
    std::shared_ptr<Image> module;
    void* computer = nullptr;
    UINT width = 0, height = 0, mips = 0, arrays = 0, block = 0, bytes_per_block = 0, samples = 1;
    SIZE_T bytes = 0;
    bool modern = false, volume = false;
    std::array<UINT,15> descriptor{};
    // Per-subresource byte offsets from the original texel-address getter,
    // verified once against the original copy; empty means use XG copy.
    std::mutex offsets_mutex;
    std::vector<std::vector<UINT32>> offsets;
    std::vector<unsigned char> offsets_state; // 0 unseen, 1 seen once, 2 verified, 3 refused, 4 repeated, 5 repeated in other contexts
    std::vector<TitleTextureRange> subresource_ranges;
    std::vector<std::shared_ptr<const XgTileOffsets>> tiles; // by subresource; without bases: use XG copy
    struct Plane { UINT64 offset = 0, bytes = 0; } htile, depth, stencil;
    std::array<void*,2> typed_computers{};
    std::array<std::vector<UINT32>,2> depth_offsets;
    std::array<XgTileOffsets,2> depth_tiles;
    unsigned char depth_offsets_state = 0;
    UINT htile_pitch_tiles = 0; // Nonzero only for the linear P4_16x16 HTILE map below.
    ~XgTextureContext() {
        for (auto* typed:typed_computers) if (typed) reinterpret_cast<ULONG (*)(void*)>((*static_cast<void***>(typed))[1])(typed);
        if (computer) reinterpret_cast<ULONG (*)(void*)>((*static_cast<void***>(computer))[1])(computer);
    }
};
// Pure address metadata: the pinned XG revision and complete creator descriptor
// determine the mapping. No texture bytes, GPU objects or ownership survive here.
using XgOffsetsKey=std::tuple<bool,std::array<UINT,15>,UINT,SIZE_T>;
struct XgOffsetsEntry { std::vector<UINT32> values; UINT64 used=0; bool single_output=false; };
std::mutex xg_offsets_cache_mutex;
std::map<XgOffsetsKey,XgOffsetsEntry> xg_offsets_cache;
SIZE_T xg_offsets_cache_bytes=0;
UINT64 xg_offsets_cache_clock=0;
constexpr SIZE_T xg_offsets_budget=64u*1024*1024;
// Transient render targets can retire after their only copy. A repeat is
// just a hint to run the original verification, never a source of addresses.
bool repeated_xg_output(const XgTextureContext& context,UINT subresource) {
    if(context.samples!=1 || context.htile.bytes)return false;
    std::lock_guard lock(xg_offsets_cache_mutex);
    static std::array<XgOffsetsKey,64> recent{};
    static SIZE_T next=0;
    const XgOffsetsKey key{context.modern,context.descriptor,subresource,context.bytes};
    if(std::find(recent.begin(),recent.end(),key)!=recent.end())return true;
    recent[next]=key;
    next=(next+1)%recent.size();
    return false;
}
bool restore_xg_offsets(XgTextureContext& context,UINT subresource,bool for_transfer=false) try {
    if(context.volume || context.samples!=1 || context.block!=1 || context.htile.bytes)return false;
    std::vector<UINT32> values;
    {
        std::lock_guard lock(xg_offsets_cache_mutex);
        auto found=xg_offsets_cache.find({context.modern,context.descriptor,subresource,context.bytes});
        if(found==xg_offsets_cache.end())return false;
        // A repeated descriptor with just one output per lifetime benefits
        // from verified CPU scatter. Defer allocating a GPU transfer until
        // this particular context actually uses its offsets.
        if(for_transfer && found->second.single_output)return false;
        values=found->second.values;
        found->second.used=++xg_offsets_cache_clock;
    }
    if(context.offsets_state.empty()) {
        std::vector<std::vector<UINT32>> offsets(SIZE_T(context.mips)*context.arrays);
        std::vector<unsigned char> states(offsets.size(),0);
        offsets[subresource]=std::move(values);states[subresource]=2;
        context.offsets.swap(offsets);context.offsets_state.swap(states);
    } else {
        context.offsets[subresource]=std::move(values);context.offsets_state[subresource]=2;
    }
    return true;
} catch(const std::bad_alloc&) { return false; }
void remember_xg_offsets(const XgTextureContext& context,UINT subresource,bool single_output) try {
    constexpr SIZE_T budget=xg_offsets_budget;
    if(context.volume || context.samples!=1 || context.block!=1 || context.htile.bytes)return;
    const auto& values=context.offsets[subresource];
    const SIZE_T bytes=values.size()*sizeof(UINT32);
    if(!bytes || bytes>budget)return;
    const XgOffsetsKey key{context.modern,context.descriptor,subresource,context.bytes};
    std::lock_guard lock(xg_offsets_cache_mutex);
    if(xg_offsets_cache.contains(key))return;
    XgOffsetsEntry entry{values,++xg_offsets_cache_clock,single_output};
    while(!xg_offsets_cache.empty() && (xg_offsets_cache_bytes+bytes>budget || xg_offsets_cache.size()>=4096)) {
        auto oldest=std::min_element(xg_offsets_cache.begin(),xg_offsets_cache.end(),
            [](const auto& a,const auto& b){return a.second.used<b.second.used;});
        xg_offsets_cache_bytes-=oldest->second.values.size()*sizeof(UINT32);
        xg_offsets_cache.erase(oldest);
    }
    xg_offsets_cache.emplace(key,std::move(entry));xg_offsets_cache_bytes+=bytes;
} catch(const std::bad_alloc&) {}
// Surfaces with the same descriptor keep their tiles at the same places, so the next one does not ask XG again.
std::mutex xg_tiles_cache_mutex;
std::map<XgOffsetsKey,std::shared_ptr<const XgTileOffsets>> xg_tiles_cache;
SIZE_T xg_tiles_cache_bytes=0;
std::shared_ptr<const XgTileOffsets> known_tiles(const XgOffsetsKey& key) {
    std::lock_guard lock(xg_tiles_cache_mutex);
    const auto found=xg_tiles_cache.find(key);
    return found==xg_tiles_cache.end() ? nullptr:found->second;
}
void remember_tiles(const XgOffsetsKey& key,const std::shared_ptr<const XgTileOffsets>& tiles) {
    constexpr SIZE_T budget=32u<<20;
    const SIZE_T bytes=sizeof(XgTileOffsets)+tiles->bases.size()*sizeof(UINT32);
    std::lock_guard lock(xg_tiles_cache_mutex);
    if(xg_tiles_cache_bytes+bytes>budget) {xg_tiles_cache.clear();xg_tiles_cache_bytes=0;}
    if(xg_tiles_cache.emplace(key,tiles).second)xg_tiles_cache_bytes+=bytes;
}
HRESULT xg_subresource_range(void* opaque,UINT subresource,TitleTextureRange* out) try {
    auto* context=static_cast<XgTextureContext*>(opaque);
    if(!context || !out || subresource>=context->mips*context->arrays)return E_INVALIDARG;
    if(context->volume || context->samples!=1 || context->htile.bytes)return DXGI_ERROR_UNSUPPORTED;
    std::lock_guard lock(context->offsets_mutex);
    if(context->subresource_ranges.empty())context->subresource_ranges.resize(SIZE_T(context->mips)*context->arrays);
    auto& range=context->subresource_ranges[subresource];
    if(!range.size) {
        using Address=UINT64(*)(void*,UINT,UINT,UINT64,UINT,UINT,UINT);
        const auto address=reinterpret_cast<Address>((*static_cast<void***>(context->computer))[context->modern ? 6:4]);
        const UINT mip=subresource%context->mips,width=(std::max)(1u,context->width>>mip),height=(std::max)(1u,context->height>>mip);
        UINT64 first=UINT64_MAX,last=0;
        const UINT columns=(width+context->block-1)/context->block,rows=(height+context->block-1)/context->block;
        // Within the 8x8 blocks every surface is made of, linear or tiled, addresses grow with x and with y.
        for(UINT y=0;y<rows;y=(y&7) || y+1==rows ? y+1:(std::min)(y+7,rows-1))
        for(UINT x=0;x<columns;x=(x&7) || x+1==columns ? x+1:(std::min)(x+7,columns-1)) {
            const auto at=address(context->computer,0,mip,x,y,subresource/context->mips,0);
            if(at>context->bytes || context->bytes-at<context->bytes_per_block)return E_INVALIDARG;
            first=(std::min)(first,at);last=(std::max)(last,at+context->bytes_per_block);
        }
        range={SIZE_T(first),SIZE_T(last-first)};
    }
    *out=range;return S_OK;
}catch(const std::bad_alloc&){return E_OUTOFMEMORY;}
}
HRESULT graphics::typed_buffer_format(DXGI_FORMAT format,UINT& element,UINT& encoding) {
    const auto module=xg_module.load();
    if(!module || !xg_initialized)return E_UNEXPECTED;
    XgTextureContext context;context.module=module;
    using Optimal=UINT(*)(UINT,DXGI_FORMAT,UINT,UINT,UINT,UINT,UINT,UINT);
    using Create=HRESULT(*)(const void*,void**);
    const auto optimal=reinterpret_cast<Optimal>(module->find_export("XGComputeOptimalTileMode"));
    const auto create=reinterpret_cast<Create>(module->find_export("XGCreateTexture2DComputer"));
    if(!optimal || !create)return E_NOINTERFACE;
    const UINT tile=optimal(3,format,1,1,1,1,D3D11_BIND_SHADER_RESOURCE,0);
    if(tile==UINT_MAX)return DXGI_ERROR_UNSUPPORTED;
    std::array<UINT,15> desc{1,1,1,1,UINT(format),1,0,0,0,0,0,0,0,tile,0};
    HRESULT hr=create(desc.data(),&context.computer);if(FAILED(hr))return hr;
    if(!context.computer)return E_UNEXPECTED;
    std::array<BYTE,0x1740+16> layout;layout.fill(0x5a);
    using Layout=HRESULT(*)(void*,void*);
    hr=reinterpret_cast<Layout>((*static_cast<void***>(context.computer))[2])(context.computer,layout.data());
    if(FAILED(hr))return hr;
    const SIZE_T size=xg_modern ? 0x1740:0xd40;
    if(!std::all_of(layout.begin()+size,layout.begin()+size+16,[](BYTE v){return v==0x5a;}))return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    UINT planes=0;std::memcpy(&planes,layout.data()+20,4);std::memcpy(&element,layout.data()+56,4);
    if(planes!=1 || !element || element>16)return DXGI_ERROR_UNSUPPORTED;
    std::array<UINT,8> srd{};std::memcpy(srd.data(),static_cast<BYTE*>(context.computer)+0x10,sizeof srd);
    const UINT data=(srd[1]>>20)&63,numeric=(srd[1]>>26)&15;
    if(!data || data>14 || numeric>7)return DXGI_ERROR_UNSUPPORTED;
    // XG supplies format/selectors; original UMD 11295 180099860 packs the corresponding buffer SRD.
    encoding=(srd[3]&0xfff)|(numeric<<12)|(data<<15);
    return S_OK;
}
namespace {
enum : unsigned char { texels_unseen, texels_seen, texels_verified, texels_refused, texels_repeated, texels_single_output };
bool texel_table_fits(const XgTextureContext& context) {
    return context.block==1 && !context.volume && context.samples==1 && context.mips==1 && context.arrays==1 && !context.htile.bytes &&
        context.bytes<=UINT32_MAX && (context.bytes_per_block==1 || context.bytes_per_block==4);
}
// Asks XG for the address of each texel of a surface copied more than once and proves them against its own copy.
// This takes hundreds of milliseconds for a full screen, so only who needs the table calls it. Needs offsets_mutex.
bool verify_xg_offsets(XgTextureContext& context) {
    auto& state=context.offsets_state[0];
    if(state!=texels_repeated && state!=texels_single_output)return state==texels_verified;
    const bool single_output=state==texels_single_output;
    if(restore_xg_offsets(context,0))return true;
    using Address=UINT64(*)(void*,UINT,UINT,UINT64,UINT,UINT,UINT);
    using Copy=HRESULT(*)(void*,void*,UINT,UINT,const void*,UINT,UINT);
    const auto functions=*static_cast<void***>(context.computer);
    const auto address=reinterpret_cast<Address>(functions[context.modern ? 6:4]);
    const UINT element=context.bytes_per_block,width=context.width,height=context.height,pitch=width*element;
    std::vector<UINT32> offsets(SIZE_T(width)*height);
    bool valid=true;
    for(UINT y=0;valid && y<height;++y)for(UINT x=0;x<width;++x) {
        const UINT64 offset=address(context.computer,0,0,x,y,0,0);
        if(offset>context.bytes || context.bytes-offset<element) {valid=false;break;}
        offsets[SIZE_T(y)*width+x]=UINT32(offset);
    }
    if(valid) {
        std::vector<unsigned char> pattern(context.bytes),expected(SIZE_T(pitch)*height),actual(expected.size());
        for(SIZE_T i=0;i<pattern.size();++i)pattern[i]=static_cast<unsigned char>((i*2654435761ull)>>13);
        valid=SUCCEEDED(reinterpret_cast<Copy>(functions[context.modern ? 9:6])(context.computer,expected.data(),0,0,pattern.data(),pitch,pitch*height));
        for(SIZE_T i=0;valid && i<offsets.size();++i)std::memcpy(actual.data()+i*element,pattern.data()+offsets[i],element);
        valid=valid && expected==actual;
    }
    if(valid)context.offsets[0]=std::move(offsets);
    state=valid ? texels_verified:texels_refused;
    if(valid)remember_xg_offsets(context,0,single_output);
    else if(graphics::diagnostics_enabled())std::fputs("xone-era: XG offset table refused; using original copy\n",stderr);
    return valid;
}
// HTILE word of 8x8 tile (tx,ty) for a linear HTILE surface with PIPE_CONFIG P4_16x16 and
// 256-byte pipe interleave: AMD addrlib SiLib::HwlComputeXmaskAddrFromCoord (factor 1, isLinear,
// MIT). UMD 11295 18009de20 selects linear HTILE; XG 11295 reports the pipe configuration.
// The per-tile map itself is the public AMD model, not verified against original code.
UINT64 htile_linear_p4_16x16_word(UINT tx,UINT ty,UINT pitch_tiles) {
    const auto bit=[](UINT v,UINT i){return (v>>i)&1u;};
    UINT64 micro=(UINT64(tx>>2)+UINT64(ty>>2)*(pitch_tiles>>2))<<2;
    micro+=(bit(tx,1)<<1)|(bit(tx,1)^bit(ty,0));
    const UINT pipe=(bit(tx,0)^bit(ty,0)^bit(tx,1))|((bit(tx,1)^bit(ty,1))<<1);
    return micro%64+UINT64(pipe)*64+(micro/64)*256; // 2048-bit interleave = 64 words, 4 pipes.
}
HRESULT copy_xg_texture(void* opaque, bool into_tiled, void* linear, void* tiled,
                       UINT subresource, UINT row_pitch, UINT slice_pitch,const TitleGpuClearState* clear) {
    auto* context = static_cast<XgTextureContext*>(opaque);
    if (!context || !linear || !tiled || subresource >= context->mips * context->arrays) return E_INVALIDARG;
    struct CopyTiming {
        XgTextureContext* context; bool into; LONGLONG started;
        ~CopyTiming() {
            if(!started) return;
            const auto elapsed=timing_ms(timing_tick()-started);
            static std::atomic<UINT> observations{0};
            if(elapsed>50 && observations.fetch_add(1)<64)
                std::fprintf(stderr,"xone-era: slow XG copy %ux%u samples=%u element=%u depth=%u into=%u %.3f ms\n",
                    context->width,context->height,context->samples,context->bytes_per_block,context->htile.bytes!=0,into,elapsed);
        }
    } timing{context,into_tiled,frame_timing() ? timing_tick() : 0};
    const UINT mip = subresource % context->mips;
    const UINT width = (std::max)(1u, context->width >> mip), height = (std::max)(1u, context->height >> mip);
    const UINT row_bytes = ((width + context->block - 1) / context->block) * context->bytes_per_block * context->samples;
    const UINT rows = (height + context->block - 1) / context->block;
    if (row_pitch < row_bytes || UINT64(row_pitch) * rows > slice_pitch) return E_INVALIDARG;
    if (context->htile.bytes) {
        // Original typed R32/R8 computers have the same physical sample order,
        // while the combined depth computer publishes no shader SRD.
        using Address = UINT64 (*)(void*,UINT,UINT,UINT64,UINT,UINT,UINT);
        const UINT32 expanded=context->stencil.bytes ? 0xfffff3ffu : 0xfffc000fu;
        auto* metadata = static_cast<unsigned char*>(tiled) + context->htile.offset;
        if(!into_tiled) {
            UINT32 first=0;std::memcpy(&first,metadata,4);
            // With stencil, word 0 is ZMask 0 and SMem 0 with a zero HiZ range: both planes hold the known clear.
            const bool stencil_cleared=context->stencil.bytes && context->bytes_per_block==8 && clear && (clear->known&3)==3 && clear->depth==0 && first==0;
            if(stencil_cleared || (first!=expanded && !context->stencil.bytes && context->bytes_per_block==4 && clear && (clear->known&1) &&
                ((clear->depth==0 && first==0) || (clear->depth==0x3f800000u && first==0xfffffff0u)))) {
                // GCN ZMask=0 uses DB_DEPTH_CLEAR. Only proven exact 0/1 clears are decoded.
                bool uniform=true;
                for(SIZE_T at=0;uniform && at<context->htile.bytes;at+=4) {
                    UINT32 word=0;std::memcpy(&word,metadata+at,4);
                    if(word!=first) {
                        uniform=false;
                        if(graphics::diagnostics_enabled()) std::fprintf(stderr,"xone-era: non-uniform fast-clear HTILE first=0x%08X word=0x%08X offset=%llu clear=0x%08X\n",first,word,UINT64(at),clear->depth);
                        // Mixed cleared/expanded tiles continue to the per-tile decoder when its map applies.
                        if(!context->htile_pitch_tiles || context->samples!=1) return DXGI_ERROR_UNSUPPORTED;
                    }
                }
                if(uniform) {
                    const UINT64 element=stencil_cleared ? UINT64(clear->stencil)<<32 | clear->depth : clear->depth;
                    for(UINT y=0;y<height;++y) for(UINT x=0;x<width*context->samples;++x)
                        std::memcpy(static_cast<unsigned char*>(linear)+SIZE_T(y)*row_pitch+SIZE_T(x)*context->bytes_per_block,&element,context->bytes_per_block);
                    return S_OK; // The compressed clear is authoritative; base-plane bytes may be stale.
                }
            }
            // Every depth-only tile expanded (ZMask 15) reads the raw plane; a uniform plane (e.g. a DMA fill to 1.0)
            // therefore decodes to that value at every texel without per-texel address lookups.
            if(!context->stencil.bytes && context->bytes_per_block==4 && context->samples==1 && context->mips==1 && context->arrays==1 &&
                !context->volume && context->htile.offset+context->htile.bytes<=context->bytes && !(context->bytes&3) && !(context->htile.offset&3)) {
                bool expanded_tiles=true;
                for(SIZE_T at=0;expanded_tiles && at<context->htile.bytes;at+=4) {
                    UINT32 word;std::memcpy(&word,metadata+at,4);expanded_tiles=(word&15u)==15u;
                }
                const auto* base=static_cast<const unsigned char*>(tiled);
                UINT32 value=0;const SIZE_T first_plane=context->htile.offset ? 0:SIZE_T(context->htile.bytes);
                bool uniform=expanded_tiles && first_plane<context->bytes;
                if(uniform)std::memcpy(&value,base+first_plane,4);
                for(SIZE_T at=0;uniform && at<context->bytes;at+=4) {
                    if(at>=context->htile.offset && at<context->htile.offset+context->htile.bytes) {at=SIZE_T(context->htile.offset+context->htile.bytes)-4;continue;}
                    UINT32 word;std::memcpy(&word,base+at,4);uniform=word==value;
                }
                if(uniform) {
                    for(UINT y=0;y<height;++y) {
                        auto* row=static_cast<unsigned char*>(linear)+SIZE_T(y)*row_pitch;
                        for(UINT x=0;x<width;++x)std::memcpy(row+SIZE_T(x)*4,&value,4);
                    }
                    return S_OK;
                }
            }
        }
        // Tiles mixing a proven fast clear (ZMask 0) with expanded tiles: decode per tile.
        const UINT32 cleared_tag=clear && (clear->known&1) ? (clear->depth==0 ? 0u : clear->depth==0x3f800000u ? 0xfffffff0u : expanded) : expanded;
        const bool per_tile=!into_tiled && !(clear && clear->bypass_htile) && context->htile_pitch_tiles && cleared_tag!=expanded &&
            !context->stencil.bytes && context->samples==1;
        bool any_cleared=false;
        // A proven fast clear above still wins; otherwise non-depth-block reads take the raw planes.
        if (!into_tiled && !(clear && clear->bypass_htile)) for (SIZE_T at=0;at<context->htile.bytes;at+=4) {
            UINT32 word; std::memcpy(&word,metadata+at,4);
            if (per_tile && word==cleared_tag) {any_cleared=true;continue;}
            // Reference 140570df0 supplies a conservative initialization word, not the
            // only expanded state. AMD PAL Gfx9Htile::GetInitialValue identifies the
            // low four ZMask bits as compression; the remaining depth-only bits are HiZ bounds.
            const bool expanded_depth=!context->stencil.bytes && (word&15u)==15u;
            if (word!=expanded && !expanded_depth) {
                {static std::atomic<UINT> TMPH{0};if(TMPH.fetch_add(1)<20)std::fprintf(stderr,"xone-era: TMPHTILE word=0x%08X expanded=0x%08X offset=%llu samples=%u stencil=%zu bpb=%u %ux%u clear=%u depth=0x%08X bypass=%u pitch_tiles=%u\n",word,expanded,UINT64(at),context->samples,SIZE_T(context->stencil.bytes),context->bytes_per_block,width,height,clear?clear->known:99u,clear?clear->depth:0u,clear?UINT(clear->bypass_htile):9u,UINT(context->htile_pitch_tiles));}
                return DXGI_ERROR_UNSUPPORTED;
            }
        }
        // Memoize the original immutable address getter, including every MSAA sample.
        const std::array<std::vector<UINT32>,2>* tables=nullptr;
        {
            std::lock_guard lock(context->offsets_mutex);
            auto& state=context->depth_offsets_state;
            const SIZE_T count=SIZE_T(width)*height*context->samples;
            const UINT planes=context->stencil.bytes ? 2 : 1;
            if(state==1) {
                state=3;
                if(count<=((64u<<20)/sizeof(UINT32))/planes && context->bytes<=UINT32_MAX) try {
                    std::array<std::vector<UINT32>,2> offsets;
                    for(UINT plane=0;plane<planes;++plane) {
                        const auto& bounds=plane ? context->stencil : context->depth;
                        const UINT element=plane ? 1 : (context->stencil.bytes ? 4 : context->bytes_per_block);
                        const auto address=reinterpret_cast<Address>((*static_cast<void***>(context->typed_computers[plane]))[4]);
                        offsets[plane].resize(count);
                        for(UINT y=0;y<height;++y) for(UINT x=0;x<width;++x) for(UINT sample=0;sample<context->samples;++sample) {
                            const UINT64 relative=address(context->typed_computers[plane],0,0,x,y,0,sample);
                            if(relative>bounds.bytes || element>bounds.bytes-relative) return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
                            offsets[plane][(SIZE_T(y)*width+x)*context->samples+sample]=UINT32(bounds.offset+relative);
                        }
                    }
                    for(UINT plane=0;plane<planes;++plane)
                        if(context->depth_tiles[plane].initialize(offsets[plane],width,height,context->samples)) {
                            static std::atomic<UINT> observations{0};
                            if(graphics::diagnostics_enabled() && observations.fetch_add(1)<16)
                                std::fprintf(stderr,"xone-era: XG depth offsets verified 8x8 plane=%u samples=%u entries=%zu tiles=%zu\n",
                                    plane,context->samples,offsets[plane].size(),context->depth_tiles[plane].bases.size());
                            std::vector<UINT32>{}.swap(offsets[plane]);
                        }
                    context->depth_offsets=std::move(offsets);state=2;
                } catch(const std::bad_alloc&) {} // Keep the original getter when the cache cannot fit.
            } else if(state==0) state=1;
            if(state==2) tables=&context->depth_offsets;
        }
        // Validate every offset before touching the destination; cached offsets were validated at publication.
        for (UINT pass=0;pass<2;++pass) for (UINT plane=1;plane<(context->stencil.bytes ? 3u : 2u);++plane) {
            if(!pass && tables) continue;
            const auto& bounds = plane==1 ? context->depth : context->stencil;
            const UINT element = plane==1 ? (context->stencil.bytes ? 4 : context->bytes_per_block) : 1;
            const auto& tiles=context->depth_tiles[plane-1];
            if(pass && tables && !tiles.bases.empty()) {
                auto* destination=static_cast<BYTE*>(linear)+(plane==1 ? 0:4);
                auto* source=static_cast<BYTE*>(tiled);
                if(element==4)tiles.copy<4>(into_tiled,destination,source,width,height,context->samples,row_pitch,context->bytes_per_block,false);
                else if(element==2)tiles.copy<2>(into_tiled,destination,source,width,height,context->samples,row_pitch,context->bytes_per_block,false);
                else tiles.copy<1>(into_tiled,destination,source,width,height,context->samples,row_pitch,context->bytes_per_block,true);
                continue;
            }
            auto* typed = context->typed_computers[plane-1];
            const auto address = reinterpret_cast<Address>((*static_cast<void***>(typed))[4]);
            for (UINT y=0;y<height;++y) for (UINT x=0;x<width;++x) for (UINT sample=0;sample<context->samples;++sample) {
                UINT64 at;
                if(tables) at=(*tables)[plane-1][(SIZE_T(y)*width+x)*context->samples+sample];
                else {
                    const UINT64 relative = address(typed,0,0,x,y,0,sample);
                    if (relative>bounds.bytes || element>bounds.bytes-relative)
                        return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
                    at=bounds.offset+relative;
                }
                if (!pass) continue;
                auto* a = static_cast<unsigned char*>(linear)+SIZE_T(y)*row_pitch+(SIZE_T(x)*context->samples+sample)*context->bytes_per_block+(plane==1 ? 0 : 4);
                auto* b = static_cast<unsigned char*>(tiled)+at;
                std::memcpy(into_tiled ? b : a,into_tiled ? a : b,element);
                if (!into_tiled && plane==2) std::memset(a+1,0,3);
            }
        }
        if (any_cleared) {
            // Cleared tiles read DB_DEPTH_CLEAR; their base-plane bytes are stale.
            const UINT element=context->bytes_per_block;
            const UINT32 value32=clear->depth;const UINT16 value16=clear->depth ? 0xffffu : 0u;
            for (UINT ty=0;ty<(height+7)/8;++ty) for (UINT tx=0;tx<(width+7)/8;++tx) {
                UINT32 word;std::memcpy(&word,metadata+SIZE_T(htile_linear_p4_16x16_word(tx,ty,context->htile_pitch_tiles))*4,4);
                if (word!=cleared_tag) continue;
                for (UINT y=ty*8;y<(std::min)(ty*8+8,height);++y) for (UINT x=tx*8;x<(std::min)(tx*8+8,width);++x)
                    std::memcpy(static_cast<unsigned char*>(linear)+SIZE_T(y)*row_pitch+SIZE_T(x)*element,element==4 ? static_cast<const void*>(&value32) : &value16,element);
            }
        }
        if (into_tiled) for (SIZE_T at=0;at<context->htile.bytes;at+=4) {
            std::memcpy(metadata+at,&expanded,4);
        }
        return S_OK;
    }
    if (context->samples > 1) {
        // Original CopyInto/FromSubresource at 2b40/2fa0 hardcodes sample 0.
        // Slot 4 (2a70) accepts the sample index and returns its exact byte offset.
        using Address = UINT64 (*)(void*, UINT, UINT, UINT64, UINT, UINT, UINT);
        const auto address = reinterpret_cast<Address>((*static_cast<void***>(context->computer))[context->modern ? 6 : 4]);
        const std::vector<UINT32>* table=nullptr;
        {
            std::lock_guard lock(context->offsets_mutex);
            if(context->offsets_state.empty()) {
                context->offsets_state.assign(SIZE_T(context->mips)*context->arrays,0);
                context->offsets.resize(context->offsets_state.size());
            }
            auto& state=context->offsets_state[subresource];
            if(state==1) {
                state=3;
                const SIZE_T count=SIZE_T(width)*height*context->samples;
                SIZE_T cached=0;for(const auto& offsets:context->offsets)cached+=offsets.size();
                if(count<=((64u<<20)/sizeof(UINT32))-cached && context->bytes<=UINT32_MAX) try {
                    std::vector<UINT32> offsets(count);
                    for(UINT y=0;y<height;++y) for(UINT x=0;x<width;++x) for(UINT sample=0;sample<context->samples;++sample) {
                        const UINT64 at=address(context->computer,0,mip,x,y,subresource/context->mips,sample);
                        if(at>context->bytes || context->bytes-at<context->bytes_per_block)return E_INVALIDARG;
                        offsets[(SIZE_T(y)*width+x)*context->samples+sample]=UINT32(at);
                    }
                    context->offsets[subresource]=std::move(offsets);state=2;
                } catch(const std::bad_alloc&) {} // Keep the original getter when the bounded cache cannot fit.
            } else if(state==0)state=1;
            if(state==2)table=&context->offsets[subresource];
        }
        // Keep original per-sample addresses/bounds; specialize the same raw copies as the single-sample path.
        const auto transfer=[&]<UINT E>() -> HRESULT {
            const UINT element=E ? E:context->bytes_per_block;
            for(UINT y=0;y<height;++y)for(UINT x=0;x<width;++x)for(UINT sample=0;sample<context->samples;++sample) {
                const UINT64 offset=table ? (*table)[(SIZE_T(y)*width+x)*context->samples+sample] :
                    address(context->computer,0,mip,x,y,subresource/context->mips,sample);
                if(offset>context->bytes || context->bytes-offset<element)return E_INVALIDARG;
                auto* a=static_cast<unsigned char*>(linear)+SIZE_T(y)*row_pitch+(SIZE_T(x)*context->samples+sample)*element;
                auto* b=static_cast<unsigned char*>(tiled)+offset;
                std::memcpy(into_tiled ? b:a,into_tiled ? a:b,element);
            }
            return S_OK;
        };
        switch(context->bytes_per_block) {
        case 1:return transfer.template operator()<1>();
        case 2:return transfer.template operator()<2>();
        case 4:return transfer.template operator()<4>();
        case 8:return transfer.template operator()<8>();
        case 16:return transfer.template operator()<16>();
        default:return transfer.template operator()<0>();
        }
    }
    // Slots 5/6 at 180002b40/180002fa0: tiled destination / linear destination.
    using Copy = HRESULT (*)(void*, void*, UINT, UINT, const void*, UINT, UINT);
    const auto functions = *static_cast<void***>(context->computer);
    const auto copy = reinterpret_cast<Copy>(functions[context->modern ? (into_tiled ? 8 : 9) : (into_tiled ? 5 : 6)]);
    // The GPU may later take over copies that repeat, and asks verified_xg_offsets() for the address of each texel.
    const bool one_table=texel_table_fits(*context);
    if(one_table) try {
        std::lock_guard lock(context->offsets_mutex);
        if(context->offsets_state.empty()) {
            context->offsets_state.assign(1,texels_unseen);context->offsets.resize(1);
        }
        auto& state=context->offsets_state[0];
        const bool single_output=state==texels_unseen && into_tiled && context->bytes<=xg_offsets_budget &&
            UINT64(width)*height<=xg_offsets_budget/sizeof(UINT32) && repeated_xg_output(*context,0);
        if(single_output)state=texels_single_output;
        else if(state==texels_seen)state=texels_repeated;
        else if(state==texels_unseen)state=texels_seen;
    } catch(const std::bad_alloc&) {}
    // XG copies element by element, slowly. A surface keeps where its tiles are, which costs far less.
    const UINT columns=(width+context->block-1)/context->block;
    if(!context->volume && columns>=8 && rows>=8 && std::has_single_bit(context->bytes_per_block)) try {
        std::shared_ptr<const XgTileOffsets> tiles;
        {
            std::lock_guard lock(context->offsets_mutex);
            if(context->tiles.empty())context->tiles.resize(SIZE_T(context->mips)*context->arrays);
            auto& known=context->tiles[subresource];
            const XgOffsetsKey key{context->modern,context->descriptor,subresource,context->bytes};
            if(!known)known=known_tiles(key);
            if(!known) {
                using Address=UINT64(*)(void*,UINT,UINT,UINT64,UINT,UINT,UINT);
                const auto address=reinterpret_cast<Address>(functions[context->modern ? 6:4]);
                auto made=std::make_shared<XgTileOffsets>();
                (void)made->initialize([&](UINT x,UINT y){return address(context->computer,0,mip,x,y,subresource/context->mips,0);},
                    columns,rows,context->bytes_per_block,context->bytes);
                known=std::move(made);
                remember_tiles(key,known);
            }
            tiles=known;
        }
        if(!tiles->bases.empty()) {
            tiles->copy_rows(into_tiled,linear,tiled,columns,rows,row_pitch,context->bytes_per_block);
            return S_OK;
        }
    } catch(const std::bad_alloc&) {}
    const std::vector<UINT32>* table=nullptr;
    if(one_table) try {
        std::lock_guard lock(context->offsets_mutex);
        if(!context->offsets_state.empty() && verify_xg_offsets(*context))table=&context->offsets[0];
    } catch(const std::bad_alloc&) {}
    if (table) {
        const UINT element = context->bytes_per_block;
        auto* t = static_cast<unsigned char*>(tiled);
        for (UINT y = 0; y < height; ++y) {
            auto* row = static_cast<unsigned char*>(linear) + SIZE_T(y) * row_pitch;
            const UINT32* o = table->data() + SIZE_T(y) * width;
            // Constant-size copies inline; contiguous texels of one micro-tile row (8+ bytes) move together.
            const auto texels=[&]<UINT E>() {
                constexpr UINT K=2;
                for (UINT x=0;x<width;) {
                    bool run=x+K<=width;
                    for (UINT i=1;run && i<K;++i) run=o[x+i]==o[x]+i*E;
                    if (run) into_tiled ? std::memcpy(t+o[x],row+SIZE_T(x)*E,K*E) : std::memcpy(row+SIZE_T(x)*E,t+o[x],K*E);
                    else into_tiled ? std::memcpy(t+o[x],row+SIZE_T(x)*E,E) : std::memcpy(row+SIZE_T(x)*E,t+o[x],E);
                    x+=run ? K : 1;
                }
            };
            switch (element) {
            case 1: texels.template operator()<1>(); break;
            case 2: texels.template operator()<2>(); break;
            case 4: texels.template operator()<4>(); break;
            case 8: texels.template operator()<8>(); break;
            case 16: texels.template operator()<16>(); break;
            default:
                for (UINT x = 0; x < width; ++x) into_tiled ? std::memcpy(t + o[x], row + SIZE_T(x) * element, element)
                                                            : std::memcpy(row + SIZE_T(x) * element, t + o[x], element);
            }
        }
        return S_OK;
    }
    return copy(context->computer, into_tiled ? tiled : linear, 0, subresource,
                into_tiled ? linear : tiled, row_pitch, slice_pitch);
}
}

HRESULT graphics::texture_level_offset(const TitleTextureLayout& layout,UINT mip,UINT64& offset) {
    auto* context=static_cast<XgTextureContext*>(layout.context.get());
    if(!context || !context->computer || mip>=context->mips)return E_INVALIDARG;
    if(context->volume)return DXGI_ERROR_UNSUPPORTED;
    if(context->modern) { // its library describes levels in another way
        TitleTextureRange range;
        const HRESULT hr=layout.subresource_range ? layout.subresource_range(context,mip,&range):DXGI_ERROR_UNSUPPORTED;
        offset=range.offset;return hr;
    }
    std::array<BYTE,0xd40+16> raw;raw.fill(0x5a);
    const auto get_layout=reinterpret_cast<HRESULT(*)(void*,void*)>((*static_cast<void***>(context->computer))[2]);
    const HRESULT hr=get_layout(context->computer,raw.data());if(FAILED(hr))return hr;
    if(!std::all_of(raw.begin()+0xd40,raw.end(),[](BYTE value){return value==0x5a;}))return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    std::memcpy(&offset,raw.data()+64+mip*72+8,8);
    return offset<layout.bytes ? S_OK:DXGI_ERROR_UNSUPPORTED;
}
HRESULT graphics::rebase_texture_uav_descriptor(const TitleTextureLayout& layout,bool volume,UINT mip,UINT first,UINT count,std::array<UINT32,8>& descriptor) {
    auto* context=static_cast<XgTextureContext*>(layout.context.get());
    if(!context || !context->computer || mip>=context->mips || !count)return DXGI_ERROR_UNSUPPORTED;
    // UMD 11295 18009b2f0/18009a450 rebases UAV mips; SRV base/last-mip fields cannot describe this view.
    descriptor[1]&=0xfff000ffu;
    descriptor[3]&=~0xff000u;
    if(mip) {
        if(context->modern)return DXGI_ERROR_UNSUPPORTED;
        std::array<BYTE,0xd40+16> raw;raw.fill(0x5a);
        const auto get_layout=reinterpret_cast<HRESULT(*)(void*,void*)>((*static_cast<void***>(context->computer))[2]);
        const HRESULT hr=get_layout(context->computer,raw.data());if(FAILED(hr))return hr;
        if(!std::all_of(raw.begin()+0xd40,raw.end(),[](BYTE value){return value==0x5a;}))return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
        UINT planes=0,pitch=0,alignment=0,tile=0;UINT64 offset=0;
        std::memcpy(&planes,raw.data()+20,4);
        const auto* record=raw.data()+64+mip*72;
        std::memcpy(&offset,record+8,8);std::memcpy(&pitch,record+24,4);
        std::memcpy(&alignment,record+32,4);std::memcpy(&tile,record+64,4);
        if(planes!=1 || offset>=layout.bytes || (offset&255) || !pitch || pitch>16384 || !alignment || alignment>(1u<<21) ||
            (alignment&(alignment-1)) || tile>31)return DXGI_ERROR_UNSUPPORTED;
        const UINT width=(std::max)(1u,UINT(layout.resource_desc.Width)>>mip),height=(std::max)(1u,layout.resource_desc.Height>>mip);
        descriptor[0]+=UINT32(offset>>8);
        descriptor[2]=(descriptor[2]&0xf0000000u)|(width-1)|((height-1)<<14);
        descriptor[3]=(descriptor[3]&~0x1f00000u)|(tile<<20);
        descriptor[4]=(descriptor[4]&~0x7ffe000u)|((pitch-1)<<13);
        descriptor[7]=(descriptor[7]&~31u)|std::countr_zero(alignment);
        if(volume)descriptor[4]=(descriptor[4]&~0x1fffu)|((std::max)(1u,UINT(layout.resource_desc.DepthOrArraySize)>>mip)-1);
    }
    if(volume)descriptor[3]=(descriptor[3]&0x0fffffffu)|0xd0000000u;
    descriptor[5]=(descriptor[5]&~0x3ffffffu)|first|((first+count-1)<<13);
    return S_OK;
}
namespace {
HRESULT verified_xg_offsets(void* opaque,const UINT32** values,std::size_t* count) {
    if(!values || !count)return E_POINTER;*values=nullptr;*count=0;
    auto* context=static_cast<XgTextureContext*>(opaque);
    if(!context || context->volume || context->block!=1 || (context->bytes_per_block!=1 && context->bytes_per_block!=4) || context->samples!=1 ||
        context->mips!=1 || context->arrays!=1 || context->htile.bytes)return S_FALSE;
    std::lock_guard lock(context->offsets_mutex);
    if(context->offsets_state.empty() || context->offsets_state[0]<2)restore_xg_offsets(*context,0,true);
    if(context->offsets_state.empty())return S_FALSE;
    try {if(!verify_xg_offsets(*context))return S_FALSE;} catch(const std::bad_alloc&) {return S_FALSE;}
    *values=context->offsets[0].data();*count=context->offsets[0].size();return S_OK;
}
HRESULT verified_xg_sample_offsets(void* opaque,TitleTextureSampleOffsets* out) {
    if(!out)return E_POINTER;*out={};
    auto* context=static_cast<XgTextureContext*>(opaque);
    if(!context || context->modern || context->volume || context->mips!=1 || context->arrays!=1 || context->samples<2)return S_FALSE;
    std::lock_guard lock(context->offsets_mutex);
    const SIZE_T count=SIZE_T(context->width)*context->height*context->samples;
    if(!context->htile.bytes) {
        if(context->block!=1 || (context->bytes_per_block!=4 && context->bytes_per_block!=8) ||
            context->offsets_state.empty() || context->offsets_state[0]!=2 || context->offsets[0].size()!=count)return S_FALSE;
        out->planes[0]=context->offsets[0].data();out->count=count;
        out->element_bytes=context->bytes_per_block;out->depth_stencil=false;return S_OK;
    }
    if(context->bytes_per_block!=8 || !context->stencil.bytes)return S_FALSE;
    if(context->depth_offsets_state!=2 || context->depth_offsets[0].size()!=count || context->depth_offsets[1].size()!=count)return S_FALSE;
    out->planes={context->depth_offsets[0].data(),context->depth_offsets[1].data()};out->count=count;
    out->htile_offset=SIZE_T(context->htile.offset);out->htile_bytes=SIZE_T(context->htile.bytes);
    out->expanded_htile=0xfffff3ffu; // Same three-plane expansion as copy_xg_texture.
    return S_OK;
}
}
static HRESULT create_xg_texture_layout_impl(UINT width, UINT height, UINT depth, UINT mips, UINT arrays, DXGI_FORMAT format,
                                             UINT tile_mode, UINT bind_flags, UINT samples, TitleTextureLayout& out) {
    out = {};
    const auto module = xg_module.load();
    if (!module || !xg_initialized) return E_UNEXPECTED;
    if (!width || !height || width > 16384 || height > 16384 || !arrays || arrays > 2048) return E_INVALIDARG;
    if (depth > 2048 || (depth && (width > 2048 || height > 2048 || arrays != 1))) return E_INVALIDARG;
    const UINT levels = std::bit_width((std::max)((std::max)(width, height), depth));
    if (!mips) mips = levels;
    if (mips > levels || mips > 15) return E_INVALIDARG;
    if (!samples || samples > 8 || (samples & (samples - 1)) || (samples > 1 && (mips != 1 || depth))) return E_INVALIDARG;
    // 4x4 block formats (reference 1401ca160 keeps the native format); XG's own copy knows each block layout.
    // BC1/BC4 blocks are 8 bytes; BC2/BC3/BC5/BC6H/BC7 are 16.
    const UINT block_bytes = (format >= DXGI_FORMAT_BC1_TYPELESS && format <= DXGI_FORMAT_BC1_UNORM_SRGB) ||
        (format >= DXGI_FORMAT_BC4_TYPELESS && format <= DXGI_FORMAT_BC4_SNORM) ? 8 :
        (format >= DXGI_FORMAT_BC2_TYPELESS && format <= DXGI_FORMAT_BC3_UNORM_SRGB) ||
        (format >= DXGI_FORMAT_BC5_TYPELESS && format <= DXGI_FORMAT_BC5_SNORM) ||
        (format >= DXGI_FORMAT_BC6H_TYPELESS && format <= DXGI_FORMAT_BC7_UNORM_SRGB) ? 16 : 0;
    const bool bc7 = block_bytes != 0;
    const UINT snorm_bytes=format==DXGI_FORMAT_R8_SNORM ? 1:
        format==DXGI_FORMAT_R8G8_SNORM || format==DXGI_FORMAT_R16_SNORM ? 2:
        format==DXGI_FORMAT_R8G8B8A8_SNORM || format==DXGI_FORMAT_R16G16_SNORM ? 4:
        format==DXGI_FORMAT_R16G16B16A16_SNORM ? 8:0;
    if ((!bc7 && !snorm_bytes && format != DXGI_FORMAT_R8G8B8A8_UNORM && format != DXGI_FORMAT_R8G8B8A8_UNORM_SRGB &&
         format != DXGI_FORMAT_R8G8B8A8_TYPELESS && format != DXGI_FORMAT_R8G8B8A8_UINT &&
         format != DXGI_FORMAT_R10G10B10A2_UNORM && format != DXGI_FORMAT_R10G10B10A2_TYPELESS && format!=DXGI_FORMAT_R10G10B10A2_UINT &&
         format != DXGI_FORMAT_R11G11B10_FLOAT && format != DXGI_FORMAT_R8_UINT &&
         format != DXGI_FORMAT_R8_TYPELESS && format != DXGI_FORMAT_R8_UNORM && format != DXGI_FORMAT_A8_UNORM &&
         format != DXGI_FORMAT_R16G16B16A16_FLOAT && format != DXGI_FORMAT_R16G16_FLOAT && format != DXGI_FORMAT_R32G32B32A32_FLOAT &&
         format != DXGI_FORMAT_R16_TYPELESS && format != DXGI_FORMAT_R16_UNORM && format != DXGI_FORMAT_R8G8_UNORM &&
         format != DXGI_FORMAT_B8G8R8A8_UNORM && format != DXGI_FORMAT_B8G8R8A8_UNORM_SRGB && format != DXGI_FORMAT_R32_FLOAT && format != DXGI_FORMAT_R32_UINT &&
         format != DXGI_FORMAT_B5G6R5_UNORM &&
         format != DXGI_FORMAT_R32G8X24_TYPELESS && format!=DXGI_FORMAT_R32_TYPELESS) ||
        ((depth || samples > 1) && bc7) || (samples>1 && snorm_bytes)) return DXGI_ERROR_UNSUPPORTED;
    if (samples > 1 && format == DXGI_FORMAT_R8_UINT) return DXGI_ERROR_UNSUPPORTED;
    if (format == DXGI_FORMAT_B5G6R5_UNORM && (!xg_modern || samples != 1)) return DXGI_ERROR_UNSUPPORTED;
    try {
        auto context = std::make_shared<XgTextureContext>();
        context->modern = xg_modern;
        if (context->modern && depth) return DXGI_ERROR_UNSUPPORTED; // The volume ABI is separately revision-bound.
        context->module = module; context->width = width; context->height = height;
        context->mips = mips; context->arrays = arrays; context->block = bc7 ? 4 : 1; context->bytes_per_block = bc7 ? block_bytes : 4;
        if (format == DXGI_FORMAT_R8_UINT || format==DXGI_FORMAT_R8_UNORM || format==DXGI_FORMAT_R8_TYPELESS || format==DXGI_FORMAT_A8_UNORM) context->bytes_per_block = 1;
        if (format == DXGI_FORMAT_B5G6R5_UNORM) context->bytes_per_block = 2;
        if (format == DXGI_FORMAT_R16_TYPELESS || format==DXGI_FORMAT_R16_UNORM) context->bytes_per_block=2;
        if (format == DXGI_FORMAT_R32G8X24_TYPELESS) context->bytes_per_block = 8;
        if (format == DXGI_FORMAT_R16G16B16A16_FLOAT) context->bytes_per_block = 8;
        if (format == DXGI_FORMAT_R32G32B32A32_FLOAT) context->bytes_per_block = 16; // Reference 1401ca160 preserves the native format.
        if (snorm_bytes) context->bytes_per_block=snorm_bytes;
        context->samples = samples; context->volume = depth != 0;
        // 180052210 constructs the 60-byte XG descriptor independently of the
        // 52-byte public texture descriptor. Single-sample, default SRV storage.
        if (!depth && tile_mode == UINT_MAX) {
            if (format==DXGI_FORMAT_R32_TYPELESS || format==DXGI_FORMAT_R32G8X24_TYPELESS || format==DXGI_FORMAT_R16_TYPELESS) {
                if (context->modern) return DXGI_ERROR_UNSUPPORTED;
                // 11295 180001350 consumes scalar argument 5 and writes modes
                // through arguments 7/8. Other scalar arguments are unused.
                using OptimalDepth=void(*)(UINT,UINT,UINT,UINT,UINT,UINT,UINT*,UINT*);
                const auto optimal=reinterpret_cast<OptimalDepth>(module->find_export("XGComputeOptimalDepthStencilTileModes"));
                if (!optimal) return E_NOINTERFACE;
                UINT stencil_mode=UINT_MAX;
                optimal(0,0,0,0,samples,0,&tile_mode,&stencil_mode);
                if (tile_mode>=32 || (format==DXGI_FORMAT_R32G8X24_TYPELESS && tile_mode!=stencil_mode)) return DXGI_ERROR_UNSUPPORTED;
            } else {
                using Optimal = UINT (*)(UINT, DXGI_FORMAT, UINT, UINT, UINT, UINT, UINT, UINT);
                const auto optimal = reinterpret_cast<Optimal>(module->find_export("XGComputeOptimalTileMode"));
                if (!optimal) return E_NOINTERFACE;
                tile_mode = optimal(3, format, width, height, 1, samples, bind_flags, 0);
            }
            if (tile_mode == UINT_MAX) return DXGI_ERROR_UNSUPPORTED;
        }
        // Approved expanded canonical image: host render-target capabilities
        // remain below; Xbox auxiliary compression planes are not fabricated.
        std::array<UINT, 15> desc{width, height, mips, arrays, static_cast<UINT>(format), samples, 0, 0, 0, 0, 0, 0, 0, tile_mode, 0};
        // Original 180052210 carries the depth bind into XG. Omitting it yields
        // E_INVALIDARG and conceals the real three-plane depth/stencil contract.
        if (format == DXGI_FORMAT_R32G8X24_TYPELESS || format==DXGI_FORMAT_R32_TYPELESS || format==DXGI_FORMAT_R16_TYPELESS) desc[8] = D3D11_BIND_DEPTH_STENCIL;
        if (depth) {
            // Original 180052210: 52-byte volume descriptor; tile mode at +44.
            using Optimal = UINT (*)(UINT, DXGI_FORMAT, UINT, UINT, UINT, UINT, UINT, UINT);
            const auto optimal = reinterpret_cast<Optimal>(module->find_export("XGComputeOptimalTileMode"));
            if (!optimal) return E_NOINTERFACE;
            if (tile_mode == UINT_MAX) tile_mode = optimal(4, format, width, height, depth, 1, bind_flags, 0);
            if (tile_mode == UINT_MAX) return DXGI_ERROR_UNSUPPORTED;
            desc = {width, height, depth, mips, static_cast<UINT>(format), 0, 0, 0, 0, 0, 0, tile_mode, 0, 0, 0};
        }
        using Create = HRESULT (*)(const void*, void**);
        const auto create = reinterpret_cast<Create>(module->find_export(depth ? "XGCreateTexture3DComputer" : "XGCreateTexture2DComputer"));
        if (!create) return E_NOINTERFACE;
        HRESULT hr = create(desc.data(), &context->computer);
        if (FAILED(hr)) return hr;
        if (!context->computer) return E_UNEXPECTED;
        context->descriptor=desc;
        const SIZE_T layout_bytes = context->modern ? 0x1740 : 0xd40;
        std::vector<std::uint8_t> layout_storage(layout_bytes + 16,0x5a);
        auto* layout = layout_storage.data();
        using GetLayout = HRESULT (*)(void*, void*);
        const auto get_layout = reinterpret_cast<GetLayout>((*static_cast<void***>(context->computer))[2]);
        hr = get_layout(context->computer, layout);
        if (FAILED(hr)) return hr;
        if (!std::all_of(layout_storage.begin()+layout_bytes,layout_storage.end(),[](auto byte){return byte==0x5a;}))
            return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
        UINT64 bytes = 0, alignment = 0;
        UINT mip_count = 0, plane_count = 0;
        std::memcpy(&bytes, layout, 8); std::memcpy(&alignment, layout + 8, 8);
        std::memcpy(&mip_count, layout + 16, 4); std::memcpy(&plane_count, layout + 20, 4);
        const bool depth_stencil = !context->modern && format==DXGI_FORMAT_R32G8X24_TYPELESS &&
            (samples==4 || samples==1) && arrays==1 && mips==1 && plane_count==3;
        const bool depth_only = !context->modern && (format==DXGI_FORMAT_R32_TYPELESS || (format==DXGI_FORMAT_R16_TYPELESS && samples==1)) &&
            arrays==1 && mips==1 && plane_count==2;
        const bool depth_planes=depth_stencil || depth_only;
        if (!bytes || bytes > (1ull << 30) || !alignment || alignment > (1u << 21) || (alignment & (alignment - 1)) ||
            mip_count != mips || (plane_count != 1 && !depth_planes)) {
            if (stop_on_missing_service()) std::fprintf(stderr, "xone-era: unsupported XG layout header size %llu alignment %llu mips %u planes %u\n",
                static_cast<unsigned long long>(bytes), static_cast<unsigned long long>(alignment), mip_count, plane_count);
            return DXGI_ERROR_UNSUPPORTED;
        }
        std::array<std::array<UINT32,8>,2> typed_descriptors{};
        if (depth_planes) {
            for (UINT plane=0;plane<plane_count;++plane) {
                const auto* record=layout+24+plane*0x460;
                UINT usage=0,element=0; UINT64 size=0,offset=0;
                std::memcpy(&usage,record,4); std::memcpy(&size,record+8,8);
                std::memcpy(&offset,record+16,8); std::memcpy(&element,record+32,4);
                if (usage!=(plane==0 ? 4u : plane==1 ? 7u : 8u) || !size || offset>bytes || size>bytes-offset ||
                    (plane && element!=(plane==1 ? (format==DXGI_FORMAT_R16_TYPELESS ? 2u : 4u) : 1u)) || (!plane && size%4)) return DXGI_ERROR_UNSUPPORTED;
                auto& target=plane==0 ? context->htile : plane==1 ? context->depth : context->stencil;
                target={offset,size};
            }
            if (context->htile.offset+context->htile.bytes>context->depth.offset ||
                (depth_stencil && context->depth.offset+context->depth.bytes>context->stencil.offset)) return DXGI_ERROR_UNSUPPORTED;
            for (UINT plane=0;plane<plane_count-1;++plane) {
                auto typed_desc=desc;
                typed_desc[4]=plane==0 ? (format==DXGI_FORMAT_R16_TYPELESS ? DXGI_FORMAT_R16_UNORM : DXGI_FORMAT_R32_FLOAT) : DXGI_FORMAT_R8_UINT; typed_desc[8]=0;
                auto*& typed=context->typed_computers[plane];
                hr=create(typed_desc.data(),&typed);
                if (FAILED(hr)) return hr;
                if (!typed) return E_UNEXPECTED;
                std::array<unsigned char,0xd40+16> typed_layout;
                typed_layout.fill(0x5a);
                hr=reinterpret_cast<GetLayout>((*static_cast<void***>(typed))[2])(typed,typed_layout.data());
                if (FAILED(hr)) return hr;
                const auto& physical=plane==0 ? context->depth : context->stencil;
                UINT64 typed_bytes=0,typed_offset=0; UINT typed_planes=0;
                std::memcpy(&typed_bytes,typed_layout.data(),8); std::memcpy(&typed_planes,typed_layout.data()+20,4);
                std::memcpy(&typed_offset,typed_layout.data()+24+16,8);
                if (typed_bytes!=physical.bytes || typed_planes!=1 || typed_offset || physical.offset%256 ||
                    !std::all_of(typed_layout.begin()+0xd40,typed_layout.end(),[](auto x){return x==0x5a;})) return DXGI_ERROR_UNSUPPORTED;
                auto& descriptor=typed_descriptors[plane];
                std::memcpy(descriptor.data(),static_cast<unsigned char*>(typed)+0x10,sizeof descriptor);
                const UINT type=descriptor[3]>>28;
                if ((samples>1 ? (type!=14 && type!=15) : (type!=9 && type!=13)) || ((descriptor[3]>>16)&15)!=UINT(std::countr_zero(samples)))
                    return DXGI_ERROR_UNSUPPORTED;
                descriptor[0]+=static_cast<UINT32>(physical.offset>>8);
            }
            if (depth_only && samples==1) {
                // XG 11295 depth-plane record (computer+0xd8+plane*0x1c18): +0x18 pipes, +0x15c PIPE_CONFIG.
                const auto* record=static_cast<const unsigned char*>(context->computer)+0xd8+0x1c18;
                UINT pipes=0,pipe_config=0;std::memcpy(&pipes,record+0x18,4);std::memcpy(&pipe_config,record+0x15c,4);
                // UMD 11295 18009de20: LINEAR when width*height/4 <= 0x80000 for one slice; size = tiles of
                // width aligned to 128 and height to 64, 4 bytes each, rounded to 16 KiB.
                const UINT pitch=(width+127)&~127u,rows=(height+63)&~63u;
                const UINT64 umd_bytes=((UINT64(pitch/8)*(rows/8)*4)+0x3fff)&~UINT64(0x3fff);
                if (pipes==4 && pipe_config==5 && UINT64(width)*height/4<=0x80000 && pitch==((width+31)&~31u) &&
                    context->htile.bytes==umd_bytes)
                    context->htile_pitch_tiles=pitch/8;
            }
        }
        out.bytes = static_cast<SIZE_T>(bytes); out.alignment = static_cast<SIZE_T>(alignment);
        out.tile_mode=tile_mode;
        context->bytes = out.bytes;
        out.resource_desc.Dimension = depth ? D3D12_RESOURCE_DIMENSION_TEXTURE3D : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        out.resource_desc.Width = width; out.resource_desc.Height = height;
        out.resource_desc.DepthOrArraySize = static_cast<UINT16>(depth ? depth : arrays); out.resource_desc.MipLevels = static_cast<UINT16>(mips);
        out.resource_desc.Format = format; out.resource_desc.SampleDesc.Count = samples;
        // Reference 1401c6e80/1401c6f00 preserves the requested count and selects the standard host pattern.
        out.resource_desc.SampleDesc.Quality = samples>1 ? UINT_MAX : 0;
        if (format==DXGI_FORMAT_R16G16B16A16_FLOAT && samples>1) out.resource_desc.Format=DXGI_FORMAT_R16G16B16A16_TYPELESS;
        if (bind_flags & D3D11_BIND_UNORDERED_ACCESS) out.resource_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (bind_flags & D3D11_BIND_RENDER_TARGET) out.resource_desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        if (bind_flags & D3D11_BIND_DEPTH_STENCIL) out.resource_desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        if (depth_planes) {
            out.guest_descriptor=typed_descriptors[0]; out.stencil_descriptor=typed_descriptors[1];
        } else std::memcpy(out.guest_descriptor.data(), static_cast<unsigned char*>(context->computer) + 0x10, sizeof out.guest_descriptor);
        out.context = std::move(context); out.copy = &copy_xg_texture;out.offsets=&verified_xg_offsets;
        out.subresource_range=&xg_subresource_range;
        out.sample_offsets=&verified_xg_sample_offsets;
        out.demand_coherence=true;
        return S_OK;
    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
}

HRESULT create_xg_texture_layout(UINT width, UINT height, UINT mips, UINT arrays, DXGI_FORMAT format,
                                 UINT tile_mode, TitleTextureLayout& out, UINT bind_flags, UINT samples) {
    // As D32 below: legacy XG lays out D32S8 as the typeless HTILE+depth+stencil planes.
    if (format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT) {
        out = {};
        if (xg_modern || !(bind_flags & D3D11_BIND_DEPTH_STENCIL) || (bind_flags & ~(D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE)))
            return DXGI_ERROR_UNSUPPORTED;
        return create_xg_texture_layout_impl(width,height,0,mips,arrays,DXGI_FORMAT_R32G8X24_TYPELESS,tile_mode,bind_flags,samples,out);
    }
    if (format == DXGI_FORMAT_D32_FLOAT) {
        out = {};
        if (!xg_modern && (bind_flags & D3D11_BIND_DEPTH_STENCIL) && !(bind_flags & ~(D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE)))
            // XG 11295 lays out D32 exactly as R32_TYPELESS depth (verified byte-for-byte in tests):
            // the approved HTILE+depth planes with a typeless native resource.
            return create_xg_texture_layout_impl(width,height,0,mips,arrays,DXGI_FORMAT_R32_TYPELESS,tile_mode,bind_flags,samples,out);
        if (!xg_modern || samples != 1 || arrays != 1 || mips != 1 || !(bind_flags & D3D11_BIND_DEPTH_STENCIL) ||
            (bind_flags & ~(D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE))) return DXGI_ERROR_UNSUPPORTED;
        // Approved expanded depth image: R32_FLOAT canonical bits, with a real
        // typeless native resource for D32 DSV / R32 SRV interpretations.
        const HRESULT hr = create_xg_texture_layout_impl(width,height,0,mips,arrays,DXGI_FORMAT_R32_FLOAT,tile_mode,
            D3D11_BIND_SHADER_RESOURCE,1,out);
        if (FAILED(hr)) return hr;
        out.resource_desc.Format = DXGI_FORMAT_R32_TYPELESS;
        out.resource_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        return S_OK;
    }
    if (bind_flags & ~(D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_RENDER_TARGET | D3D11_BIND_DEPTH_STENCIL)) return DXGI_ERROR_UNSUPPORTED;
    return create_xg_texture_layout_impl(width, height, 0, mips, arrays, format, tile_mode, bind_flags, samples, out);
}
HRESULT create_xg_texture3d_layout(UINT width, UINT height, UINT depth, UINT mips, DXGI_FORMAT format,
                                  UINT bind_flags, TitleTextureLayout& out, UINT tile_mode) {
    if (!depth) return E_INVALIDARG;
    if (bind_flags & ~(D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS)) return DXGI_ERROR_UNSUPPORTED;
    return create_xg_texture_layout_impl(width, height, depth, mips, 1, format, tile_mode, bind_flags, 1, out);
}
}
