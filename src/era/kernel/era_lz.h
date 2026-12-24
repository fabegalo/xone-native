// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <Windows.h>
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>
#include <new>

namespace xboxone::era {
// Reference 14020daf0: zlib header, complete DEFLATE stream, Adler-32 and 256 MiB output bound.
inline HRESULT decode_dma_lz(std::span<const std::uint8_t> input,std::vector<std::uint8_t>& output) try {
    constexpr auto invalid=HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    if(input.size()<6 || (input[0]&15)!=8 || (input[0]>>4)>7 ||
       ((unsigned(input[0])*256+input[1])%31) || (input[1]&32)) return invalid;
    // Streams of a loading title hold tens of megabytes: bits are taken many at a time, and most symbols from a table.
    struct Bits {
        std::span<const std::uint8_t> bytes;
        std::size_t at=0;
        std::uint64_t ahead=0; // read, not taken
        unsigned bits=0;       // of those; never more than the stream has
        void fill() { // at least 56, or all that is left
            if(bytes.size()-at>=8) {
                std::uint64_t next;std::memcpy(&next,bytes.data()+at,8);
                ahead|=next<<bits;at+=(63-bits)>>3;bits|=56;
            } else while(bits<=56 && at<bytes.size()) {ahead|=std::uint64_t(bytes[at++])<<bits;bits+=8;}
        }
        void drop(unsigned count) {ahead>>=count;bits-=count;}
        bool take(unsigned count,unsigned& value) { // without filling
            if(count>bits)return false;
            value=unsigned(ahead&((std::uint64_t(1)<<count)-1));drop(count);
            return true;
        }
        bool read(unsigned count,unsigned& value) {
            if(count>bits)fill();
            return take(count,value);
        }
        void align() { // to the next byte, and nothing read ahead
            at-=bits/8;ahead=0;bits=0;
        }
    } bits{input.subspan(2,input.size()-6)};
    constexpr unsigned quick_bits=10;
    struct Tree {
        std::array<unsigned,16> counts{};
        std::array<unsigned,288> symbols{};
        std::array<std::uint16_t,1u<<quick_bits> quick{}; // by the bits ahead: a symbol and its length; none for longer codes
        bool build(std::span<const unsigned> lengths,bool codes=false) {
            counts.fill(0);
            for(auto length:lengths){if(length>15)return false;++counts[length];}
            int remaining=1;
            for(unsigned i=1;i<=15;++i){remaining=remaining*2-int(counts[i]);if(remaining<0)return false;}
            // Incomplete literal/distance alphabets are valid only for one one-bit code (or no distance codes).
            if(remaining && (codes || lengths.size()-counts[0]>1 || (lengths.size()!=counts[0] && counts[1]!=1)))return false;
            std::array<unsigned,16> next{};
            for(unsigned i=1;i<15;++i)next[i+1]=next[i]+counts[i];
            for(unsigned i=0;i<lengths.size();++i)if(lengths[i])symbols[next[lengths[i]]++]=i;
            quick.fill(0);
            for(unsigned length=1,code=0,index=0;length<=quick_bits;++length,code<<=1)
                for(unsigned i=0;i<counts[length];++i,++code,++index) {
                    unsigned reversed=0; // codes start with their highest bit
                    for(unsigned bit=0;bit<length;++bit)reversed|=((code>>bit)&1)<<(length-1-bit);
                    for(unsigned at=reversed;at<quick.size();at+=1u<<length)quick[at]=std::uint16_t(symbols[index]<<4|length);
                }
            return true;
        }
        bool decode(Bits& bits,unsigned& symbol) const { // the caller filled them
            if(const unsigned known=quick[bits.ahead&(quick.size()-1)]) {
                if((known&15)>bits.bits)return false;
                bits.drop(known&15);symbol=known>>4;
                return true;
            }
            unsigned code=0,first=0,index=0,bit=0;
            for(unsigned length=1;length<=15;++length) {
                if(!bits.take(1,bit))return false;
                code|=bit;
                if(code>=first && code-first<counts[length]){symbol=symbols[index+code-first];return true;}
                index+=counts[length];first=(first+counts[length])<<1;code<<=1;
            }
            return false;
        }
    } literals,distances;
    std::vector<std::uint8_t> decoded; // with room to spare
    std::size_t used=0;
    constexpr std::size_t maximum=256u<<20,spare=512;
    const auto room=[&](std::size_t more) {if(decoded.size()-used<more+spare)decoded.resize((std::max)(decoded.size()*2,used+more+spare));};
    room(input.size()*3);
    constexpr unsigned length_base[]{3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258};
    constexpr unsigned length_extra[]{0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0};
    constexpr unsigned distance_base[]{1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,4097,6145,8193,12289,16385,24577};
    constexpr unsigned distance_extra[]{0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13};
    unsigned final=0;
    do {
        unsigned type=0;
        if(!bits.read(1,final) || !bits.read(2,type))return invalid;
        if(type==0) {
            bits.align();unsigned count=0,inverse=0;
            if(!bits.read(16,count) || !bits.read(16,inverse) || (count^inverse)!=65535 ||
               (bits.align(),count>bits.bytes.size()-bits.at) || count>maximum-used)return invalid;
            room(count);
            if(count)std::memcpy(decoded.data()+used,bits.bytes.data()+bits.at,count);
            used+=count;bits.at+=count;
            continue;
        }
        if(type==3)return invalid;
        std::array<unsigned,320> lengths{};
        unsigned literal_count=288,distance_count=32;
        if(type==1) {
            for(unsigned i=0;i<288;++i)lengths[i]=i<144 ? 8 : i<256 ? 9 : i<280 ? 7 : 8;
            for(unsigned i=288;i<320;++i)lengths[i]=5;
        } else {
            unsigned a=0,b=0,c=0;
            if(!bits.read(5,a) || !bits.read(5,b) || !bits.read(4,c) || a>29)return invalid;
            literal_count=a+257;distance_count=b+1;
            // Code-length order from the DEFLATE format (nineteen symbols).
            constexpr unsigned code_order[]{16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15};
            std::array<unsigned,19> code_lengths{};
            for(unsigned i=0;i<c+4;++i)if(!bits.read(3,code_lengths[code_order[i]]))return invalid;
            Tree codes;if(!codes.build(code_lengths,true))return invalid;
            for(unsigned i=0;i<literal_count+distance_count;) {
                unsigned value=0,extra=0;
                bits.fill();
                if(!codes.decode(bits,value))return invalid;
                if(value<16){lengths[i++]=value;continue;}
                if(value==16 && !i)return invalid;
                if(!bits.read(value==16 ? 2 : value==17 ? 3 : 7,extra))return invalid;
                const unsigned repeat=extra+(value==18 ? 11 : 3);
                if(repeat>literal_count+distance_count-i)return invalid;
                const unsigned length=value==16 ? lengths[i-1] : 0;
                for(unsigned j=0;j<repeat;++j)lengths[i++]=length;
            }
        }
        if(!lengths[256] || !literals.build(std::span(lengths.data(),literal_count)) ||
           !distances.build(std::span(lengths.data()+literal_count,distance_count)))return invalid;
        for(;;) {
            unsigned symbol=0;
            bits.fill(); // enough for a length and a distance: 15+5+15+13
            if(!literals.decode(bits,symbol))return invalid;
            if(symbol==256)break;
            room(0);
            if(symbol<256) {
                if(used==maximum)return invalid;
                decoded[used++]=std::uint8_t(symbol);continue;
            }
            if(symbol>285)return invalid;
            unsigned extra=0;
            if(!bits.take(length_extra[symbol-257],extra))return invalid;
            const unsigned count=length_base[symbol-257]+extra;
            if(!distances.decode(bits,symbol) || symbol>=30 || !bits.take(distance_extra[symbol],extra))return invalid;
            const unsigned distance=distance_base[symbol]+extra;
            if(distance>used || distance>(1u<<((input[0]>>4)+8)) || count>maximum-used)return invalid;
            auto* const to=decoded.data()+used;const auto* const from=to-distance;
            if(distance>=16)for(unsigned i=0;i<count;i+=16)std::memcpy(to+i,from+i,16); // into the room to spare
            else for(unsigned i=0;i<count;++i)to[i]=from[i];
            used+=count;
        }
    } while(!final);
    bits.align();if(bits.at!=bits.bytes.size())return invalid;
    decoded.resize(used);
    unsigned a=1,b=0;
    for(std::size_t i=0;i<used;) { // as many as 32 bits hold
        for(const auto end=(std::min)(used,i+5552);i<end;++i){a+=decoded[i];b+=a;}
        a%=65521;b%=65521;
    }
    const auto end=input.size()-4;
    const unsigned expected=(unsigned(input[end])<<24)|(unsigned(input[end+1])<<16)|(unsigned(input[end+2])<<8)|input[end+3];
    if(((b<<16)|a)!=expected)return HRESULT_FROM_WIN32(ERROR_CRC);
    output=std::move(decoded);
    return S_OK;
} catch(const std::bad_alloc&) {return E_OUTOFMEMORY;}
}
