// SPDX-License-Identifier: BSD-3-Clause
#include "xboxone_native/bootstrap.h"
#include "xboxone_native/inventory.h"
#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <utility>
#include <vector>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif
namespace fs = std::filesystem;
using namespace xboxone::systemos;
namespace {
int failures = 0, assertions = 0;
void check(bool ok, const std::string& text) {
    ++assertions;
    if (!ok) { ++failures; std::cerr << "FAIL: " << text << '\n'; }
}
bool has(const Session& s, std::string_view code) {
    return std::any_of(s.report().diagnostics.begin(), s.report().diagnostics.end(),
                       [&](const auto& d) { return d.code == code; });
}
struct Temporary {
    fs::path root = fs::canonical(fs::temp_directory_path()) /
        ("xboxone_bootstrap_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    Temporary() { fs::create_directory(root); }
    ~Temporary() {
        for (const char* name : {"entry.exe", "profile.txt", "resource.dat", "input.xvd"}) {
            std::error_code ec;
            fs::remove(root / name, ec);
        }
        std::error_code ec;
        fs::remove(root, ec); // No recursive delete or user content.
    }
};
void put(std::vector<unsigned char>& b, std::size_t at, std::uint64_t v, unsigned n = 4) {
    for (unsigned i = 0; i < n; ++i) b[at + i] = static_cast<unsigned char>(v >> (i * 8));
}
std::vector<unsigned char> image() {
    std::vector<unsigned char> b(0x400);
    b[0] = 'M'; b[1] = 'Z'; put(b, 0x3c, 0x80);
    b[0x80] = 'P'; b[0x81] = 'E'; put(b, 0x84, 0x8664, 2);
    put(b, 0x86, 1, 2); put(b, 0x94, 0xf0, 2); put(b, 0x96, 2, 2);
    put(b, 0x98, 0x20b, 2); put(b, 0xa8, 0x2000); put(b, 0xb0, 0x140000000ULL, 8);
    put(b, 0xd4, 0x200); put(b, 0xdc, 3, 2); put(b, 0x104, 16);
    put(b, 0x110, 0x2000); put(b, 0x114, 40);
    put(b, 0x190, 0x200); put(b, 0x194, 0x2000); put(b, 0x198, 0x200); put(b, 0x19c, 0x200);
    put(b, 0x200, 0x2060); put(b, 0x20c, 0x2080); put(b, 0x210, 0x2060); put(b, 0x260, 0x20a0, 8);
    const std::string dll = "KERNEL32.dll", symbol = "GetCurrentProcessId";
    std::copy(dll.begin(), dll.end(), b.begin() + 0x280);
    std::copy(symbol.begin(), symbol.end(), b.begin() + 0x2a2);
    return b;
}
void write(const fs::path& p, const std::vector<unsigned char>& bytes) {
    std::ofstream out(p, std::ios::binary);
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}
std::string hash(const fs::path& path) {
    std::string value, error;
    check(xboxone::inventory::fingerprint(path, value, error), "fingerprint: " + error);
    return value;
}
Profile profile(const fs::path& path) {
    Profile p;
    p.id = "owned-synthetic-v1"; p.version = "synthetic-1"; p.source_sha256 = hash(path); p.entry = "entry";
    p.artifacts.push_back({"entry", p.version, fs::absolute(path), p.source_sha256, Role::executable, "repository-owned synthetic test"});
    p.imports.push_back({"entry", "kernel32.dll", "host:kernel32", "owned test uses documented Windows API semantics"});
    return p;
}
void structural() {
    namespace compat = xboxone::compatibility;
    for (const auto& [domain, name] : std::vector<std::pair<compat::Domain, std::string>>{
             {compat::Domain::hostos, "HostOS"}, {compat::Domain::systemos, "SystemOS"},
             {compat::Domain::gameos_era, "GameOS/ERA"}, {compat::Domain::gamecore, "GameCore"}}) {
        const auto diagnostic = compat::service_blocker(domain,
            {"observed-service", ServiceKind::nt_kernel, "owned dependency evidence"});
        check(diagnostic.code == "service_adapter_missing", "no domain implies a working service provider");
        check(diagnostic.detail.starts_with(name + " service"), "contract domain retained in diagnostic");
        check(diagnostic.detail.ends_with("owned dependency evidence"), "dependency evidence retained");
    }
    check(compat::service_blocker(static_cast<compat::Domain>(100), {}).code == "invalid_service_domain",
          "unknown contract domain rejected");
    auto kind = ServiceKind::storage;
    check(!compat::parse_service_kind("unknown", kind) && kind == ServiceKind::storage,
          "unknown service name rejected without changing output");
    Temporary temp;
    const auto path = temp.root / "entry.exe";
    const auto bytes = image();
    write(path, bytes);
    const auto base = profile(path);
    const auto reject = [&](const Profile& p, const char* code) {
        Session s;
        check(!s.prepare(p), std::string("reject ") + code);
        check(has(s, code), std::string("diagnostic ") + code);
        check(s.report().process_id == 0, "rejection did not launch input");
    };
    auto p = base;
    {
        auto contract = bytes;
        std::fill(contract.begin() + 0x280, contract.begin() + 0x2e0, 0);
        const std::string library = "msvcrt.dll", symbol = "memcpy";
        std::copy(library.begin(), library.end(), contract.begin() + 0x280);
        std::copy(symbol.begin(), symbol.end(), contract.begin() + 0x2a2);
        write(path, contract);
        auto audited = profile(path);
        audited.imports[0] = {"entry", library, "host:system32", "audited desktop AMD64 CRT memcpy ABI"};
        Session crt;
#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
        check(crt.prepare(audited), "explicit System32 CRT contract prepares without executing input");
        check(crt.report().dependencies.size() == 1 && crt.report().dependencies[0].status == "host_exports_verified",
              "System32 provider verifies the audited export");
#else
        check(!crt.prepare(audited) && has(crt, "native_backend_unavailable"), "System32 contract requires native Windows AMD64");
#endif
        for(const std::string next : {"free", "memset", "_purecall"}) {
            std::fill(contract.begin()+0x2a2,contract.begin()+0x2e0,0);
            std::copy(next.begin(),next.end(),contract.begin()+0x2a2);write(path,contract);
            audited.artifacts[0].sha256=audited.source_sha256=hash(path);
            Session crt_lifetime;
#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
            check(crt_lifetime.prepare(audited),"audited CRT allocation/lifetime import prepares: "+next);
#else
            check(!crt_lifetime.prepare(audited) && has(crt_lifetime,"native_backend_unavailable"),"CRT provider requires Windows AMD64");
#endif
        }
        std::fill(contract.begin()+0x2a2,contract.begin()+0x2e0,0);
        const std::string unaudited = "strlen"; // Real export, deliberately outside this contract.
        std::copy(unaudited.begin(), unaudited.end(), contract.begin() + 0x2a2);
        write(path, contract);
        audited.artifacts[0].sha256 = audited.source_sha256 = hash(path);
        reject(audited, "host_contract_unaudited");
        put(contract, 0x260, 0x8000000000000001ULL, 8); write(path, contract);
        audited.artifacts[0].sha256 = audited.source_sha256 = hash(path);
        reject(audited, "host_contract_unaudited");
        write(path, bytes);
        p.imports[0].provider = "host:system32";
        reject(p, "host_contract_unaudited"); // No implicit kernel32 or arbitrary module expansion.
        p = base;
    }
    {
        const std::string library="api-ms-win-core-winrt-string-l1-1-0.dll";
        for(const std::string symbol : {"WindowsCreateString", "WindowsDeleteString", "WindowsDuplicateString", "WindowsGetStringLen",
                                       "WindowsGetStringRawBuffer", "WindowsIsStringEmpty", "WindowsStringHasEmbeddedNull"}) {
            auto contract=bytes;
            std::fill(contract.begin()+0x280,contract.begin()+0x330,0);
            put(contract,0x260,0x20d0,8);
            std::copy(library.begin(),library.end(),contract.begin()+0x280);
            std::copy(symbol.begin(),symbol.end(),contract.begin()+0x2d2);
            write(path,contract);
            auto audited=profile(path);
            audited.desktop_gui_audit="Alpha 8422 HSTRING imports; preparation only";
            audited.imports[0]={"entry",library,"host:system32","named AMD64 HSTRING ABI, no activation provider"};
            Session strings;
#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
            check(strings.prepare(audited),"audited HSTRING import prepares: "+symbol);
            check(!strings.run() && has(strings,"gui_execution_environment_required") && !strings.report().process_id,
                  "HSTRING preparation does not authorize GUI execution");
#else
            check(!strings.prepare(audited) && has(strings,"native_backend_unavailable"),"HSTRING provider requires Windows AMD64");
#endif
            audited.imports.clear();reject(audited,"api_set_mapping_missing");
            audited.imports.push_back({"entry",library,"host:system32","ordinal is not audited"});
            put(contract,0x260,0x8000000000000050ULL,8);write(path,contract);
            audited.artifacts[0].sha256=audited.source_sha256=hash(path);
            reject(audited,"host_contract_unaudited");
        }
        write(path,bytes);
    }
    {
        const std::string library="ntdll.dll";
        for(const std::string symbol : {"NtAlpcCreatePortSection", "NtAlpcDeletePortSection", "NtAlpcDisconnectPort"}) {
            auto contract=bytes;
            std::fill(contract.begin()+0x280,contract.begin()+0x2e0,0);
            std::copy(library.begin(),library.end(),contract.begin()+0x280);
            std::copy(symbol.begin(),symbol.end(),contract.begin()+0x2a2);
            write(path,contract);
            auto audited=profile(path);
            audited.desktop_gui_audit="Approved Alpha RPC ALPC adapter; preparation only";
            audited.imports[0]={"entry",library,"host:system32","verified AMD64 scalar ALPC contract"};
            Session alpc;
#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
            check(alpc.prepare(audited),"explicit ALPC import prepares: "+symbol);
            check(alpc.report().dependencies.size()==1 && alpc.report().dependencies[0].status=="host_exports_verified",
                  "ALPC preparation checks the named native host export");
            check(!alpc.run() && has(alpc,"gui_execution_environment_required") && !alpc.report().process_id,
                  "ALPC preparation does not authorize original GUI execution");
#else
            check(!alpc.prepare(audited) && has(alpc,"native_backend_unavailable"),"ALPC provider requires native Windows AMD64");
#endif
            audited.imports.clear();reject(audited,"missing_import");
            audited.imports.push_back({"entry",library,"host:system32","ordinal is not audited"});
            put(contract,0x260,0x8000000000000001ULL,8);write(path,contract);
            audited.artifacts[0].sha256=audited.source_sha256=hash(path);
            reject(audited,"host_contract_unaudited");
        }
        auto contract=bytes;
        std::fill(contract.begin()+0x280,contract.begin()+0x2e0,0);
        std::copy(library.begin(),library.end(),contract.begin()+0x280);
        const std::string unaudited="NtAlpcCreatePort"; // Its original structures are not covered by the scalar contract.
        std::copy(unaudited.begin(),unaudited.end(),contract.begin()+0x2a2);write(path,contract);
        auto audited=profile(path);
        audited.imports[0]={"entry",library,"host:system32","no wildcard native passthrough"};
        reject(audited,"host_contract_unaudited");
#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
        // Host-only fixture: no original binary, public endpoint, registration or activation.
        const auto nt=GetModuleHandleW(L"ntdll.dll");
        using CreatePort=LONG(NTAPI*)(HANDLE*,void*,void*);
        using CreateSection=LONG(NTAPI*)(HANDLE,ULONG,HANDLE,SIZE_T,HANDLE*,SIZE_T*);
        using DeleteSection=LONG(NTAPI*)(HANDLE,ULONG,HANDLE);
        using CreateView=LONG(NTAPI*)(HANDLE,ULONG,void*);
        using DeleteView=LONG(NTAPI*)(HANDLE,ULONG,void*);
        using CreateSecurity=LONG(NTAPI*)(HANDLE,ULONG,void*);
        using DeleteSecurity=LONG(NTAPI*)(HANDLE,ULONG,UINT_PTR);
        using Disconnect=LONG(NTAPI*)(HANDLE,ULONG);
        const auto create=reinterpret_cast<CreatePort>(GetProcAddress(nt,"NtAlpcCreatePort"));
        const auto adapted=reinterpret_cast<CreatePort>(resolve_native_adapter("alpha-8422","ntdll.dll","NtAlpcCreatePort"));
        const auto section=reinterpret_cast<CreateSection>(GetProcAddress(nt,"NtAlpcCreatePortSection"));
        const auto remove=reinterpret_cast<DeleteSection>(GetProcAddress(nt,"NtAlpcDeletePortSection"));
        const auto disconnect=reinterpret_cast<Disconnect>(GetProcAddress(nt,"NtAlpcDisconnectPort"));
        const auto create_view=reinterpret_cast<CreateView>(resolve_native_adapter("alpha-8422","ntdll.dll","NtAlpcCreateSectionView"));
        const auto delete_view=reinterpret_cast<DeleteView>(resolve_native_adapter("alpha-8422","ntdll.dll","NtAlpcDeleteSectionView"));
        const auto create_security=reinterpret_cast<CreateSecurity>(resolve_native_adapter("alpha-8422","ntdll.dll","NtAlpcCreateSecurityContext"));
        const auto delete_security=reinterpret_cast<DeleteSecurity>(resolve_native_adapter("alpha-8422","ntdll.dll","NtAlpcDeleteSecurityContext"));
        check(create && adapted && section && remove && disconnect,"host ALPC lifetime fixture and versioned adapter available");
        check(!resolve_native_adapter("alpha-8421","ntdll.dll","NtAlpcCreatePort") &&
              !resolve_native_adapter("alpha-8422","kernel32.dll","NtAlpcCreatePort") &&
              !resolve_native_adapter("alpha-8422","ntdll.dll","NtClose") &&
              !resolve_native_adapter("alpha-8422","ntdll.dll","#1"),"ALPC adapter lookup never expands revision, library, symbol or ordinal scope");
        if(create && adapted && section && remove && disconnect) {
            HANDLE defaults=nullptr;
            check(adapted(&defaults,nullptr,nullptr)==0 && defaults,"optional null Alpha port attributes preserve native defaults");
            if(defaults)check(CloseHandle(defaults)!=FALSE,"close owned default-attribute adapter port");
            HANDLE port=nullptr;
            // Alpha RPC 74e50 writes only the first 64 bytes. The current host probes 72.
            std::vector<unsigned char> attributes(72);
            put(attributes,4,12);attributes[12]=attributes[13]=1;
            put(attributes,16,4096,8);
            for(const auto offset:{32u,40u,48u,56u})put(attributes,offset,0xffffffffu,8);
            SYSTEM_INFO info{};GetSystemInfo(&info);
            auto* pages=static_cast<unsigned char*>(VirtualAlloc(nullptr,2*info.dwPageSize,MEM_RESERVE|MEM_COMMIT,PAGE_READWRITE));
            check(pages!=nullptr,"allocate bounded ALPC ABI guard fixture");
            if(pages) {
                DWORD previous=0;
                const bool guarded=VirtualProtect(pages+info.dwPageSize,info.dwPageSize,PAGE_NOACCESS,&previous)!=FALSE;
                check(guarded,"ALPC ABI fixture ends at an inaccessible page");
                if(guarded) {
                    auto* legacy=pages+info.dwPageSize-64;
                    std::copy_n(attributes.begin(),64,legacy);
                    const auto status=create(&port,nullptr,legacy);
                    check(status==static_cast<LONG>(0xc0000005u) && !port,
                          "unadapted Alpha ALPC attributes fail instead of reading beyond their 64-byte extent");
                    if(port){CloseHandle(port);port=nullptr;}
                    SetLastError(0x8422);
                    check(adapted(&port,nullptr,legacy)==0 && port && GetLastError()==0x8422,
                          "explicit Alpha adapter creates a real native port from 64 guarded bytes and preserves LastError");
                    check(std::equal(attributes.begin(),attributes.begin()+64,legacy),"ALPC adaptation never modifies the original attribute bytes");
                    HANDLE rejected=reinterpret_cast<HANDLE>(0x1234);
                    check(adapted(&rejected,nullptr,reinterpret_cast<void*>(1))==static_cast<LONG>(0xc0000005u) &&
                          rejected==reinterpret_cast<HANDLE>(0x1234) && GetLastError()==0x8422,
                          "unreadable Alpha attributes preserve the native access-violation status and untouched output");
                    attributes[0]=1;
                    check(adapted(&rejected,nullptr,attributes.data())==static_cast<LONG>(0xc00000bbu) && rejected==reinterpret_cast<HANDLE>(0x1234),
                          "unverified ALPC flags fail explicitly without allocating a port");
                    attributes[0]=0;
                    auto* current=pages+info.dwPageSize-attributes.size();
                    std::copy(attributes.begin(),attributes.end(),current);
                    HANDLE direct=nullptr;
                    check(create(&direct,nullptr,current)==0 && direct,"host ALPC accepts the extended 72-byte layout with the same scalar fields");
                    if(direct)check(CloseHandle(direct)!=FALSE,"close native control port");
                }
            }
            if(port) {
                struct Outputs { SIZE_T before=0x11223344; HANDLE section=nullptr; SIZE_T bytes=0,after=0x55667788; } out;
                const LONG status=section(port,0x40000,nullptr,4096,&out.section,&out.bytes);
                check(status==0 && out.section && out.bytes>=4096,"native ALPC section returns handle and SIZE_T capacity");
                check(out.before==0x11223344 && out.after==0x55667788,"ALPC native output widths preserve guards");
                if(status==0) {
                    check(create_view && delete_view,"native ALPC section view contracts available");
                    if(pages && create_view && delete_view) {
                        // Alpha RPC 1a210 uses Flags +0, Section +8, Base +16 and SIZE_T +24.
                        std::vector<unsigned char> view(32);
                        put(view,8,reinterpret_cast<UINT_PTR>(out.section),8);put(view,24,4096,8);
                        auto* guarded=pages+info.dwPageSize-view.size();
                        std::fill_n(guarded-16,16,0x84);std::copy(view.begin(),view.end(),guarded);
                        const auto mapped=create_view(port,0,guarded);
                        check(mapped==0,"ALPC creates a real view from the exact guarded 32-byte Alpha layout");
                        check(std::all_of(guarded-16,guarded,[](unsigned char b){return b==0x84;}),"ALPC view output preserves its lower guard");
                        if(mapped==0) {
                            void* base=nullptr;SIZE_T bytes=0;
                            std::memcpy(&base,guarded+16,sizeof(base));std::memcpy(&bytes,guarded+24,sizeof(bytes));
                            check(base && bytes>=4096,"ALPC returns pointer and SIZE_T view outputs at Alpha offsets");
                            if(base && bytes>=4096) {
                                auto* data=static_cast<unsigned char*>(base);
                                for(SIZE_T i=0;i<4096;++i)data[i]=static_cast<unsigned char>(i*37);
                                bool matches=true;
                                for(SIZE_T i=0;i<4096;++i)matches&=data[i]==static_cast<unsigned char>(i*37);
                                check(matches,"ALPC view stores real shared section bytes");
                            }
                            check(delete_view(port,0,base)==0,"delete owned ALPC view through native ABI");
                            MEMORY_BASIC_INFORMATION memory{};
                            check(VirtualQuery(base,&memory,sizeof(memory))==sizeof(memory) && memory.State!=MEM_COMMIT,
                                  "ALPC deletion releases the native mapping");
                            check(delete_view(port,0,base)<0,"ALPC repeated view deletion preserves native failure");
                        }
                        std::copy(view.begin(),view.end(),guarded);
                        check(create_view(nullptr,0,guarded)==static_cast<LONG>(0xc0000008u) && std::equal(view.begin(),view.end(),guarded),
                              "ALPC view creation preserves invalid-handle status and untouched outputs");
                    }
                    check(remove(port,0,out.section)==0,"delete owned ALPC section through native ABI");
                }
                check(create_security && delete_security,"native ALPC security context contracts available");
                if(pages && create_security && delete_security) {
                    SECURITY_QUALITY_OF_SERVICE quality{sizeof(quality),SecurityIdentification,SECURITY_DYNAMIC_TRACKING,TRUE};
                    // Alpha RPC 9e40/9e76 uses Flags +0, QoS +8 and ContextHandle +16.
                    std::vector<unsigned char> security(24);
                    put(security,0,0x20000);put(security,8,reinterpret_cast<UINT_PTR>(&quality),8);
                    auto* guarded=pages+info.dwPageSize-security.size();
                    std::fill_n(guarded-16,16,0x84);std::copy(security.begin(),security.end(),guarded);
                    const auto created=create_security(port,0,guarded);
                    check(created==0,"ALPC creates a real security context from the guarded 24-byte Alpha layout");
                    check(std::all_of(guarded-16,guarded,[](unsigned char b){return b==0x84;}) &&
                          std::equal(security.begin(),security.begin()+16,guarded),"ALPC security output preserves flags, QoS and guards");
                    if(created==0) {
                        UINT_PTR context=0;std::memcpy(&context,guarded+16,sizeof(context));
                        check(context!=0,"ALPC returns a native-width context handle at the Alpha offset");
                        check(delete_security(port,0,context)==0,"delete owned ALPC security context through native ABI");
                        check(delete_security(port,0,context)<0,"ALPC repeated context deletion preserves native failure");
                    }
                    std::copy(security.begin(),security.end(),guarded);
                    check(create_security(nullptr,0,guarded)==static_cast<LONG>(0xc0000008u) && std::equal(security.begin(),security.end(),guarded),
                          "ALPC security creation preserves invalid-handle status and untouched outputs");
                }
                check(disconnect(port,0)==0,"disconnect owned ALPC port through native ABI");
                check(CloseHandle(port)!=FALSE,"close owned ALPC port");
            }
            if(pages)check(VirtualFree(pages,0,MEM_RELEASE)!=FALSE,"release ALPC ABI guard fixture");
            check(disconnect(nullptr,0)==static_cast<LONG>(0xc0000008u),"ALPC adapter preserves invalid-handle NTSTATUS");
        }
#endif
        write(path,bytes);
    }
    for(const std::string symbol:{"NtAlpcCreatePort","NtAlpcCreateSectionView","NtAlpcDeleteSectionView","NtAlpcCreateSecurityContext","NtAlpcDeleteSecurityContext"}) {
        auto contract=bytes;std::fill(contract.begin()+0x280,contract.begin()+0x2e0,0);
        const std::string library="ntdll.dll";
        std::copy(library.begin(),library.end(),contract.begin()+0x280);
        std::copy(symbol.begin(),symbol.end(),contract.begin()+0x2a2);write(path,contract);
        auto audited=profile(path);audited.version=audited.artifacts[0].version="alpha-8422";
        audited.desktop_gui_audit="Owned Alpha ABI adapter fixture; no original execution";
        audited.imports[0]={"entry",library,"adapter:alpha-8422","explicit version-verified Alpha ALPC adapter"};
        auto host=audited;host.imports[0].provider="host:system32";reject(host,"host_contract_unaudited");
        Session adapter;
#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
        check(adapter.prepare(audited) && adapter.report().dependencies.size()==1 &&
              adapter.report().dependencies[0].status=="native_adapter_available","explicit versioned ALPC adapter prepares without original execution");
        check(!adapter.run() && has(adapter,"gui_execution_environment_required") && !adapter.report().process_id,
              "an available ALPC adapter does not authorize GUI execution");
        auto direct=audited;direct.desktop_gui_audit.clear();reject(direct,"native_adapter_activation_unsupported");
        auto wrong=audited;wrong.version=wrong.artifacts[0].version="alpha-8421";reject(wrong,"native_adapter_unaudited");
#else
        check(!adapter.prepare(audited) && has(adapter,"native_backend_unavailable"),"native adapter requires Windows AMD64");
#endif
        audited.imports.clear();reject(audited,"missing_import");
        audited.imports.push_back({"entry",library,"adapter:alpha-8422","no ordinal adapter"});
        std::fill(contract.begin()+0x2a2,contract.begin()+0x2e0,0);
        const std::string unknown="NtClose";
        std::copy(unknown.begin(),unknown.end(),contract.begin()+0x2a2);write(path,contract);
        audited.artifacts[0].sha256=audited.source_sha256=hash(path);
        reject(audited,"native_adapter_unaudited");
        put(contract,0x260,0x8000000000000001ULL,8);write(path,contract);
        audited.artifacts[0].sha256=audited.source_sha256=hash(path);
        reject(audited,"native_adapter_unaudited");
        write(path,bytes);
    }
    {
        const std::pair<const char*,const char*> imports[]{
            {"api-ms-win-core-errorhandling-l1-1-1.dll","GetLastError"},
            {"api-ms-win-core-handle-l1-1-0.dll","CloseHandle"},
            {"api-ms-win-core-processthreads-l1-1-1.dll","CreateThread"},
            {"api-ms-win-core-synch-l1-2-0.dll","CreateEventW"},
            {"api-ms-win-core-synch-l1-2-0.dll","SetEvent"},
            {"api-ms-win-core-synch-l1-2-0.dll","WaitForSingleObject"}};
        for(const auto& [library,symbol]:imports) {
            auto contract=bytes;std::fill(contract.begin()+0x280,contract.begin()+0x330,0);
            put(contract,0x260,0x20d0,8);
            std::copy_n(library,std::char_traits<char>::length(library),contract.begin()+0x280);
            std::copy_n(symbol,std::char_traits<char>::length(symbol),contract.begin()+0x2d2);write(path,contract);
            auto audited=profile(path);audited.desktop_gui_audit="Alpha native Win32 startup ABI; preparation only";
            audited.imports[0]={"entry",library,"host:system32","documented AMD64 Win32 thread/event/handle contract"};
            Session startup;
#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
            check(startup.prepare(audited),std::string("explicit Win32 startup import prepares: ")+symbol);
            check(!startup.run() && has(startup,"gui_execution_environment_required") && !startup.report().process_id,
                  "startup API preparation preserves the original GUI execution gate");
#else
            check(!startup.prepare(audited) && has(startup,"native_backend_unavailable"),"startup provider requires native Windows AMD64");
#endif
            audited.imports.clear();reject(audited,"api_set_mapping_missing");
            audited.imports.push_back({"entry",library,"host:system32","ordinal is not audited"});
            put(contract,0x260,0x8000000000000001ULL,8);write(path,contract);
            audited.artifacts[0].sha256=audited.source_sha256=hash(path);reject(audited,"host_contract_unaudited");
        }
#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
        SetLastError(0x8422);check(GetLastError()==0x8422,"Win32 startup error value is preserved");
        HANDLE ready=CreateEventW(nullptr,TRUE,FALSE,nullptr);
        check(ready && WaitForSingleObject(ready,0)==WAIT_TIMEOUT,"owned manual-reset event starts unsignaled");
        if(ready) {
            DWORD id=0;
            HANDLE thread=CreateThread(nullptr,0,[](void* event)->DWORD {return SetEvent(event) ? 0x8422:GetLastError();},ready,0,&id);
            check(thread && id,"documented thread ABI accepts the owned callback and event handle");
            if(thread) {
                check(WaitForSingleObject(ready,5000)==WAIT_OBJECT_0,"owned startup thread signals its event");
                const auto waited=WaitForSingleObject(thread,5000);
                check(waited==WAIT_OBJECT_0,"owned startup thread retires before handle release");
                if(waited!=WAIT_OBJECT_0)RaiseFailFastException(nullptr,nullptr,0);
                DWORD code=0;check(GetExitCodeThread(thread,&code) && code==0x8422,"thread return DWORD survives the native ABI");
                check(CloseHandle(thread)!=FALSE,"owned thread handle closes");
            }
            check(CloseHandle(ready)!=FALSE,"owned event handle closes");
        }
#endif
        write(path,bytes);
    }
    p.artifacts[0].version = "other-version"; reject(p, "version_mismatch");
    p = base; p.artifacts[0].sha256 = std::string(64, '0'); reject(p, "hash_mismatch");
    p = base; p.artifacts[0].provenance.clear(); reject(p, "missing_provenance");
    p = base; p.artifacts.push_back(p.artifacts[0]); reject(p, "ambiguous_artifact");
    p = base; p.artifacts[0].path = "entry.exe"; reject(p, "invalid_path");
    p = base; p.entry = "absent"; reject(p, "missing_entry");
    p = base; p.imports.clear(); reject(p, "missing_import");
    p = base; p.imports.push_back(p.imports[0]); reject(p, "ambiguous_import");
    p = base; p.imports[0].provider = "artifact:absent"; reject(p, "missing_private_module");
    p = base; p.imports[0].provider = "host:xbox"; reject(p, "unsupported_import_provider");
    p = base; p.imports[0].evidence.clear(); reject(p, "binding_without_evidence");
    p = base; p.artifacts[0].path = temp.root / "absent.exe"; reject(p, "artifact_unreadable_or_total_limit");
    p = base; p.artifacts.push_back(p.artifacts[0]); p.artifacts.back().id = "duplicate-path";
    reject(p, "ambiguous_path");
    p = base; p.artifacts[0].role = static_cast<Role>(100); reject(p, "invalid_role");
    p = base; p.imports.push_back({"entry", "other.dll", "host:kernel32", "explicit"}); reject(p, "unused_binding");
    for (const auto kind : {ServiceKind::nt_kernel, ServiceKind::xbox_device,
                           ServiceKind::xbox_broker, ServiceKind::winrt_activation,
                           ServiceKind::compositor, ServiceKind::storage}) {
        p = base; p.services.push_back({"service-test", kind, "synthetic dependency requirement"});
        reject(p, "service_adapter_missing");
        Session blocked;
        blocked.prepare(p);
        check(!has(blocked, "isolated_backend_required_for_evaluation"),
              "a service requirement does not select a VM backend");
    }
    p = base; p.services.push_back({"invalid-kind", static_cast<ServiceKind>(100), "owned test"});
    reject(p, "invalid_service_kind");
    p = base; p.services.push_back({"missing-evidence", ServiceKind::storage, ""});
    reject(p, "invalid_service");
    p = base; p.services.push_back({"duplicate", ServiceKind::storage, "owned test"});
    p.services.push_back(p.services.front()); reject(p, "invalid_service");
    auto changed = bytes;
    put(changed, 0xdc, 2, 2); write(path, changed);
    reject(profile(path), "activation_model_unsupported");
    {
        auto gui=profile(path);gui.desktop_gui_audit="maintainer-approved GUI preparation of an owned synthetic PE";
        Session audited_gui;
#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
        check(audited_gui.prepare(gui) && audited_gui.report().execution_model=="desktop_gui_audit",
              "explicit GUI audit prepares with the existing hash and import contracts");
        check(!audited_gui.run() && has(audited_gui,"gui_execution_environment_required") &&
              !audited_gui.report().process_id && !audited_gui.report().primary_thread_resumed,
              "GUI preparation never authorizes launching an original server on the host");
#else
        check(!audited_gui.prepare(gui) && has(audited_gui,"native_backend_unavailable"),"GUI audit retains native host constraints");
#endif
        gui.imports.clear();reject(gui,"missing_import");
        gui=profile(path);gui.desktop_gui_audit="owned GUI audit";gui.artifacts[0].sha256=std::string(64,'0');
        reject(gui,"hash_mismatch");
        gui=profile(path);gui.desktop_gui_audit="owned GUI audit";gui.appmodel.manifest="package";
        reject(gui,"invalid_execution_model");
        changed=bytes;put(changed,0xdc,1,2);write(path,changed);
        gui=profile(path);gui.desktop_gui_audit="owned GUI audit";reject(gui,"needs_nt_kernel");
        const auto manifest=temp.root/"profile.txt";
        const auto parse=[&](const std::string& extra,Profile& parsed) {
            {std::ofstream out(manifest);out<<"xboxone-systemos-v1\nprofile \"gui-audit\" \"v1\" synthetic \""<<std::string(64,'0')<<"\"\nentry \"entry\"\n"<<extra;}
            std::string error;return read_profile(manifest,parsed,error);
        };
        Profile parsed;
        check(parse("desktop_gui_audit \"explicit contract evidence\"\n",parsed) && parsed.desktop_gui_audit=="explicit contract evidence",
              "manifest retains explicit GUI audit evidence");
        check(!parse("desktop_gui_audit \"\"\n",parsed),"empty GUI audit evidence is refused");
        check(!parse("desktop_gui_audit \"one\"\ndesktop_gui_audit \"two\"\n",parsed),"duplicate GUI audit records are refused");
        check(!parse("desktop_gui_audit \"one\"\nappmodel \"package\" \"app\" \"evidence\"\n",parsed),"GUI audit cannot select AppModel as a fallback");
    }
    changed=bytes;
    put(changed, 0xdc, 1, 2); write(path, changed); reject(profile(path), "needs_nt_kernel");
    Session kernel_image;
    kernel_image.prepare(profile(path));
    check(std::any_of(kernel_image.report().diagnostics.begin(), kernel_image.report().diagnostics.end(),
                     [](const auto& d) { return d.code == "needs_nt_kernel" &&
                         d.detail.find("backend undecided") != std::string::npos; }),
          "native subsystem does not choose an isolated execution backend");
    changed = bytes; put(changed, 0x96, 0x2002, 2); write(path, changed); reject(profile(path), "entry_not_executable");
    changed = bytes; put(changed, 0x170, 0x20c0); put(changed, 0x174, 64);
    put(changed, 0x2c0, 1); put(changed, 0x2c4, 0x2080);
    put(changed, 0x2cc, 0x2060); put(changed, 0x2d0, 0x2060);
    write(path, changed); reject(profile(path), "delay_imports_unaudited");
    changed = bytes; put(changed, 0x178, 0x20c0); put(changed, 0x17c, 72);
    write(path, changed); reject(profile(path), "clr_activation_unsupported");
    changed = bytes; put(changed, 0x104, 17); write(path, changed); reject(profile(path), "image_invalid");
    changed = bytes; put(changed, 0x84, 0xaa64, 2); write(path, changed); reject(profile(path), "image_invalid");
    write(path, bytes);
    Session audited_only;
    if (audited_only.prepare(base)) {
        check(!audited_only.run(1000), "PE metadata alone does not guarantee OS loader acceptance");
        check(has(audited_only, "native_execution_failed"), "OS loader failure retained explicitly");
        changed = bytes;
        std::fill(changed.begin() + 0x2a2, changed.begin() + 0x2e0, 0);
        const std::string missing = "NonexistentExportM1";
        std::copy(missing.begin(), missing.end(), changed.begin() + 0x2a2);
        write(path, changed); reject(profile(path), "host_symbol_missing");
        write(path, bytes);
    }
    std::vector<unsigned char> xvd(0xe00);
    const std::string magic = "msft-xvd";
    std::copy(magic.begin(), magic.end(), xvd.begin() + 0x200); put(xvd, 0x208, 1);
    const auto container = temp.root / "input.xvd";
    write(container, xvd);
    p = base; p.artifacts.push_back({"container", p.version, container, hash(container), Role::container, "owned fixture"});
    reject(p, "encrypted_container");
    put(xvd, 0x208, 2); write(container, xvd); p.artifacts.back().sha256 = hash(container);
    reject(p, "container_not_executable");
    std::ofstream(temp.root / "resource.dat") << "synthetic resource";
    p = base; p.artifacts.push_back({"resource", "other-version", temp.root / "resource.dat", hash(temp.root / "resource.dat"), Role::resource, "owned asset"});
    reject(p, "version_mismatch");
    const auto manifest = temp.root / "profile.txt";
    { std::ofstream out(manifest); out << "xboxone-systemos-v1\nprofile \"test\" \"1\" synthetic \"" << base.source_sha256
        << "\"\nentry \"entry\"\nartifact \"entry\" \"1\" " << std::quoted(path.generic_string())
        << " \"" << base.artifacts[0].sha256 << "\" executable \"own source\"\n"
           "bind \"entry\" \"kernel32.dll\" \"host:kernel32\" \"documented Windows API\"\n"; }
    Profile parsed;
    std::string error;
    check(read_profile(manifest, parsed, error), "manifest roundtrip: " + error);
    check(parsed.artifacts.size() == 1 && parsed.artifacts[0].path == path, "manifest preserves exact path");
    { std::ofstream out(manifest, std::ios::app); out << "unknown-command success\n"; }
    check(!read_profile(manifest, parsed, error) && parsed.artifacts.empty(), "invalid manifest leaves no usable partial profile");
    { std::ofstream out(manifest); out << "xboxone-systemos-v1\nprofile incomplete\n"; }
    check(!read_profile(manifest, parsed, error), "truncated manifest rejected");
    Session empty;
    check(!empty.run(), "run before prepare rejected");
    Session ready;
    const bool prepared = ready.prepare(base);
    if (prepared) {
        check(ready.report().stage == Stage::prepared && !ready.report().process_id, "prepare does not execute input");
        check(!ready.run(0), "zero timeout rejected");
        changed = bytes; changed.back() = 1; write(path, changed);
        check(!ready.run(), "modified image rejected before launch");
        check(has(ready, "hash_mismatch") && has(ready, "prelaunch_revalidation_failed"), "identity checked again before run");
    } else check(has(ready, "native_backend_unavailable"), "unsupported host is explicit");
}
void native(const fs::path& ok, const fs::path& hang, const fs::path& fail) {
    auto p = profile(ok);
    Session s;
    check(s.prepare(p), "prepare owned AMD64 executable");
    check(s.run(5000), "native memory/thread self-test");
    check(s.report().stage == Stage::exited && s.report().process_id && s.report().primary_thread_resumed,
          "child created, primary thread resumed and exit observed");
    check(s.report().exit_code_available && !s.report().exit_code, "every owned native self-check completed");
    check(s.report().origin == Origin::synthetic, "synthetic execution never attributed to SystemOS");
    check(!s.run(), "session cannot launch twice");
    check(hash(ok) == p.artifacts[0].sha256, "executed input preserved");
    Session failed;
    check(failed.prepare(profile(fail)), "prepare owned failure executable");
    check(!failed.run(), "nonzero exit is failure");
    check(failed.report().stage == Stage::failed && failed.report().exit_code == 27, "exact exit error recorded");
    Session timed;
    check(timed.prepare(profile(hang)), "prepare owned timeout executable");
    const auto start = std::chrono::steady_clock::now();
    check(!timed.run(100), "deadline stops hanging executable");
    check(timed.report().stage == Stage::timed_out, "timeout distinguished from exit");
    check(std::chrono::steady_clock::now() - start < std::chrono::seconds(6), "bounded termination observed");
#ifdef _WIN32
    HANDLE child = OpenProcess(SYNCHRONIZE, FALSE, timed.report().process_id);
    check(!child || WaitForSingleObject(child, 0) == WAIT_OBJECT_0, "no live child left after timeout");
    if (child) CloseHandle(child);
#endif
}
}
int main(int argc, char** argv) {
    if (argc == 1) structural();
    else if (argc == 4) native(fs::u8path(argv[1]), fs::u8path(argv[2]), fs::u8path(argv[3]));
    else return 2;
    std::cout << assertions << " bootstrap assertions; " << failures << " failures\n";
    return failures ? 1 : 0;
}
