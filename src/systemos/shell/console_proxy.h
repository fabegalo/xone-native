// SPDX-License-Identifier: BSD-3-Clause
#pragma once
// The connection between the console's applications and the classes the compositor owns, as on a
// console: the objects live in the compositor's process and the console's own marshaling library
// (xosproxy.dll) carries the calls. The library is registered for this process alone, and the host
// hands each reference over in a file of the package's temporary folder, so nothing is published to
// the user's Windows.
#include <windows.h>
#include <objbase.h>

#include <cstddef>

namespace console_proxy {
inline constexpr wchar_t library_name[] = L"xosproxy.dll";
inline constexpr GUID library_class = {0x8240c09f, 0xe1d0, 0x4dc7, {0xa9, 0x0d, 0xb8, 0x29, 0x0d, 0x04, 0x91, 0x3b}};
struct Class { const wchar_t *name, *file; GUID interfaces[3]; }; // the first one carries the reference
inline constexpr Class shared[] = {
    {L"Windows.Xbox.XboxUI.Chrome.ApplicationManagementServer", L"server.ref", {{0x7e7a9394, 0x147d, 0x5ec4, {0xb3, 0xf0, 0xda, 0x61, 0x34, 0x13, 0x52, 0x70}}}},
    {L"Windows.Xbox.ApplicationModel.GuideManager", L"guide.ref", {{0xd3d392fd, 0xc9f5, 0x440a, {0xaa, 0x89, 0xc3, 0x22, 0xa1, 0x9c, 0xfa, 0x24}}}},
    {L"Windows.Xbox.ApplicationModel.StartViewManager", L"start.ref", {{0xecfee1b9, 0xb5fd, 0x4d31, {0xae, 0xdd, 0x24, 0xaa, 0x95, 0xdc, 0x1c, 0x53}},
                                                                       {0x8d5a08ff, 0x748c, 0x4956, {0xb8, 0x2b, 0xfa, 0xda, 0xd0, 0x7a, 0x6b, 0x0e}}}},
    {L"Windows.Xbox.ApplicationModel.BackstackManager", L"backstack.ref", {{0xc0fa63cb, 0x8893, 0x40ff, {0xbb, 0x75, 0x71, 0x51, 0x8d, 0xc7, 0x10, 0xe2}}}},
    {L"Windows.Xbox.UI.Internal.TCUIStateManager", L"request.ref", {{0xd749218b, 0x67bb, 0x412c, {0x8e, 0xcc, 0xa7, 0x4c, 0x15, 0x79, 0x4e, 0x51}},
                                                                     {0x0f4e62df, 0x6fd1, 0x41a8, {0xbf, 0x7a, 0xd3, 0xe6, 0xc4, 0x08, 0xae, 0x62}},
                                                                     {0xfd5ed053, 0x07c3, 0x422a, {0xa4, 0x46, 0x7e, 0x72, 0xdd, 0x18, 0x3a, 0x13}}}},
};

struct Plain : IUnknown { // never called and never handed out
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        *out = iid == __uuidof(IUnknown) || iid == face ? this : nullptr;
        return *out ? S_OK : E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return 2; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    GUID face{};
};

// Registrations belong to a COM apartment: call it on the thread that marshals or receives a class.
inline HRESULT register_library(const wchar_t* path) {
    const HMODULE module = LoadLibraryExW(path, nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!module) return HRESULT_FROM_WIN32(GetLastError());
    const auto get = reinterpret_cast<HRESULT(WINAPI*)(REFCLSID, REFIID, void**)>(GetProcAddress(module, "DllGetClassObject"));
    IUnknown* factory = nullptr;
    HRESULT hr = get ? get(library_class, IID_PPV_ARGS(&factory)) : E_NOTIMPL;
    if (FAILED(hr)) return hr;
    DWORD cookie = 0; // for the life of the process
    hr = CoRegisterClassObject(library_class, factory, CLSCTX_INPROC_SERVER, REGCLS_MULTIPLEUSE, &cookie);
    factory->Release();
    // COM handles these agile objects in the neutral apartment, which does not see the registration.
    // An ordinary object of the same interface makes COM load the library here first.
    static Plain plain[ARRAYSIZE(shared)][ARRAYSIZE(shared[0].interfaces)];
    for (std::size_t i = 0; i < ARRAYSIZE(shared); ++i) for (std::size_t j = 0; j < ARRAYSIZE(shared[i].interfaces); ++j) {
        const GUID& face = shared[i].interfaces[j];
        if (FAILED(hr) || face == GUID{}) continue;
        IStream* stream = nullptr;
        plain[i][j].face = face;
        hr = CoRegisterPSClsid(face, library_class);
        if (SUCCEEDED(hr)) hr = CreateStreamOnHGlobal(nullptr, TRUE, &stream);
        if (FAILED(hr)) break;
        hr = CoMarshalInterface(stream, face, &plain[i][j], MSHCTX_LOCAL, nullptr, MSHLFLAGS_TABLESTRONG);
        stream->Release();
    }
    return hr;
}
} // namespace console_proxy
