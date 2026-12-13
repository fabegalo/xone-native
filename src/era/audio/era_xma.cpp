// SPDX-License-Identifier: BSD-3-Clause
#include "era_xma.h"
#include "../../platform/file_path.h"
#include "../../content/sha256.h"
#include <wrl/wrappers/corewrappers.h>
#include <array>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <new>
#include <type_traits>

namespace xboxone::era {
namespace {
struct Codec {
    HMODULE util=nullptr,codec=nullptr;
    void* (*find)(int)=nullptr;
    void* (*allocate)(const void*)=nullptr;
    int (*open)(void*,const void*,void*)=nullptr;
    void (*free_context)(void**)=nullptr;
    int (*send)(void*,const void*)=nullptr;
    int (*receive)(void*,void*)=nullptr;
    void* (*packet_alloc)()=nullptr;
    void (*packet_free)(void**)=nullptr;
    int (*new_packet)(void*,int)=nullptr;
    void (*packet_unref)(void*)=nullptr;
    void* (*frame_alloc)()=nullptr;
    void (*frame_free)(void**)=nullptr;
    void (*frame_unref)(void*)=nullptr;
    void* (*mallocz)(SIZE_T)=nullptr;
    void (*channels)(void*,int)=nullptr;
    HRESULT status=E_NOTIMPL;
    // Keep the two verified modules pinned while any session/worker may destroy a decoder.
};
HRESULT verify(const std::filesystem::path& path,const char* expected) {
    Microsoft::WRL::Wrappers::FileHandle file(CreateFileW(detail::file_path(path).c_str(),GENERIC_READ,FILE_SHARE_READ,nullptr,OPEN_EXISTING,0,nullptr));
    if(!file.IsValid())return HRESULT_FROM_WIN32(GetLastError());
    detail::Sha256 hash;std::array<std::uint8_t,65536> buffer{};DWORD count=0;
    while(ReadFile(file.Get(),buffer.data(),DWORD(buffer.size()),&count,nullptr)) {
        if(!count)return hash.finish()==expected ? S_OK:HRESULT_FROM_WIN32(ERROR_CRC);
        hash.update(std::span(buffer.data(),count));
    }
    return HRESULT_FROM_WIN32(GetLastError());
}
Codec& api() {
    static Codec c;
    static const bool loaded=[&] {
        std::wstring path(32768,L'\0');const auto size=GetModuleFileNameW(nullptr,path.data(),DWORD(path.size()));
        if(!size || size==path.size()){c.status=E_FAIL;return true;}path.resize(size);
        const auto folder=std::filesystem::path(path).parent_path();
        c.status=verify(folder/L"avutil-60.dll","22a5a7c70ec3541ad5e50aa973c438b66de4516002c90e1caa396ef29e4153af");
        if(FAILED(c.status))return true;
        c.status=verify(folder/L"avcodec-62.dll","c439b47af4780a800ff20379bb313d0fd2902e8cadacaafacdb81813311394c7");
        if(FAILED(c.status))return true;
        c.util=LoadLibraryExW(detail::file_path(folder/L"avutil-60.dll").c_str(),nullptr,LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR|LOAD_LIBRARY_SEARCH_SYSTEM32);
        if(!c.util){c.status=HRESULT_FROM_WIN32(GetLastError());return true;}
        c.codec=LoadLibraryExW(detail::file_path(folder/L"avcodec-62.dll").c_str(),nullptr,LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR|LOAD_LIBRARY_SEARCH_SYSTEM32);
        if(!c.codec){c.status=HRESULT_FROM_WIN32(GetLastError());return true;}
        const auto bind=[](HMODULE module,const char* name,auto& out){out=reinterpret_cast<std::remove_reference_t<decltype(out)>>(GetProcAddress(module,name));return out!=nullptr;};
        bool good=true;
#define BIND(module,member,name) good=bind(c.module,name,c.member)&&good
        BIND(codec,find,"avcodec_find_decoder");BIND(codec,allocate,"avcodec_alloc_context3");BIND(codec,open,"avcodec_open2");
        BIND(codec,free_context,"avcodec_free_context");BIND(codec,send,"avcodec_send_packet");BIND(codec,receive,"avcodec_receive_frame");
        BIND(codec,packet_alloc,"av_packet_alloc");BIND(codec,packet_free,"av_packet_free");BIND(codec,new_packet,"av_new_packet");BIND(codec,packet_unref,"av_packet_unref");
        BIND(util,frame_alloc,"av_frame_alloc");BIND(util,frame_free,"av_frame_free");BIND(util,frame_unref,"av_frame_unref");
        BIND(util,mallocz,"av_mallocz");BIND(util,channels,"av_channel_layout_default");
#undef BIND
        c.status=good ? S_OK:HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);return true;
    }();
    (void)loaded;return c;
}
template<class T> T read(const void* memory,SIZE_T offset){T value{};std::memcpy(&value,static_cast<const BYTE*>(memory)+offset,sizeof value);return value;}
template<class T> void write(void* memory,SIZE_T offset,T value){std::memcpy(static_cast<BYTE*>(memory)+offset,&value,sizeof value);}
}
struct XmaDecoder::State {
    Codec* api=nullptr;
    void* context=nullptr;void* packet=nullptr;void* frame=nullptr;
    UINT channels=0;
    ~State(){if(context)api->free_context(&context);if(packet)api->packet_free(&packet);if(frame)api->frame_free(&frame);}
};
XmaDecoder::XmaDecoder()=default;
XmaDecoder::~XmaDecoder()=default;
HRESULT xma_seek_frames(std::span<const BYTE> packet,UINT bit_offset,UINT& frames) {
    // Reference 140550c20: 15-bit MSB-first frame lengths, bounded by the packet's frame count.
    if(packet.size()!=2048 || bit_offset<32 || bit_offset>=16384)return E_INVALIDARG;
    UINT position=32+(((UINT(packet[0])<<16|UINT(packet[1])<<8|packet[2])>>3)&0x7fff),count=0;
    while(position<bit_offset && count<(UINT(packet[0])>>2)) {
        if(position>16384-15)return E_INVALIDARG;
        UINT length=0;
        for(UINT bit=position;bit<position+15;++bit)length=(length<<1)|((packet[bit/8]>>(7-(bit&7)))&1);
        if(length<15 || length>16384-position)return E_INVALIDARG;
        position+=length;++count;
    }
    if(position!=bit_offset)return E_INVALIDARG;
    frames=count;return S_OK;
}
HRESULT XmaDecoder::initialize(UINT channels,UINT rate) try {
    if((channels!=1 && channels!=2) || (rate!=24000 && rate!=32000 && rate!=44100 && rate!=48000))return E_INVALIDARG;
    auto& c=api();if(FAILED(c.status))return c.status;
    const auto* decoder=c.find(0x15050);if(!decoder)return E_NOTIMPL;
    auto next=std::make_unique<State>();next->api=&c;next->channels=channels;
    next->context=c.allocate(decoder);next->packet=c.packet_alloc();next->frame=c.frame_alloc();
    if(!next->context || !next->packet || !next->frame)return E_OUTOFMEMORY;
    // Exact pinned x64 ABI, reference 1404937e0. No unverified major/minor build reaches these fields.
    c.channels(static_cast<BYTE*>(next->context)+0x160,channels);
    write(next->context,0x158,rate);write(next->context,0x17c,UINT{2048});
    auto* extra=static_cast<BYTE*>(c.mallocz(34+64));if(!extra)return E_OUTOFMEMORY;
    extra[0]=1;extra[2]=channels==2 ? 3:4;extra[11]=0x80;extra[31]=4;
    write(next->context,0x48,extra);write(next->context,0x50,UINT{34});
    write(next->context,0x44,read<UINT>(next->context,0x44)|0x20000000u);
    const int result=c.open(next->context,decoder,nullptr);if(result<0)return result==-12 ? E_OUTOFMEMORY:E_INVALIDARG;
    state=std::move(next);return S_OK;
} catch(const std::bad_alloc&){return E_OUTOFMEMORY;}
HRESULT XmaDecoder::decode(std::span<const BYTE> packet,std::vector<std::int16_t>& pcm) try {
    if(!state || packet.size()!=2048)return E_INVALIDARG;
    auto& s=*state;auto& c=*s.api;
    c.packet_unref(s.packet);const auto allocated=c.new_packet(s.packet,2048);if(allocated<0)return E_OUTOFMEMORY;
    std::memcpy(read<void*>(s.packet,0x18),packet.data(),packet.size());
    const auto sent=c.send(s.context,s.packet);c.packet_unref(s.packet);
    if(sent<0)return sent==-12 ? E_OUTOFMEMORY:S_FALSE;
    std::vector<std::int16_t> result;
    for(;;) {
        const int received=c.receive(s.context,s.frame);
        if(received==-11 || received==-0x20464f45)break;
        if(received<0)return received==-12 ? E_OUTOFMEMORY:S_FALSE;
        const int count=read<int>(s.frame,0x70),format=read<int>(s.frame,0x74),channels=read<int>(s.frame,0x184);
        if(format!=8 || channels!=int(s.channels) || count<0 || count>65536 || SIZE_T(count)*channels>131072-result.size()){c.frame_unref(s.frame);return E_NOTIMPL;}
        auto** planes=read<const float**>(s.frame,0x60);
        const auto start=result.size();result.resize(start+SIZE_T(count)*channels);
        for(int i=0;i<count;++i)for(int channel=0;channel<channels;++channel)
            result[start+SIZE_T(i)*channels+channel]=std::int16_t(int(std::fmin(32767.f,std::fmax(-32768.f,planes[channel][i]*32768.f))));
        c.frame_unref(s.frame);
    }
    pcm=std::move(result);return S_OK;
} catch(const std::bad_alloc&){return E_OUTOFMEMORY;}
}
