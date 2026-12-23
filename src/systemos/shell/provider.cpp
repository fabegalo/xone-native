// SPDX-License-Identifier: BSD-3-Clause
// In-process WinRT provider loaded by the original dashboard inside its app container and by the compositor's host.
// It answers the console-only classes whose original server needs console services that
// Windows lacks. The interface table (provider.tbl) is generated locally from the user's own
// console metadata by tools/systemos_shell.py; no console definition is compiled in here.
//  - package/app/storage queries answer from catalog/*.tsv, built from real manifests;
//  - the classes in console_proxy.h, such as the launch server, are the compositor's own objects;
//  - every other member returns an empty value. provider.log records unknown requests.
#include "console_proxy.h"
#include "provider_state.h"

#include <windows.h>
#include <roapi.h>
#include <winstring.h>
#include <activation.h>
#include <appmodel.h>
#include <objidl.h>
#include <weakreference.h>
#include <windows.foundation.h>
#include <windows.system.h>
#include <windows.ui.core.h>
#include <wrl/client.h>
#include <wrl/wrappers/corewrappers.h>

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace {
constexpr int max_methods = 128;     // vtable slots after IInspectable; the table loader enforces it
constexpr int max_slot = 15;         // highest ABI argument a thunk forwards

enum OutKind { out_zero, out_object, out_string, out_array, out_token };
enum Special { plain, async_info, async_operation, collection };
struct Out { int slot, kind, size, type; };
struct Method { std::string name; std::vector<Out> outs; };
struct Iface { GUID iid{}; int special = plain; std::string name, short_name; std::vector<Method> methods; };
struct Type { std::wstring name; std::vector<int> faces; };
struct Class { std::wstring name; int instance = -1; std::vector<int> faces; };
std::vector<Iface> ifaces;
std::vector<Type> types;
std::vector<Class> classes;
std::vector<std::wstring> originals; // classes of the console's xbox.shell.api.dll

// One package/application row; the library drive reuses size (total) and version (free).
struct App {
    std::wstring aumid, family, full, name, publisher, description, logo, wide, small_logo, splash;
    unsigned color = 0, title = 0;
    GUID content{}, scid{};
    bool game = false;
    unsigned long long size = 0, version = 0;
    long long last = 0;
    bool listed = false;
    std::wstring protocols; // of its original manifest, each one between spaces
};
std::vector<App> apps;
App disk;
constexpr wchar_t disk_text[] = L"6f3c1d52-8a57-4f0e-9b21-5d0c7e44a190"; // local identifier of the library drive
constexpr GUID disk_id = {0x6f3c1d52, 0x8a57, 0x4f0e, {0x9b, 0x21, 0x5d, 0x0c, 0x7e, 0x44, 0xa1, 0x90}};

HMODULE self_module = nullptr;
std::atomic<long long> next_token{1};
std::atomic<const wchar_t*> focused_application{L"Xbox.Dashboard_8wekyb3d8bbwe!Xbox.Dashboard.Application"}; // in the compositor's process

} // namespace
void log(const char* format, ...) {
    static const HANDLE file = [] {
        wchar_t path[MAX_PATH + 16];
        const DWORD n = GetTempPathW(MAX_PATH, path);
        if (!n || n > MAX_PATH) return INVALID_HANDLE_VALUE;
        wcscat_s(path, L"provider.log");
        return CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, CREATE_ALWAYS, 0, nullptr);
    }();
    static std::atomic<int> lines{0};
    if (file == INVALID_HANDLE_VALUE || lines++ > 4000) return;
    char text[1024];
    int n = sprintf_s(text, "%llu ", GetTickCount64());
    va_list args;
    va_start(args, format);
    const int body = _vsnprintf_s(text + n, sizeof text - n - 1, _TRUNCATE, format, args);
    va_end(args);
    n = body < 0 ? static_cast<int>(strlen(text)) : n + body;
    text[n++] = '\n';
    DWORD written = 0;
    WriteFile(file, text, static_cast<DWORD>(n), &written, nullptr);
}
namespace {

std::string read_file(const std::wstring& path) {
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) { log("cannot open %ls: %lu", path.c_str(), GetLastError()); return {}; }
    LARGE_INTEGER size{};
    std::string text;
    if (GetFileSizeEx(file, &size) && size.QuadPart > 0 && size.QuadPart < (32 << 20)) {
        text.resize(static_cast<std::size_t>(size.QuadPart));
        DWORD read = 0;
        if (!ReadFile(file, text.data(), static_cast<DWORD>(text.size()), &read, nullptr)) read = 0;
        text.resize(read);
    }
    CloseHandle(file);
    return text;
}

std::wstring wide(const std::string& text) {
    std::wstring result(text.size(), L'\0');
    result.resize(MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(), static_cast<int>(result.size())));
    return result;
}

template <class F> void each_row(const std::string& text, F visit) {
    for (std::size_t at = 0; at < text.size();) {
        std::size_t end = text.find('\n', at);
        if (end == text.npos) end = text.size();
        std::vector<std::string> fields;
        for (std::size_t start = at; start <= end;) {
            std::size_t tab = text.find('\t', start);
            if (tab == text.npos || tab > end) tab = end;
            fields.push_back(text.substr(start, tab - start));
            start = tab + 1;
        }
        at = end + 1;
        visit(fields);
    }
}

GUID guid(const std::string& text) {
    GUID value{};
    if (FAILED(CLSIDFromString((L"{" + wide(text) + L"}").c_str(), &value))) value = {};
    return value;
}

std::vector<int> numbers(const std::string& text) {
    std::vector<int> result;
    for (const char* p = text.c_str(); *p;) {
        char* end = nullptr;
        result.push_back(static_cast<int>(strtol(p, &end, 10)));
        if (end == p) break;
        p = *end ? end + 1 : end;
    }
    return result;
}

// Rows: I guid special name | M name slot,kind,size,type... | T faces name | C instance faces name | O name
bool load_table(const std::wstring& path) {
    bool valid = true;
    each_row(read_file(path), [&](const std::vector<std::string>& f) {
        if (f[0] == "I" && f.size() == 4) {
            Iface i;
            i.iid = guid(f[1]);
            i.special = atoi(f[2].c_str());
            i.name = f[3];
            // The last dotted part before any generic argument list.
            const auto head = i.name.substr(0, i.name.find('<'));
            i.short_name = head.substr(head.rfind('.') + 1);
            ifaces.push_back(std::move(i));
        } else if (f[0] == "M" && f.size() >= 2 && !ifaces.empty()) {
            Method m{f[1], {}};
            for (std::size_t n = 2; n < f.size(); ++n) {
                const auto v = numbers(f[n]);
                if (v.size() != 4 || v[0] < 1 || v[0] + (v[1] == out_array) > max_slot || v[2] < 0 || v[2] > 256) { valid = false; continue; }
                m.outs.push_back({v[0], v[1], v[2], v[3]});
            }
            ifaces.back().methods.push_back(std::move(m));
            if (ifaces.back().methods.size() > max_methods) valid = false;
        } else if (f[0] == "T" && f.size() == 3) types.push_back({wide(f[2]), numbers(f[1])});
        else if (f[0] == "C" && f.size() == 4) classes.push_back({wide(f[3]), atoi(f[1].c_str()), numbers(f[2])});
        else if (f[0] == "O" && f.size() == 2) originals.push_back(wide(f[1]));
    });
    const auto known = [&](const std::vector<int>& faces) {
        return std::all_of(faces.begin(), faces.end(), [](int i) { return i >= 0 && i < static_cast<int>(ifaces.size()); });
    };
    const auto type_known = [](int t) { return t >= -1 && t < static_cast<int>(types.size()); };
    for (const auto& t : types) valid = valid && !t.faces.empty() && known(t.faces);
    for (const auto& c : classes) valid = valid && known(c.faces) && type_known(c.instance);
    for (const auto& i : ifaces) for (const auto& m : i.methods) for (const auto& o : m.outs) valid = valid && type_known(o.type);
    return valid && !classes.empty();
}

void load_catalog(const std::wstring& path) {
    const auto image = [](const std::string& name) { return name.empty() ? std::wstring{} : L"ms-appx:///catalog/" + wide(name); };
    const auto number = [](const std::string& s) { return strtoull(s.c_str(), nullptr, 10); };
    each_row(read_file(path), [&](const std::vector<std::string>& f) {
        if (f.size() == 4 && f[0] == "#disk") {
            disk.name = wide(f[1]); disk.size = number(f[2]); disk.version = number(f[3]);
        }
        if (f.size() != 19 && f.size() != 20) return; // a title has no protocols
        App a;
        a.aumid = wide(f[0]); a.family = wide(f[1]); a.full = wide(f[2]); a.name = wide(f[3]); a.publisher = wide(f[4]); a.description = wide(f[5]);
        a.logo = image(f[6]); a.wide = image(f[7]); a.small_logo = image(f[8]); a.splash = image(f[9]);
        a.color = static_cast<unsigned>(number(f[10])); a.title = static_cast<unsigned>(number(f[11]));
        a.content = guid(f[12]); a.scid = guid(f[13]);
        a.game = f[14] == "1"; a.size = number(f[15]); a.version = number(f[16]);
        a.last = static_cast<long long>(number(f[17])); a.listed = f[18] == "1";
        if (f.size() == 20) a.protocols = L" " + wide(f[19]) + L" ";
        apps.push_back(std::move(a));
    });
}

using Microsoft::WRL::ComPtr;
using Microsoft::WRL::Wrappers::HStringReference;

std::wstring exchanged(const wchar_t* name) { // a file the host leaves in the temporary folder
    wchar_t path[MAX_PATH + 1];
    const DWORD n = GetTempPathW(MAX_PATH, path);
    return n && n <= MAX_PATH ? path + std::wstring(name) : std::wstring{};
}
bool title_on_screen() { return GetFileAttributesW(exchanged(L"title.on").c_str()) != INVALID_FILE_ATTRIBUTES; }

std::wstring beside(const wchar_t* name) { // a file next to this module
    std::wstring path(32768, L'\0');
    path.resize(GetModuleFileNameW(self_module, path.data(), static_cast<DWORD>(path.size())));
    return path.substr(0, path.rfind(L'\\') + 1) + name;
}

void answer_system_classes();
bool initialize() {
    static const bool ready = [] {
        const bool table = load_table(beside(L"provider.tbl"));
        load_catalog(beside(L"catalog\\games.tsv"));
        load_catalog(beside(L"catalog\\system.tsv"));
        log("table=%d classes=%zu originals=%zu interfaces=%zu applications=%zu", table, classes.size(), originals.size(), ifaces.size(), apps.size());
        load_resource_indexes(beside(L""));
        if (table) answer_system_classes();
        return table;
    }();
    return ready;
}

// --- Generic objects ----------------------------------------------------------
struct Object;
struct Face { void** vtable; Object* object; const Iface* iface; }; // iface null: IActivationFactory
struct Object {
    std::atomic<long> references{1};
    const wchar_t* name = nullptr;
    const Class* factory = nullptr;
    std::vector<Face> faces;
    std::atomic<IUnknown*> marshaler{nullptr};
    const App* app = nullptr;
    std::vector<const App*> items;
    std::atomic<unsigned> position{0};
    bool succeeded = false; // the result of an operation that says so
    ~Object() { if (auto* m = marshaler.load()) m->Release(); }
};
void* vtable[6 + max_methods];

IUnknown* identity(Object* o) { return reinterpret_cast<IUnknown*>(o->faces.data()); }

struct Weak final : IWeakReference { // Provider objects live for the session, so a strong hold is enough.
    std::atomic<long> references{1};
    IUnknown* target;
    explicit Weak(IUnknown* t) : target(t) { target->AddRef(); }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (iid != __uuidof(IUnknown) && iid != __uuidof(IWeakReference)) { *out = nullptr; return E_NOINTERFACE; }
        *out = this; ++references; return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references; }
    ULONG STDMETHODCALLTYPE Release() override { const long n = --references; if (!n) { target->Release(); delete this; } return n; }
    HRESULT STDMETHODCALLTYPE Resolve(REFIID iid, IInspectable** out) override { return target->QueryInterface(iid, reinterpret_cast<void**>(out)); }
};
struct WeakSource final : IWeakReferenceSource {
    std::atomic<long> references{1};
    IUnknown* target;
    explicit WeakSource(IUnknown* t) : target(t) { target->AddRef(); }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (iid != __uuidof(IWeakReferenceSource)) return target->QueryInterface(iid, out);
        *out = this; ++references; return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references; }
    ULONG STDMETHODCALLTYPE Release() override { const long n = --references; if (!n) { target->Release(); delete this; } return n; }
    HRESULT STDMETHODCALLTYPE GetWeakReference(IWeakReference** out) override { *out = new Weak(target); return S_OK; }
};

HRESULT STDMETHODCALLTYPE query(Face* self, REFIID iid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    Object* o = self->object;
    if (iid == __uuidof(IUnknown) || iid == __uuidof(IInspectable) || iid == __uuidof(IAgileObject) ||
        (iid == __uuidof(IActivationFactory) && !o->faces[0].iface)) { ++o->references; *out = o->faces.data(); return S_OK; }
    for (auto& face : o->faces) if (face.iface && face.iface->iid == iid) { ++o->references; *out = &face; return S_OK; }
    if (iid == __uuidof(IMarshal)) {
        if (!o->marshaler) {
            IUnknown *created = nullptr, *expected = nullptr;
            const HRESULT hr = CoCreateFreeThreadedMarshaler(identity(o), &created);
            if (FAILED(hr)) return hr;
            if (!o->marshaler.compare_exchange_strong(expected, created)) created->Release();
        }
        return o->marshaler.load()->QueryInterface(iid, out);
    }
    if (iid == __uuidof(IWeakReferenceSource)) { *out = new WeakSource(identity(o)); return S_OK; }
    return E_NOINTERFACE;
}
ULONG STDMETHODCALLTYPE add_ref(Face* self) { return ++self->object->references; }
ULONG STDMETHODCALLTYPE release(Face* self) {
    Object* o = self->object;
    const long n = --o->references;
    if (!n) delete o;
    return n;
}
HRESULT STDMETHODCALLTYPE get_iids(void*, ULONG* count, IID** iids) { *count = 0; *iids = nullptr; return S_OK; }
HRESULT STDMETHODCALLTYPE get_name(Face* self, HSTRING* out) {
    return WindowsCreateString(self->object->name, static_cast<UINT32>(wcslen(self->object->name)), out);
}
HRESULT STDMETHODCALLTYPE get_trust(void*, TrustLevel* level) { *level = BaseTrust; return S_OK; }

Object* make(const wchar_t* name, const std::vector<int>& faces, const Class* factory) {
    auto* o = new Object;
    o->name = name;
    o->factory = factory;
    o->faces.reserve(faces.size() + 1);
    if (factory) o->faces.push_back({vtable, o, nullptr});
    for (const int i : faces) o->faces.push_back({vtable, o, &ifaces[i]});
    return o;
}
Object* make(int type) { return make(types[type].name.c_str(), types[type].faces, nullptr); }

// --- Catalog answers ----------------------------------------------------------
using Arguments = unsigned long long*;
template <class T> void store(unsigned long long address, T value) { *reinterpret_cast<T*>(address) = value; }
const wchar_t* text_of(unsigned long long string) { return WindowsGetStringRawBuffer(reinterpret_cast<HSTRING>(string), nullptr); }
long long ticks(long long unix_seconds) { return unix_seconds ? (unix_seconds + 11644473600LL) * 10000000LL : 0; }

int element_type(const Iface& f) {
    for (const auto& m : f.methods) if ((m.name == "GetAt" || m.name == "get_Current") && !m.outs.empty()) return m.outs[0].type;
    return -1;
}
HRESULT child(int type, const App* app, unsigned long long out) {
    store<void*>(out, nullptr);
    if (type < 0) return E_NOTIMPL;
    auto* o = make(type);
    o->app = app;
    store<void*>(out, o->faces.data());
    return S_OK;
}
HRESULT list(int type, std::vector<const App*> items, unsigned long long out) {
    store<void*>(out, nullptr);
    if (type < 0) return E_NOTIMPL;
    auto* o = make(type);
    o->items = std::move(items);
    store<void*>(out, o->faces.data());
    return S_OK;
}
template <class F> std::vector<const App*> where(F match) {
    std::vector<const App*> found;
    for (const auto& a : apps) if (match(a)) found.push_back(&a);
    return found;
}
HRESULT first(int type, const std::vector<const App*>& found, unsigned long long out) {
    if (!found.empty()) return child(type, found[0], out);
    store<void*>(out, nullptr);
    return S_OK;
}

bool collection_member(Object* o, const Iface& f, const Method& m, Arguments a, HRESULT& hr) {
    auto& items = o->items;
    const int element = element_type(f);
    const auto& n = m.name;
    const auto child = [](int type, const App* app, unsigned long long out) { // a list of names holds application ids
        if (type >= 0) return ::child(type, app, out);
        return WindowsCreateString(app->aumid.c_str(), static_cast<UINT32>(app->aumid.size()), reinterpret_cast<HSTRING*>(out));
    };
    if (n == "get_Size") store(a[1], static_cast<unsigned>(items.size()));
    else if (n == "GetAt") {
        const auto index = static_cast<unsigned>(a[1]);
        if (index < items.size()) hr = child(element, items[index], a[2]);
        else { store<void*>(a[2], nullptr); hr = E_BOUNDS; }
    } else if (n == "First") hr = list(m.outs[0].type, items, a[1]);
    else if (n == "get_HasCurrent") store(a[1], o->position < items.size());
    else if (n == "get_Current") {
        const unsigned at = o->position;
        if (at < items.size()) hr = child(element, items[at], a[1]);
        else { store<void*>(a[1], nullptr); hr = E_BOUNDS; }
    } else if (n == "MoveNext") {
        if (o->position < items.size()) ++o->position;
        store(a[1], o->position < items.size());
    } else if (n == "GetMany") {
        const bool iterator = f.short_name.rfind("IIterator", 0) == 0;
        const unsigned start = iterator ? o->position.load() : static_cast<unsigned>(a[1]);
        const auto capacity = static_cast<unsigned>(a[iterator ? 1 : 2]);
        const auto buffer = a[iterator ? 2 : 3];
        unsigned count = 0;
        while (count < capacity && start + count < items.size() &&
               SUCCEEDED(hr = child(element, items[start + count], buffer + count * sizeof(void*)))) ++count;
        if (iterator) o->position += count;
        store(a[iterator ? 3 : 4], count);
    } else return false;
    return true;
}

bool application_member(const App& x, const Iface& f, const Method& m, unsigned long long out, HRESULT& hr) {
    const auto& n = m.name;
    const auto text = [&](const std::wstring& v) { hr = WindowsCreateString(v.c_str(), static_cast<UINT32>(v.size()), reinterpret_cast<HSTRING*>(out)); return true; };
    const auto value = [&](auto v) { store(out, v); return true; };
    if (f.short_name == "IRecentApplicationEntry") {
        if (n == "get_ContentId") return value(x.content);
        if (n == "get_LastActiveTime") return value(ticks(x.last));
    } else if (f.short_name == "ISpeechLanguage") {
        if (n == "get_LanguageTag") return text(x.aumid);
        if (n == "get_IsDefault") return value(true);
    } else if (f.short_name == "IApplicationEntry") {
        if (n == "get_Aumid") return text(x.aumid);
    } else if (f.short_name == "IStorageDevice") {
        if (n == "get_Name" || n == "get_VolumeName") return text(x.name);
        if (n == "get_DeviceId") return text(disk_text);
        if (n == "get_TotalSpace") return value(x.size);
        if (n == "get_FreeSpace") return value(x.version);
        if (n == "get_IsDefaultInstallLocation" || n == "get_IsConfigured" || n == "get_IsInternal" || n == "get_IsSystem" ||
            n == "get_IsAttachedDuringBoot") return value(true);
    } else if (f.short_name == "IAppInfo") {
        if (n == "get_Package") { hr = child(m.outs[0].type, &x, out); return true; }
        if (n == "get_PackageRelativeId") return text(x.aumid.substr(x.aumid.find(L'!') + 1));
        if (n == "get_ShortName" || n == "get_LongName") return text(x.name);
        if (n == "get_Description") return text(x.description);
        if (n == "get_ForegroundText") return text(L"light");
        if (n == "get_BackgroundColor") return value(x.color);
        if (n == "get_Logo") return text(x.logo);
        if (n == "get_WideLogo") return text(x.wide);
        if (n == "get_SmallLogo") return text(x.small_logo);
        if (n == "get_SplashScreen") return text(x.splash);
        if (n == "get_Aumid") return text(x.aumid);
        if (n == "get_TitleId") return value(x.title);
        if (n == "get_PrimaryServiceConfigId") return value(x.scid);
    } else if (f.short_name == "IPackageInfo") {
        if (n == "get_PackageInstanceId" || n == "get_FullName") return text(x.full);
        if (n == "get_FamilyName") return text(x.family);
        if (n == "get_PublisherName") return text(x.publisher);
        if (n == "get_DeviceId") return value(disk_id);
        if (n == "get_ContentType") return value(x.game ? 0u : 1u); // Game, App
        if (n == "get_IsInbox") return value(!x.game);
        if (n == "get_HasContentId") return value(true);
        if (n == "get_Version") return value(x.version);
        if (n == "get_Size") return value(x.size);
        if (n == "get_ContentId" || n == "get_ProductId") return value(x.content);
        if (n == "get_OsEnvironment" || n == "get_Generation") return value(x.game ? 1u : 0u); // Era
        if (n == "get_InstallDate" || n == "get_UpdateDate") return value(ticks(x.last));
        if (n == "get_Apps") { hr = list(m.outs[0].type, {&x}, out); return true; }
        if (n == "get_FirstVisibleApp") { hr = child(m.outs[0].type, &x, out); return true; }
        if (n == "get_Dlc") return value(static_cast<void*>(nullptr));
    }
    return false;
}

// "Back" on the first page of an application: the console's launcher passes it to the original ApplicationManagement,
// whose server in the compositor decides what comes to the front. It is queued there, so the caller does not wait.
bool navigate_back() {
    constexpr GUID management = {0x3f3d7206, 0x64c3, 0x4aef, {0x87, 0x7b, 0x57, 0x67, 0xba, 0x15, 0xa8, 0x8c}}; // IApplicationManagementStatics
    constexpr int slot = 18; // NavigateBack(user, out event)
    ComPtr<IUnknown> statics;
    UINT32 event = 0;
    HRESULT hr = RoGetActivationFactory(HStringReference(L"Windows.Xbox.ApplicationModel.ApplicationManagement").Get(), management, reinterpret_cast<void**>(statics.GetAddressOf()));
    if (SUCCEEDED(hr)) hr = reinterpret_cast<HRESULT(STDMETHODCALLTYPE*)(IUnknown*, IUnknown*, UINT32*)>((*reinterpret_cast<void***>(statics.Get()))[slot])(statics.Get(), nullptr, &event);
    log("back to what was there before -> 0x%08lx", hr);
    return SUCCEEDED(hr);
}

bool catalog_member(Object* o, const Iface& f, const Method& m, Arguments a, HRESULT& hr) {
    hr = S_OK;
    if (f.special == collection && !o->items.empty()) return collection_member(o, f, m, a, hr);
    const auto& n = m.name;
    const int type = m.outs.empty() ? -1 : m.outs[0].type;
    const auto by_title = [&](unsigned id) { return where([&](const App& x) { return x.title && x.title == id; }); };
    if (f.short_name == "ISpeechLanguageSupportInternal") { // a console has at least its own language; no kind of recognition comes with it here
        static const App language = [] {
            App a;
            wchar_t name[LOCALE_NAME_MAX_LENGTH] = L"";
            GetUserDefaultLocaleName(name, LOCALE_NAME_MAX_LENGTH);
            a.aumid = name;
            return a;
        }();
        hr = n == "get_DefaultSpeechLanguage" ? child(type, &language, a[1]) : list(type, {&language}, a[m.outs[0].slot]);
        return true;
    }
    if (f.short_name == "IAppInfoStatics") {
        if (n == "FindByAumid") { hr = first(type, where([&](const App& x) { return !_wcsicmp(x.aumid.c_str(), text_of(a[1])); }), a[2]); return true; }
        if (n == "FindByTitleId") { hr = list(type, by_title(static_cast<unsigned>(a[1])), a[2]); return true; }
    } else if (f.short_name == "IPackageInfoStatics") {
        std::vector<const App*> found;
        if (n == "Find") {
            const int filter = static_cast<int>(a[1]); // All, GamesAndApps, Games, Apps
            found = where([&](const App& x) { return filter == 0 || (filter == 1 && x.listed) || (filter == 2 && x.game) || (filter == 3 && !x.game && x.listed); });
        } else if (n == "FindByContentId" || n == "FindByProductId") found = where([&](const App& x) { return x.content == *reinterpret_cast<const GUID*>(a[1]); });
        else if (n == "FindByTitleId") found = by_title(static_cast<unsigned>(a[1]));
        else if (n == "FindUniversalPackagesByFamilyName") found = where([&](const App& x) { return !x.game && !_wcsicmp(x.family.c_str(), text_of(a[1])); });
        else if (n == "FindByPackageInstanceId" || n == "FindByFullName") {
            hr = first(type, where([&](const App& x) { return !_wcsicmp(x.full.c_str(), text_of(a[1])); }), a[2]);
            return true;
        } else return false;
        hr = list(type, std::move(found), a[m.outs[0].slot]);
        return true;
    } else if (f.short_name == "IRecentApplicationCollection" && n == "GetView") {
        auto found = where([](const App& x) { return x.game && x.last; });
        std::sort(found.begin(), found.end(), [](const App* l, const App* r) { return l->last > r->last; });
        hr = list(type, std::move(found), a[1]);
        return true;
    } else if (f.short_name == "IFocusManagementStatics" && n == "get_FocusedApplication") {
        wchar_t id[APPLICATION_USER_MODEL_ID_MAX_LENGTH] = L""; // the application that asks, unless a title has the screen
        UINT32 length = static_cast<UINT32>(std::size(id));
        const LONG found = GetCurrentApplicationUserModelId(&length, id);
        if (found == APPMODEL_ERROR_NO_APPLICATION) wcscpy_s(id, focused_application.load()); // the launch server asks who may navigate
        else if (found != ERROR_SUCCESS || title_on_screen()) id[0] = 0;
        hr = WindowsCreateString(id, static_cast<UINT32>(wcslen(id)), reinterpret_cast<HSTRING*>(a[1]));
        return true;
    } else if (f.short_name == "IUserManagerStatics2" && n == "CreateInternalWatcher") { // Windows' public one
        ComPtr<ABI::Windows::System::IUserStatics> users;
        hr = RoGetActivationFactory(HStringReference(RuntimeClass_Windows_System_User).Get(), IID_PPV_ARGS(&users));
        if (SUCCEEDED(hr)) hr = users->CreateWatcher(reinterpret_cast<ABI::Windows::System::IUserWatcher**>(a[1]));
        log("user watcher -> 0x%08lx", hr);
        return true;
    } else if (f.short_name == "IProtocolQueryStatics" && n == "FindAumidsForScheme") { // an application that is not installed fails later, as such
        std::wstring scheme = L" " + std::wstring(text_of(a[1])) + L" ";
        CharLowerBuffW(scheme.data(), static_cast<DWORD>(scheme.size()));
        hr = list(type, where([&](const App& x) { return x.protocols.find(scheme) != std::wstring::npos; }), a[2]);
        return true;
    } else if (f.short_name == "ILauncherStatics" && n == "NavigateBackAsync") {
        auto* const operation = make(type);
        operation->succeeded = navigate_back();
        store<void*>(a[1], operation->faces.data());
        return true;
    } else if (f.special == async_operation && n == "GetResults" && o->succeeded) {
        store<boolean>(a[1], true);
        return true;
    } else if (f.short_name == "IStorageDeviceView" && n == "get_Items" && disk.size) {
        hr = list(type, {&disk}, a[1]);
        return true;
    }
    return o->app && application_member(*o->app, f, m, a[1], hr);
}

HRESULT call(Face* self, int slot, Arguments a) {
    Object* o = self->object;
    if (!self->iface) { // IActivationFactory::ActivateInstance
        if (slot || !o->factory) return E_NOTIMPL;
        store<void*>(a[1], nullptr);
        if (o->factory->instance < 0) return E_NOTIMPL;
        store<void*>(a[1], make(o->factory->instance)->faces.data());
        return S_OK;
    }
    const auto& f = *self->iface;
    if (slot >= static_cast<int>(f.methods.size())) return E_NOTIMPL;
    const auto& m = f.methods[slot];
    HRESULT hr = S_OK;
    if (catalog_member(o, f, m, a, hr)) return hr;
    if (f.special == collection && (m.name == "GetAt" || m.name == "Lookup")) return E_BOUNDS;
    if (f.special == async_info && (m.name == "get_Status" || m.name == "get_Id")) { store(a[1], 1); return S_OK; } // Completed
    if (f.special == async_operation && m.name == "put_Completed") {
        if (void* handler = reinterpret_cast<void*>(a[1])) // Empty operations are already complete.
            reinterpret_cast<HRESULT(STDMETHODCALLTYPE*)(void*, void*, int)>((*static_cast<void***>(handler))[3])(handler, self, 1);
        return S_OK;
    }
    hr = S_OK;
    for (const auto& out : m.outs) {
        const auto p = a[out.slot];
        if (p < 0x10000) { hr = E_POINTER; continue; }
        if (out.kind == out_object && out.type >= 0) store<void*>(p, make(out.type)->faces.data());
        else if (out.kind == out_array) { store(p, 0u); if (a[out.slot + 1] > 0x10000) store<void*>(a[out.slot + 1], nullptr); }
        else if (out.kind == out_token) store(p, next_token++);
        else memset(reinterpret_cast<void*>(p), 0, static_cast<std::size_t>(out.size));
    }
    return hr;
}

template <int Slot> HRESULT STDMETHODCALLTYPE thunk(Face* self, unsigned long long a1, unsigned long long a2, unsigned long long a3,
        unsigned long long a4, unsigned long long a5, unsigned long long a6, unsigned long long a7, unsigned long long a8,
        unsigned long long a9, unsigned long long a10, unsigned long long a11, unsigned long long a12, unsigned long long a13,
        unsigned long long a14, unsigned long long a15) {
    unsigned long long a[1 + max_slot] = {0, a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11, a12, a13, a14, a15};
    try { return call(self, Slot, a); } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
}
template <int... Slot> void fill(std::integer_sequence<int, Slot...>) {
    void* const base[] = {reinterpret_cast<void*>(query), reinterpret_cast<void*>(add_ref), reinterpret_cast<void*>(release),
        reinterpret_cast<void*>(get_iids), reinterpret_cast<void*>(get_name), reinterpret_cast<void*>(get_trust)};
    std::copy(std::begin(base), std::end(base), vtable);
    ((vtable[6 + Slot] = reinterpret_cast<void*>(&thunk<Slot>)), ...);
}

// --- Classes of the compositor ------------------------------------------------
// The original objects, in the compositor's process. There is no substitute when it does not offer them.
HRESULT compositor_class(const console_proxy::Class& shared, IActivationFactory** out) {
    thread_local const HRESULT ready = console_proxy::register_library(beside(console_proxy::library_name).c_str());
    HRESULT hr = ready;
    const auto reference = SUCCEEDED(hr) ? read_file(exchanged(shared.file)) : std::string{};
    if (SUCCEEDED(hr) && reference.empty()) hr = CO_E_SERVER_EXEC_FAILURE;
    ComPtr<IStream> stream;
    if (SUCCEEDED(hr)) hr = CreateStreamOnHGlobal(nullptr, TRUE, &stream);
    if (SUCCEEDED(hr)) hr = stream->Write(reference.data(), static_cast<ULONG>(reference.size()), nullptr);
    if (SUCCEEDED(hr)) hr = stream->Seek({}, STREAM_SEEK_SET, nullptr);
    if (SUCCEEDED(hr)) hr = CoUnmarshalInterface(stream.Get(), IID_PPV_ARGS(out));
    log("the compositor's %ls -> 0x%08lx", shared.name, hr);
    return hr;
}
} // namespace

namespace {
// Some classes of the table exist in Windows, which refuses them to the registered copies. Windows looks for
// its own classes before those of a package, so the application's own request for them is answered here.
HRESULT WINAPI application_factory(HSTRING name, REFIID iid, void** out) {
    const wchar_t* requested = WindowsGetStringRawBuffer(name, nullptr);
    for (const auto& c : classes) if (c.name == requested && c.name.rfind(L"Windows.Xbox.", 0)) {
        auto* const factory = reinterpret_cast<IUnknown*>(make(c.name.c_str(), c.faces, &c)->faces.data());
        const HRESULT hr = factory->QueryInterface(iid, out);
        factory->Release();
        return hr;
    }
    return RoGetActivationFactory(name, iid, out);
}
void answer_system_classes() { // the code of an application is in the library named after its program and in its .NET runtime
    wchar_t path[MAX_PATH];
    const DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);
    if (n < 5 || n == MAX_PATH) return;
    wcscpy_s(path + n - 4, 5, L".dll");
    if (!GetModuleHandleW(path)) return;
    for (const wchar_t* name : {static_cast<const wchar_t*>(path), L"SharedLibrary.dll"}) {
        const HMODULE code = GetModuleHandleW(name);
        if (!code || !provider_state::redirect_imports(code, {{"RoGetActivationFactory", reinterpret_cast<void*>(application_factory)}})) log("the requests of %ls to Windows cannot be answered", name);
    }
}
} // namespace

extern "C" HRESULT WINAPI DllGetActivationFactory(HSTRING name, IActivationFactory** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!initialize()) return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    xaml_as_on_console();
    const wchar_t* requested = WindowsGetStringRawBuffer(name, nullptr);
    for (const auto& shared : console_proxy::shared) if (!wcscmp(requested, shared.name)) return compositor_class(shared, out);
    if (std::find(originals.begin(), originals.end(), requested) != originals.end()) {
        const HRESULT hr = provider_state::original_class(name, beside(L"xbox.shell.api.dll"), out);
        if (FAILED(hr)) log("the original %ls -> 0x%08lx", requested, hr);
        return hr;
    }
    for (const auto& c : classes) if (c.name == requested) {
        *out = reinterpret_cast<IActivationFactory*>(make(c.name.c_str(), c.faces, &c)->faces.data());
        return S_OK;
    }
    log("class not provided: %ls", requested);
    return CLASS_E_CLASSNOTAVAILABLE;
}
extern "C" HRESULT WINAPI DllCanUnloadNow() { return S_FALSE; }

// The compositor says whom its focus manager chose. The text lives as long as the process.
extern "C" void WINAPI SetFocusedApplication(const wchar_t* id) { focused_application = id; }

// Two console contracts that Windows lacks. The prepared copy of the compositor imports them from this module.
extern "C" HRESULT WINAPI GetNavigationWindowVisual(void*, void*) { return E_NOTIMPL; }
extern "C" HRESULT WINAPI OpenProcessTokenForQuery(void*, void*) { return E_NOTIMPL; }

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, void*) {
    if (reason == DLL_PROCESS_ATTACH) {
        self_module = instance;
        DisableThreadLibraryCalls(instance);
        fill(std::make_integer_sequence<int, max_methods>{});
    }
    return TRUE;
}
