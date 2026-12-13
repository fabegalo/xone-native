// SPDX-License-Identifier: BSD-3-Clause
// GameTransportControls: independently implemented from the observed WinRT ABI.
#include "../services/era_winrt_classes.h"
#include "../services/era_winrt_object.h"
#include <activation.h>
#include <eventtoken.h>
#include <winstring.h>
#include <wrl.h>
#include <array>
#include <mutex>

namespace xboxone::era {
namespace {
constexpr wchar_t transport_class[]=L"Windows.Xbox.Media.GameTransportControls";
// Reference 14054ce90 / original FH2 14222a988.
MIDL_INTERFACE("F5BA60D7-9303-44CD-AC0C-4E532702CD00") ITransportControls : IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_Title(HSTRING*)=0;
    virtual HRESULT STDMETHODCALLTYPE put_Title(HSTRING)=0;
    virtual HRESULT STDMETHODCALLTYPE get_Subtitle(HSTRING*)=0;
    virtual HRESULT STDMETHODCALLTYPE put_Subtitle(HSTRING)=0;
    virtual HRESULT STDMETHODCALLTYPE get_PlaybackStatus(UINT32*)=0;
    virtual HRESULT STDMETHODCALLTYPE put_PlaybackStatus(UINT32)=0;
    virtual HRESULT STDMETHODCALLTYPE get_SoundLevel(UINT32*)=0;
    virtual HRESULT STDMETHODCALLTYPE get_IsEnabled(boolean*)=0;
    virtual HRESULT STDMETHODCALLTYPE put_IsEnabled(boolean)=0;
#define TRANSPORT_FLAG_DECL(N) \
    virtual HRESULT STDMETHODCALLTYPE get_Control##N(boolean*)=0; \
    virtual HRESULT STDMETHODCALLTYPE put_Control##N(boolean)=0;
    TRANSPORT_FLAG_DECL(0) TRANSPORT_FLAG_DECL(1) TRANSPORT_FLAG_DECL(2) TRANSPORT_FLAG_DECL(3) TRANSPORT_FLAG_DECL(4)
#undef TRANSPORT_FLAG_DECL
    virtual HRESULT STDMETHODCALLTYPE add_ButtonPressed(IUnknown*,EventRegistrationToken*)=0;
    virtual HRESULT STDMETHODCALLTYPE remove_ButtonPressed(EventRegistrationToken)=0;
    virtual HRESULT STDMETHODCALLTYPE add_PropertyChanged(IUnknown*,EventRegistrationToken*)=0;
    virtual HRESULT STDMETHODCALLTYPE remove_PropertyChanged(EventRegistrationToken)=0;
};

class TransportControls final : public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::WinRt>,
                                                                 ITransportControls,Microsoft::WRL::FtmBase> {
    InspectableClass(L"Windows.Xbox.Media.GameTransportControls",BaseTrust);
    std::mutex mutex_;
    UINT32 playback_=0;
    std::array<boolean,6> flags_{};
    WinrtEvent buttons_,properties_;
    template<UINT Index> HRESULT get_flag(boolean* value) {
        if(!value)return E_POINTER;std::lock_guard lock(mutex_);*value=flags_[Index];return S_OK;
    }
    template<UINT Index> HRESULT put_flag(boolean value) {
        std::lock_guard lock(mutex_);flags_[Index]=value!=0;return S_OK;
    }
public:
    ~TransportControls() {buttons_.clear();properties_.clear();}
    // Reference 14054be10..14054bed0 has no Title/Subtitle implementation.
    HRESULT STDMETHODCALLTYPE get_Title(HSTRING* value) override {if(!value)return E_POINTER;*value=nullptr;return E_NOTIMPL;}
    HRESULT STDMETHODCALLTYPE put_Title(HSTRING) override {return E_NOTIMPL;}
    HRESULT STDMETHODCALLTYPE get_Subtitle(HSTRING* value) override {return get_Title(value);}
    HRESULT STDMETHODCALLTYPE put_Subtitle(HSTRING) override {return E_NOTIMPL;}
    HRESULT STDMETHODCALLTYPE get_PlaybackStatus(UINT32* value) override {
        if(!value)return E_POINTER;std::lock_guard lock(mutex_);*value=playback_;return S_OK;
    }
    HRESULT STDMETHODCALLTYPE put_PlaybackStatus(UINT32 value) override {
        if(value>4)return E_INVALIDARG;std::lock_guard lock(mutex_);playback_=value;return S_OK;
    }
    // Reference 14054c020: the local foreground transport has full sound level.
    HRESULT STDMETHODCALLTYPE get_SoundLevel(UINT32* value) override {if(!value)return E_POINTER;*value=2;return S_OK;}
    HRESULT STDMETHODCALLTYPE get_IsEnabled(boolean* value) override {return get_flag<0>(value);}
    HRESULT STDMETHODCALLTYPE put_IsEnabled(boolean value) override {return put_flag<0>(value);}
    // Slots 15..24 follow 14054c130..14054c570. Keep raw control indices until
    // their host input/event mapping is demonstrated; property writes raise no synthetic event.
#define TRANSPORT_FLAG_IMPL(N) \
    HRESULT STDMETHODCALLTYPE get_Control##N(boolean* value) override {return get_flag<N+1>(value);} \
    HRESULT STDMETHODCALLTYPE put_Control##N(boolean value) override {return put_flag<N+1>(value);}
    TRANSPORT_FLAG_IMPL(0) TRANSPORT_FLAG_IMPL(1) TRANSPORT_FLAG_IMPL(2) TRANSPORT_FLAG_IMPL(3) TRANSPORT_FLAG_IMPL(4)
#undef TRANSPORT_FLAG_IMPL
    HRESULT STDMETHODCALLTYPE add_ButtonPressed(IUnknown* handler,EventRegistrationToken* token) override {
        if(!handler || !token)return E_POINTER;return buttons_.add(handler,&token->value);
    }
    HRESULT STDMETHODCALLTYPE remove_ButtonPressed(EventRegistrationToken token) override {return buttons_.remove(token.value);}
    HRESULT STDMETHODCALLTYPE add_PropertyChanged(IUnknown* handler,EventRegistrationToken* token) override {
        if(!handler || !token)return E_POINTER;return properties_.add(handler,&token->value);
    }
    HRESULT STDMETHODCALLTYPE remove_PropertyChanged(EventRegistrationToken token) override {return properties_.remove(token.value);}
};
HRESULT STDMETHODCALLTYPE activate_transport(WinrtObject*,void** out) {
    if(!out)return E_POINTER;*out=nullptr;
    const auto transport=Microsoft::WRL::Make<TransportControls>();
    return transport ? transport.CopyTo(__uuidof(IInspectable),out):E_OUTOFMEMORY;
}
HRESULT factory_query(WinrtObject* self,REFIID iid,void** out) {
    if(!out)return E_POINTER;*out=nullptr;
    if(iid!=__uuidof(IUnknown) && iid!=__uuidof(IInspectable) && iid!=__uuidof(IActivationFactory) && iid!=__uuidof(IAgileObject))return E_NOINTERFACE;
    *out=self;return S_OK;
}
}
HRESULT game_transport_factory(REFIID iid,void** out) {
    static const auto table=[] {auto t=winrt_vtable();t[6]=reinterpret_cast<const void*>(&activate_transport);return t;}();
    static WinrtObject factory{table.data(),transport_class,__uuidof(IActivationFactory),&factory_query};
    return factory_query(&factory,iid,out);
}
}
