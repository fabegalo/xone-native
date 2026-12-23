// SPDX-License-Identifier: BSD-3-Clause
// Two things Windows' XAML does by itself on a console only. It answers on the thread of the application's window.
#include "provider_state.h"

#include <windows.h>
#undef GetCurrentTime // XAML has a member with this name
#include <roapi.h>
#include <windows.ui.core.h>
#include <windows.ui.xaml.controls.h>
#include <windows.ui.xaml.controls.primitives.h>
#include <windows.ui.xaml.h>
#include <windows.ui.xaml.input.h>
#include <windows.ui.xaml.media.h>
#include <wrl/client.h>
#include <wrl/event.h>
#include <wrl/wrappers/corewrappers.h>

#include <atomic>

namespace {
using Microsoft::WRL::ComPtr;
namespace ui = ABI::Windows::UI;
namespace xaml = ABI::Windows::UI::Xaml;

template <class T> HRESULT statics(const wchar_t* name, ComPtr<T>& out) {
    return RoGetActivationFactory(Microsoft::WRL::Wrappers::HStringReference(name, static_cast<unsigned>(wcslen(name))).Get(), IID_PPV_ARGS(&out));
}

// It plays the navigation sounds ("Auto" means silent on a PC). An application that has not chosen gets them.
void play_sounds(xaml::IElementSoundPlayerStatics* player, xaml::ElementSoundPlayerState state) {
    const HRESULT hr = state == xaml::ElementSoundPlayerState_Auto ? player->put_State(xaml::ElementSoundPlayerState_On) : S_FALSE;
    log("navigation sounds: state %d -> 0x%08lx", state, hr);
}

// It draws the list of a combo box inside the application's picture. Windows gives the list a window of its own,
// which no picture here shows. The list is told before it can open: when the box gets the focus.
void keep_inside(xaml::Media::IVisualTreeHelperStatics* tree, xaml::IDependencyObject* parent, int depth) {
    INT32 count = 0;
    if (depth > 8 || FAILED(tree->GetChildrenCount(parent, &count))) return;
    for (INT32 i = 0; i < count; ++i) {
        ComPtr<xaml::IDependencyObject> child;
        ComPtr<xaml::Controls::Primitives::IPopup3> list;
        if (FAILED(tree->GetChild(parent, i, &child)) || !child) continue;
        if (FAILED(child.As(&list))) keep_inside(tree, child.Get(), depth + 1);
        else if (const HRESULT hr = list->put_ShouldConstrainToRootBounds(true); FAILED(hr)) log("a list stays in its own window: 0x%08lx", hr);
    }
}
HRESULT getting_focus(IInspectable*, xaml::Input::IGettingFocusEventArgs* event) {
    ComPtr<xaml::IDependencyObject> next;
    ComPtr<xaml::Controls::IComboBox> box;
    ComPtr<xaml::Media::IVisualTreeHelperStatics> tree;
    if (event && SUCCEEDED(event->get_NewFocusedElement(&next)) && next && SUCCEEDED(next.As(&box)) &&
        SUCCEEDED(statics(RuntimeClass_Windows_UI_Xaml_Media_VisualTreeHelper, tree))) keep_inside(tree.Get(), next.Get(), 0);
    return S_OK;
}
} // namespace

void xaml_as_on_console() {
    static std::atomic<bool> done = false;
    if (done) return;
    ComPtr<ui::Core::ICoreWindowStatic> windows;
    ComPtr<ui::Core::ICoreWindow> window;
    ComPtr<xaml::IElementSoundPlayerStatics> player;
    auto state = xaml::ElementSoundPlayerState_Auto;
    if (FAILED(statics(RuntimeClass_Windows_UI_Core_CoreWindow, windows)) || FAILED(windows->GetForCurrentThread(&window)) || !window ||
        FAILED(statics(RuntimeClass_Windows_UI_Xaml_ElementSoundPlayer, player)) || FAILED(player->get_State(&state))) return; // XAML has not started yet: the next class asked for tries again
    done = true;
    play_sounds(player.Get(), state);
    ComPtr<xaml::Input::IFocusManagerStatics6> focus;
    EventRegistrationToken token{};
    using Handler = ABI::Windows::Foundation::IEventHandler<xaml::Input::GettingFocusEventArgs*>;
    HRESULT hr = statics(RuntimeClass_Windows_UI_Xaml_Input_FocusManager, focus);
    if (SUCCEEDED(hr)) hr = focus->add_GettingFocus(Microsoft::WRL::Callback<Handler>(getting_focus).Get(), &token); // for the life of the process
    if (FAILED(hr)) log("lists stay in their own windows: 0x%08lx", hr);
}
