// SPDX-License-Identifier: BSD-3-Clause
// Resource indexes of the frameworks that the preparation joined to an application (<framework>.pri). Windows
// loads by itself only the index of the package and those of the frameworks installed beside it.
#include "provider_state.h"

#include <roapi.h>
#include <windows.applicationmodel.resources.core.h>
#include <windows.storage.h>
#include <wrl/client.h>
#include <wrl/implements.h>
#include <wrl/wrappers/corewrappers.h>

#include <thread>

namespace {
using Microsoft::WRL::ComPtr;
using Microsoft::WRL::Wrappers::HStringReference;
namespace storage = ABI::Windows::Storage;
namespace resources = ABI::Windows::ApplicationModel::Resources::Core;
namespace foundation = ABI::Windows::Foundation;

class OneFile : public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::WinRt>,
        foundation::Collections::IIterable<storage::IStorageFile*>, foundation::Collections::IIterator<storage::IStorageFile*>> {
    InspectableClass(L"OneFile", BaseTrust)
public:
    explicit OneFile(storage::IStorageFile* file) : file_(file) {}
    IFACEMETHODIMP First(foundation::Collections::IIterator<storage::IStorageFile*>** out) override {
        done_ = false;
        return QueryInterface(IID_PPV_ARGS(out));
    }
    IFACEMETHODIMP get_Current(storage::IStorageFile** out) override { return done_ ? (*out = nullptr, E_BOUNDS) : file_.CopyTo(out); }
    IFACEMETHODIMP get_HasCurrent(boolean* out) override { *out = !done_; return S_OK; }
    IFACEMETHODIMP MoveNext(boolean* out) override { done_ = true; *out = false; return S_OK; }

private:
    ComPtr<storage::IStorageFile> file_;
    bool done_ = false;
};

HRESULT load(const std::wstring& path) {
    ComPtr<storage::IStorageFileStatics> files;
    ComPtr<foundation::IAsyncOperation<storage::StorageFile*>> opening;
    ComPtr<IAsyncInfo> progress;
    HRESULT hr = RoGetActivationFactory(HStringReference(RuntimeClass_Windows_Storage_StorageFile).Get(), IID_PPV_ARGS(&files));
    if (SUCCEEDED(hr)) hr = files->GetFileFromPathAsync(HStringReference(path.c_str(), static_cast<unsigned>(path.size())).Get(), &opening);
    if (SUCCEEDED(hr)) hr = opening.As(&progress);
    if (FAILED(hr)) return hr;
    AsyncStatus status = AsyncStatus::Started;
    for (int i = 0; i < 1000 && SUCCEEDED(progress->get_Status(&status)) && status == AsyncStatus::Started; ++i) Sleep(5);
    if (status == AsyncStatus::Error) { HRESULT failed = E_FAIL; progress->get_ErrorCode(&failed); return failed; }
    if (status != AsyncStatus::Completed) return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
    ComPtr<storage::IStorageFile> file;
    ComPtr<resources::IResourceManagerStatics> managers;
    ComPtr<resources::IResourceManager> manager;
    hr = opening->GetResults(&file);
    if (SUCCEEDED(hr)) hr = RoGetActivationFactory(HStringReference(RuntimeClass_Windows_ApplicationModel_Resources_Core_ResourceManager).Get(), IID_PPV_ARGS(&managers));
    if (SUCCEEDED(hr)) hr = managers->get_Current(&manager);
    return SUCCEEDED(hr) ? manager->LoadPriFiles(Microsoft::WRL::Make<OneFile>(file.Get()).Get()) : hr;
}
} // namespace

void load_resource_indexes(const std::wstring& folder) {
    WIN32_FIND_DATAW found;
    const HANDLE search = FindFirstFileW((folder + L"*.pri").c_str(), &found);
    if (search == INVALID_HANDLE_VALUE) return;
    do {
        const std::wstring name = found.cFileName;
        if (!_wcsicmp(name.c_str(), L"resources.pri")) continue;
        // The caller may be the application's window thread, which must not wait for its own work.
        std::thread([&] {
            RoInitialize(RO_INIT_MULTITHREADED);
            log("resources of %ls -> 0x%08lx", name.c_str(), load(folder + name));
            RoUninitialize();
        }).join();
    } while (FindNextFileW(search, &found));
    FindClose(search);
}
