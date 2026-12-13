// SPDX-License-Identifier: BSD-3-Clause
#include "../src/era/kernel/era_lz.h"
#include <iostream>
#include <string_view>

namespace {
int failures=0;
void check(bool value,const char* name){if(!value){std::cerr<<"FAIL: "<<name<<'\n';++failures;}}
std::vector<std::uint8_t> hex(std::string_view text) {
    std::vector<std::uint8_t> bytes;
    const auto digit=[](char c){return c<='9' ? c-'0' : c-'a'+10;};
    for(std::size_t i=0;i<text.size();i+=2)bytes.push_back(std::uint8_t(digit(text[i])*16+digit(text[i+1])));
    return bytes;
}
}
int main() {
    using xboxone::era::decode_dma_lz;
    // Independent Python zlib fixtures: stored, fixed Huffman and dynamic Huffman.
    const auto stored=hex("7801010900f6ff72617700ff64617461134b03e4");
    const auto fixed=hex("7801cb48cdc9c957c840908a0c00476a069e");
    const auto dynamic=hex("789cedc8b701c0200000204d34c5feffb53ee10823215e77cacffbfda5b63ee60a420821841042082184104288d3b101c74d9c32");
    std::vector<std::uint8_t> output;
    const std::vector<std::uint8_t> raw{'r','a','w',0,255,'d','a','t','a'};
    check(decode_dma_lz(stored,output)==S_OK && output==raw,"stored bytes including NUL and 0xff");
    const std::vector<std::uint8_t> hello{'h','e','l','l','o',' ','h','e','l','l','o',' ','h','e','l','l','o','!',0};
    check(decode_dma_lz(fixed,output)==S_OK && output==hello,"fixed codes and overlapping matches");
    std::vector<std::uint8_t> pattern(5000);
    for(unsigned i=0;i<pattern.size();++i)pattern[i]=std::uint8_t(i%17);
    check(decode_dma_lz(dynamic,output)==S_OK && output==pattern,"dynamic code-length repeats and literals");
    check(decode_dma_lz(hex("789c030000000001"),output)==S_OK && output.empty(),"empty stream");
    check(decode_dma_lz(hex("7801000100feff41010000ffff00420042"),output)==S_OK && output==std::vector<std::uint8_t>{'A'},"multiple stored blocks");
    for(const auto* fixture:{&stored,&fixed,&dynamic}) {
        for(std::size_t size=0;size<fixture->size();++size) {
            output={0x5a};
            check(FAILED(decode_dma_lz(std::span(fixture->data(),size),output)) && output==std::vector<std::uint8_t>{0x5a},
                  "every truncated prefix fails without publishing output");
        }
        auto corrupt=*fixture;corrupt.back()^=1;output={0x5a};
        check(decode_dma_lz(corrupt,output)==HRESULT_FROM_WIN32(ERROR_CRC) && output==std::vector<std::uint8_t>{0x5a},"Adler error is distinct and transactional");
        corrupt=*fixture;corrupt.insert(corrupt.end()-4,0);
        check(decode_dma_lz(corrupt,output)==HRESULT_FROM_WIN32(ERROR_INVALID_DATA),"bytes after final DEFLATE block rejected");
    }
    for(auto malformed:{"7820030000000001","7900030000000001","78010700000001","780101010000004100420042","780103020000000001","7801050000000001"}) {
        output={0x5a};
        check(FAILED(decode_dma_lz(hex(malformed),output)) && output==std::vector<std::uint8_t>{0x5a},"invalid header, dictionary, block, stored length, distance or code tree rejected");
    }
    std::cout<<(failures ? "era_lz: FAILED\n" : "era_lz: all checks passed\n");
    return failures ? 1 : 0;
}
