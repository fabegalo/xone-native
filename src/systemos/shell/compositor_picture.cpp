// SPDX-License-Identifier: BSD-3-Clause
// The compositor's output and the live pictures of the original applications. The console's screen
// target becomes the host's window. The applications' own windows stay outside the visible screen,
// where they still draw and take input, and the Windows compositor shares their pictures as visuals.
#ifdef _M_X64
#include "compositor_internal.h"

#include <dcomp.h>
#include <dwmapi.h>
#include <propkey.h>
#include <propsys.h>
#include <shellapi.h>
#include <wrl/client.h>

#include <iterator>
#include <map>
#include <mutex>
#include <string>

namespace xboxone::shell::compositor {
namespace {
using Microsoft::WRL::ComPtr;
struct Picture {
    Application& of;
    std::atomic<HWND> frame{nullptr};       // the top-level window, made by Windows' application frame
    ComPtr<IDCompositionVisual2> container; // in the compositor's tree; its child is the current picture
    HTHUMBNAIL thumbnail = nullptr;
    HWND content = nullptr;                 // the window it was taken of
    std::atomic<HWND> released{nullptr};    // the application's own window, once it is out of the frame
};
Picture pictures[application_count] = {{applications[0]}, {applications[1]}, {applications[2]}};
std::mutex guard;                 // the members above except `frame`, and those below
std::map<HANDLE, Picture*> requested; // handles given for a window's picture
ComPtr<IDCompositionDesktopDevice> device;

Picture* framed(HWND window) {
    for (auto& picture : pictures) if (window == picture.frame) return &picture;
    wchar_t kind[64]{};
    GetClassNameW(window, kind, static_cast<int>(std::size(kind)));
    if (wcscmp(kind, L"ApplicationFrameWindow")) return nullptr;
    ComPtr<IPropertyStore> properties;
    PROPVARIANT value;
    PropVariantInit(&value);
    Picture* match = nullptr;
    if (SUCCEEDED(SHGetPropertyStoreForWindow(window, IID_PPV_ARGS(&properties))) && SUCCEEDED(properties->GetValue(PKEY_AppUserModel_ID, &value)) &&
        value.vt == VT_LPWSTR)
        for (auto& picture : pictures) if (!wcscmp(value.pwszVal, picture.of.id)) match = &picture;
    PropVariantClear(&value);
    return match;
}
HWND find_frame(const Picture& picture) {
    if (const HWND known = picture.frame; known && IsWindow(known)) return known;
    for (HWND window = nullptr; (window = FindWindowExW(nullptr, window, L"ApplicationFrameWindow", nullptr)) != nullptr;)
        if (IsWindowVisible(window) && framed(window) == &picture) return window;
    return nullptr;
}
HWND live(HWND window) { return window && IsWindow(window) ? window : nullptr; }
HWND content(HWND window) { return window ? FindWindowExW(window, nullptr, L"Windows.UI.Core.CoreWindow", nullptr) : nullptr; }
int outside() { return GetSystemMetrics(SM_XVIRTUALSCREEN) + GetSystemMetrics(SM_CXVIRTUALSCREEN) + 200; }

void CALLBACK on_window_event(HWINEVENTHOOK, DWORD, HWND window, LONG object, LONG child, DWORD, DWORD) {
    if (object != OBJID_WINDOW || child != CHILDID_SELF || !window) return;
    Picture* const picture = framed(window);
    if (!picture) return;
    if (picture->frame.exchange(window) != window) log("the window of %s is ready", picture->of.label);
    RECT place{}, inner{}, target{};
    if (IsIconic(window) || !GetWindowRect(window, &place)) return;
    int width = place.right - place.left, height = place.bottom - place.top;
    if (const HWND part = content(window); part && GetWindowRect(part, &inner) && GetClientRect(screen, &target)) { // the application itself gets the screen's size
        const int border = inner.left - place.left; // on three sides; the title is above
        width = target.right + 2 * border;
        height = target.bottom + border + inner.top - place.top;
    }
    if (place.left < outside() || width != place.right - place.left || height != place.bottom - place.top)
        SetWindowPos(window, nullptr, outside(), 0, width, height, // Windows would limit a window to a little more than its screen
                     SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOSENDCHANGING | SWP_ASYNCWINDOWPOS);
}
// Windows' frame fills what an application leaves transparent, and on a console the dashboard is seen there
// behind the Guide. So the Guide's own window leaves the frame, which stays only to tell the Guide whether it is visible.
// The frame takes it back whenever it is restored. True when the window left it now.
bool release_content(Picture& picture) {
    const HWND window = live(picture.frame), inside = content(window);
    HWND part = live(picture.released);
    if (!window || IsIconic(window)) return false;
    if (inside) {
        part = inside;
        if (!SetParent(part, nullptr)) return false;
        SetWindowLongPtrW(part, GWL_STYLE, (GetWindowLongPtrW(part, GWL_STYLE) & ~static_cast<LONG_PTR>(WS_CHILD)) | WS_POPUP);
        picture.released = part;
    }
    if (!part) return false;
    RECT place{}, target{};
    GetWindowRect(part, &place);
    GetClientRect(screen, &target);
    if (place.left < outside() || place.right - place.left != target.right || place.bottom - place.top != target.bottom)
        SetWindowPos(part, nullptr, outside(), 0, target.right, target.bottom, SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOSENDCHANGING | SWP_ASYNCWINDOWPOS);
    return inside != nullptr;
}
RECT content_place(HWND window) { // in the frame's picture; empty until the application has the screen's size
    RECT place{}, inner{}, target{};
    const HWND part = content(window);
    if (!part || IsIconic(window) || !GetWindowRect(window, &place) || !GetWindowRect(part, &inner) || !GetClientRect(screen, &target) ||
        inner.right - inner.left != target.right || inner.bottom - inner.top != target.bottom) return {};
    OffsetRect(&inner, -place.left, -place.top);
    return inner;
}

// Takes the picture again whenever its window's content was replaced. Needs `guard`.
void take_picture(Picture& picture) {
    using Share = HRESULT(WINAPI*)(HWND, HWND, DWORD, const DWM_THUMBNAIL_PROPERTIES*, void*, void**, HTHUMBNAIL*);
    static const HMODULE manager = LoadLibraryExW(L"dwmapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    static const auto share = reinterpret_cast<Share>(GetProcAddress(manager, MAKEINTRESOURCEA(147))); // DwmpCreateSharedThumbnailVisual
    auto& [of, frame, container, thumbnail, pictured, released] = picture;
    const HWND free = live(released), window = free ? free : live(frame);
    RECT target{};
    if (!container || !share || !window || !GetClientRect(screen, &target)) return;
    const RECT source = free ? target : content_place(window);
    if (IsRectEmpty(&source)) return;
    DWM_THUMBNAIL_PROPERTIES properties{};
    properties.dwFlags = DWM_TNP_RECTDESTINATION | DWM_TNP_RECTSOURCE | DWM_TNP_OPACITY | DWM_TNP_VISIBLE;
    properties.rcSource = source;
    properties.rcDestination = target;
    properties.opacity = 255;
    properties.fVisible = TRUE;
    ComPtr<IUnknown> shared;
    ComPtr<IDCompositionVisual> visual;
    HTHUMBNAIL created = nullptr;
    HRESULT hr = share(screen, window, 2, &properties, device.Get(), reinterpret_cast<void**>(shared.GetAddressOf()), &created);
    if (SUCCEEDED(hr)) hr = shared ? shared.As(&visual) : E_FAIL;
    if (SUCCEEDED(hr)) hr = container->RemoveAllVisuals();
    if (SUCCEEDED(hr)) hr = container->AddVisual(visual.Get(), FALSE, nullptr);
    if (SUCCEEDED(hr)) hr = device->Commit();
    if (FAILED(hr)) {
        if (created) DwmUnregisterThumbnail(created);
        log("no picture of %s: 0x%08lx", of.label, hr);
        return;
    }
    if (thumbnail) DwmUnregisterThumbnail(thumbnail);
    thumbnail = created;
    pictured = free ? free : content(window);
    log("picture of %s, %ldx%ld", of.label, target.right, target.bottom);
}

// Stand-in for the console's navigation service: the compositor asks for the picture of a window and
// opens the handle as a visual. The handle is a real one because the compositor closes it.
HRESULT WINAPI window_visual(HWND window, HANDLE* handle) {
    *handle = nullptr;
    Application* const owner = window_owner(window);
    if (!owner) return E_ACCESSDENIED;
    *handle = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    const std::lock_guard lock(guard);
    requested[*handle] = &pictures[owner - applications];
    return S_OK;
}
using OpenVisual = HRESULT(STDMETHODCALLTYPE*)(IUnknown*, HANDLE, Word, REFIID, void**);
OpenVisual open_original;
HRESULT STDMETHODCALLTYPE open_visual(IUnknown* self, HANDLE handle, Word options, REFIID iid, void** out) {
    std::unique_lock lock(guard);
    const auto found = requested.find(handle);
    if (found == requested.end()) { lock.unlock(); return open_original(self, handle, options, iid, out); }
    Picture& picture = *found->second;
    requested.erase(found);
    *out = nullptr;
    picture.container.Reset();
    HRESULT hr = self->QueryInterface(IID_PPV_ARGS(device.ReleaseAndGetAddressOf()));
    if (SUCCEEDED(hr)) hr = device->CreateVisual(&picture.container);
    if (FAILED(hr)) return hr;
    if (const HWND window = find_frame(picture)) picture.frame = window;
    take_picture(picture); // update() does it when the window is not ready yet
    return picture.container->QueryInterface(iid, out);
}
constexpr int open_visual_slot = 43, screen_target_slot = 44, set_root_slot = 3;
void* show_original;
std::atomic<IDCompositionVisual*> backdrop{nullptr}; // the compositor's black background, behind every application
Word on_show(Byte* compositor, Word a, Word b, Word c) { // the compositor shows an application's window
    backdrop = *reinterpret_cast<IDCompositionVisual**>(compositor + 0x2e0);
    void** slot = **reinterpret_cast<void****>(compositor + 0x1d8) + open_visual_slot;
    if (*slot != address(open_visual)) {
        open_original = reinterpret_cast<OpenVisual>(*slot);
        replace_slot(slot, address(open_visual));
    }
    return reinterpret_cast<decltype(&on_show)>(show_original)(compositor, a, b, c);
}

// The two places of the compositor's picture in the host's window: below its child windows, and above them.
ComPtr<IDCompositionTarget> below, above;
ComPtr<IDCompositionVisual> root; // the compositor's whole picture; one target shows it at a time
bool covering = false;
using SetRoot = HRESULT(STDMETHODCALLTYPE*)(IDCompositionTarget*, IDCompositionVisual*);
SetRoot set_original;
HRESULT STDMETHODCALLTYPE set_root(IDCompositionTarget* self, IDCompositionVisual* visual) {
    const std::lock_guard lock(guard);
    if (self != below.Get()) return set_original(self, visual);
    root = visual;
    return set_original(covering ? above.Get() : self, visual);
}

// The console composes on a display; here that target is the window. Titles are child windows and stay above it.
HRESULT STDMETHODCALLTYPE create_screen_target(IUnknown* self, LUID, IDCompositionTarget** target) {
    *target = nullptr;
    ComPtr<IDCompositionDesktopDevice> desktop;
    HRESULT hr = self->QueryInterface(IID_PPV_ARGS(&desktop));
    if (SUCCEEDED(hr)) hr = desktop->CreateTargetForHwnd(screen, FALSE, target);
    if (SUCCEEDED(hr)) {
        const std::lock_guard lock(guard);
        below = *target;
        if (const HRESULT second = desktop->CreateTargetForHwnd(screen, TRUE, above.ReleaseAndGetAddressOf()); FAILED(second))
            log("nothing can cover a title: 0x%08lx", second);
        void** const slot = *reinterpret_cast<void***>(*target) + set_root_slot;
        if (*slot != address(set_root)) {
            set_original = reinterpret_cast<SetRoot>(*slot);
            replace_slot(slot, address(set_root));
        }
    }
    log("the compositor's screen: 0x%08lx", hr);
    return hr;
}
HRESULT WINAPI create_device(IUnknown* rendering, REFIID iid, void** out) {
    const HRESULT hr = DCompositionCreateDevice3(rendering, iid, out);
    constexpr GUID console_device = {0x28d6ad3d, 0xee2a, 0x4bcd, {0x94, 0x19, 0x7d, 0x54, 0x80, 0x04, 0x35, 0xb1}};
    ComPtr<IUnknown> console;
    if (SUCCEEDED(hr) && SUCCEEDED(static_cast<IUnknown*>(*out)->QueryInterface(console_device, reinterpret_cast<void**>(console.GetAddressOf()))))
        replace_slot(*reinterpret_cast<void***>(console.Get()) + screen_target_slot, address(create_screen_target));
    return hr;
}
} // namespace

std::span<const Binding> picture_bindings() {
    static const Binding table[] = {{"GetNavigationWindowVisual", address(window_visual)}, {"DCompositionCreateDevice3", address(create_device)}};
    return table;
}
void adjust_picture(Library which, Byte* base) {
    if (which != Library::chrome) return;
    show_original = detour(base + 0x720f0, 14, address(on_show));
    // The names of the compositor's own pictures, in its writable copy in memory: img\ of the current folder.
    constexpr wchar_t system[] = L"c:\\windows\\system32\\", local[] = L"img\\";
    constexpr std::size_t length = std::size(system) - 1;
    auto* const first = reinterpret_cast<wchar_t*>(base + 0x11ee00);
    auto* const last = reinterpret_cast<wchar_t*>(base + 0x11f230);
    DWORD protection;
    VirtualProtect(first, 0x430, PAGE_READWRITE, &protection);
    for (auto* at = first; at < last; ++at) {
        if (wcsncmp(at, system, length)) continue;
        const std::wstring name = local + std::wstring(at + length);
        wmemcpy(at, name.c_str(), name.size() + 1);
    }
    VirtualProtect(first, 0x430, protection, &protection);
}
void watch_windows() {
    for (const DWORD event : {EVENT_OBJECT_LOCATIONCHANGE, EVENT_OBJECT_SHOW, EVENT_OBJECT_UNCLOAKED})
        SetWinEventHook(event, event, nullptr, on_window_event, 0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
}

HWND dashboard() { return live(pictures[dashboard_index].frame); }
HWND guide() { return live(pictures[guide_index].frame); }
HWND focused() {
    const Application* const chosen = focus;
    if (!chosen) return dashboard();
    const auto& picture = pictures[chosen - applications];
    const HWND own = live(picture.released), frame = live(picture.frame);
    return own ? own : frame ? frame : dashboard();
}
bool guide_open() { return focus == &applications[guide_index]; }
bool application_open() { const Application* const chosen = focus; return chosen > &applications[guide_index] && live(pictures[chosen - applications].frame); }
void cover_title(bool covered) {
    const std::lock_guard lock(guard);
    IDCompositionVisual* const hidden[] = {pictures[dashboard_index].container.Get(), backdrop};
    if (covered == covering || !above || !root || !hidden[0] || !hidden[1] || !device) return;
    const D2D_RECT_F nothing{};
    HRESULT hr = S_OK;
    for (auto* const visual : hidden) if (SUCCEEDED(hr)) hr = covered ? visual->SetClip(nothing) : visual->SetClip(nullptr);
    if (SUCCEEDED(hr)) hr = set_original(covered ? below.Get() : above.Get(), nullptr);
    if (SUCCEEDED(hr)) hr = set_original(covered ? above.Get() : below.Get(), root.Get());
    if (SUCCEEDED(hr)) hr = device->Commit();
    covering = covered;
    log("the picture is %s the title: 0x%08lx", covered ? "above" : "below", hr);
}
bool owns(HWND window) {
    for (const auto& picture : pictures) if (window && (window == picture.frame || window == picture.released)) return true;
    return false;
}
bool dashboard_shown() { const std::lock_guard lock(guard); return pictures[dashboard_index].thumbnail != nullptr; }
// The session has one entry in Alt+Tab and on the taskbar: the dashboard's. Explorer decides that for applications
// like these, only its own unpublished interfaces ask it, and it lists the others again whenever they open.
void keep_unlisted(HWND window) {
    struct Entry { ComPtr<IUnknown> view; ULONGLONG next = 0; };
    static std::map<HWND, Entry> known;
    if (!window) return;
    auto& [view, next] = known[window];
    if (GetTickCount64() < next) return;
    next = GetTickCount64() + 250;
    constexpr int view_for_window = 6, get_listed = 27, set_listed = 28;
    if (!view) {
        constexpr CLSID explorer = {0xc2f03a33, 0x21f5, 0x47fa, {0xb4, 0xbb, 0x15, 0x63, 0x62, 0xa2, 0xf2, 0x39}};
        constexpr GUID collection = {0x1841c6d7, 0x4f9d, 0x42c0, {0xaf, 0x41, 0x87, 0x47, 0x53, 0x8f, 0x10, 0xe5}};
        constexpr GUID application_view = {0x372e1d3b, 0x38d3, 0x42e4, {0xa1, 0x5b, 0x8a, 0xb2, 0xb1, 0x78, 0xf5, 0x13}};
        ComPtr<IServiceProvider> services;
        ComPtr<IUnknown> views, found;
        if (FAILED(CoCreateInstance(explorer, nullptr, CLSCTX_LOCAL_SERVER, IID_PPV_ARGS(&services))) ||
            FAILED(services->QueryService(collection, collection, reinterpret_cast<void**>(views.GetAddressOf()))) ||
            FAILED(invoke(views.Get(), view_for_window, window, found.GetAddressOf())) || !found ||
            FAILED(found->QueryInterface(application_view, reinterpret_cast<void**>(view.GetAddressOf())))) return; // not there yet
    }
    int listed = 0;
    if (view && SUCCEEDED(invoke(view.Get(), get_listed, &listed)) && listed == 1) invoke(view.Get(), set_listed, 0);
}
// A console shows the Guide's window only while the Guide is open, and becoming visible is what makes it slide in.
// Its frame serves until the first opening: minimized again later, it would drop what the Guide has drawn.
void show_guide(bool open) {
    const HWND frame = guide(), own = live(pictures[guide_index].released);
    if (own) {
        if ((IsWindowVisible(own) != FALSE) != open) ShowWindow(own, open ? SW_SHOW : SW_HIDE);
    } else if (frame && open && IsIconic(frame)) ShowWindow(frame, SW_RESTORE);
    else if (frame && !open && !IsIconic(frame) && dashboard_shown()) ShowWindowAsync(frame, SW_SHOWMINNOACTIVE);
}
void update() {
    show_guide(guide_open());
    for (auto& picture : pictures) if (&picture != &pictures[dashboard_index]) keep_unlisted(live(picture.frame));
    for (auto& picture : pictures) {
        const HWND window = live(picture.frame);
        if (!window) continue;
        on_window_event(nullptr, 0, window, OBJID_WINDOW, CHILDID_SELF, 0, 0);
        const bool left_now = &picture == &pictures[guide_index] && guide_open() && release_content(picture);
        const HWND own = live(picture.released), inner = own ? own : content(window);
        const std::lock_guard lock(guard);
        if (inner && (inner != picture.content || left_now)) take_picture(picture);
    }
}
} // namespace xboxone::shell::compositor
#endif
