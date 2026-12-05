// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include "sha256.h"
#include "file_path.h"
#include <algorithm>
#include <windows.h>
#include <filesystem>
#include <fstream>
#include <span>
#include <vector>
#include <string>
#include <stdexcept>
#include <type_traits>
#include <cstring>

namespace xboxone::era::capture {
// Leave 64 MiB of the task's 1-GiB evidence budget for bounded logs and comparisons.
inline constexpr std::size_t byte_limit=(std::size_t{1}<<30)-(64u<<20);
inline constexpr UINT record_limit=65536;
struct Error : std::runtime_error {using std::runtime_error::runtime_error;};
struct Writer {
    std::vector<std::uint8_t> bytes;
    void append(std::span<const std::uint8_t> value) {
        if(value.size()>byte_limit-bytes.size())throw Error("capture exceeds 1 GiB");
        bytes.insert(bytes.end(),value.begin(),value.end());
    }
    template<class T> void pod(const T& value) {
        static_assert(std::is_trivially_copyable_v<T>);
        append({reinterpret_cast<const std::uint8_t*>(&value),sizeof value});
    }
    void blob(std::span<const std::uint8_t> value) {pod(UINT64(value.size()));append(value);}
    void string(const std::string& value) {blob({reinterpret_cast<const std::uint8_t*>(value.data()),value.size()});}
    template<class T> void array(const std::vector<T>& value) {
        static_assert(std::is_trivially_copyable_v<T>);
        blob({reinterpret_cast<const std::uint8_t*>(value.data()),value.size()*sizeof(T)});
    }
};
struct Reader {
    std::span<const std::uint8_t> bytes;
    std::span<const std::uint8_t> take(std::size_t count) {
        if(count>bytes.size())throw Error("truncated capture");
        auto result=bytes.first(count);bytes=bytes.subspan(count);return result;
    }
    template<class T> T pod() {
        static_assert(std::is_trivially_copyable_v<T>);
        T value;auto data=take(sizeof value);std::memcpy(&value,data.data(),sizeof value);return value;
    }
    std::span<const std::uint8_t> blob(std::size_t limit=byte_limit) {
        const auto count=pod<UINT64>();if(count>limit)throw Error("capture field exceeds limit");return take(std::size_t(count));
    }
    std::string string(std::size_t limit=4096) {auto value=blob(limit);return {reinterpret_cast<const char*>(value.data()),value.size()};}
    template<class T> std::vector<T> array(std::size_t limit=record_limit) {
        auto data=blob();if(data.size()%sizeof(T) || data.size()/sizeof(T)>limit)throw Error("invalid capture array");
        std::vector<T> result(data.size()/sizeof(T));if(!data.empty())std::memcpy(result.data(),data.data(),data.size());return result;
    }
    void end() const {if(!bytes.empty())throw Error("unexpected capture tail");}
};
inline std::string digest(std::span<const std::uint8_t> bytes) {detail::Sha256 hash;hash.update(bytes);return hash.finish();}
inline std::string file_digest(const std::filesystem::path& path) {
    std::ifstream file(detail::file_path(path),std::ios::binary);if(!file)throw Error("cannot hash capture dependency");
    detail::Sha256 hash;std::array<std::uint8_t,65536> buffer{};
    while(file){file.read(reinterpret_cast<char*>(buffer.data()),buffer.size());hash.update({buffer.data(),std::size_t(file.gcount())});}
    if(!file.eof())throw Error("capture dependency read failed");return hash.finish();
}
inline void publish(const std::filesystem::path& path,std::span<const std::uint8_t> bytes,bool envelope) {
    if(bytes.empty() || bytes.size()>byte_limit-128)throw Error("invalid capture size");
    // Never replace a previous capture. The incomplete sibling is owned by this attempt only.
    const auto target=detail::file_path(path);const auto pending=std::filesystem::path(target.wstring()+L".pending");
    HANDLE file=CreateFileW(pending.c_str(),GENERIC_WRITE,0,nullptr,CREATE_NEW,FILE_ATTRIBUTE_NORMAL,nullptr);
    if(file==INVALID_HANDLE_VALUE)throw Error("cannot create capture transaction");
    bool closed=false;
    try {
        Writer header;header.string("XONE_ERA_CAPTURE_1");header.pod(UINT64(bytes.size()));header.string(digest(bytes));
        const auto write=[&](std::span<const std::uint8_t> data) {
            while(!data.empty()) {const auto count=DWORD((std::min)(data.size(),std::size_t{1}<<20));DWORD written=0;
                if(!WriteFile(file,data.data(),count,&written,nullptr) || written!=count)throw Error("capture write failed");data=data.subspan(written);}
        };
        if(envelope)write(header.bytes);write(bytes);if(!FlushFileBuffers(file))throw Error("capture flush failed");
        CloseHandle(file);closed=true;
        if(!MoveFileExW(pending.c_str(),target.c_str(),MOVEFILE_WRITE_THROUGH))throw Error("capture publication failed");
    } catch(...) {if(!closed)CloseHandle(file);DeleteFileW(pending.c_str());throw;}
}
inline void save(const std::filesystem::path& path,std::span<const std::uint8_t> bytes) {publish(path,bytes,true);}
inline std::vector<std::uint8_t> load(const std::filesystem::path& path) {
    const auto target=detail::file_path(path);const auto size=std::filesystem::file_size(target);if(!size || size>byte_limit)throw Error("invalid capture file size");
    std::ifstream file(target,std::ios::binary);std::vector<std::uint8_t> storage(std::size_t(size),0);
    if(!file.read(reinterpret_cast<char*>(storage.data()),std::streamsize(size)))throw Error("cannot read capture");
    Reader reader{storage};if(reader.string(64)!="XONE_ERA_CAPTURE_1")throw Error("unknown capture format");
    const auto count=reader.pod<UINT64>();const auto expected=reader.string(64);
    if(count!=reader.bytes.size() || expected!=digest(reader.bytes))throw Error("capture integrity mismatch");
    return {reader.bytes.begin(),reader.bytes.end()};
}
}
