// SPDX-License-Identifier: BSD-3-Clause
// Windows.Xbox.Multiplayer.Party statics, offline. Approved 2026-11-17: the session
// is never in a party, so party events can be subscribed and never fire; no party,
// session or online state is fabricated. Statics IIDs and slots were observed in
// FH2 callers (1417CD1A0 add 18, 1417CEAA0 remove 25, 1417A67A0, 1409EBA80,
// 1417A3470); every slot other than the event pairs traps with class/IID/slot.
// The reference classifies Windows.Xbox.Multiplayer.* as service state (14071f058).
#include "era_winrt_classes.h"
#include "era_winrt_object.h"

#include <activation.h>
#include <eventtoken.h>
#include <atomic>

namespace xboxone::era {
namespace {

constexpr wchar_t party_class[] = L"Windows.Xbox.Multiplayer.Party";
constexpr GUID iid_party_statics{0xe6110c4c,0x3660,0x4230,{0x98,0x80,0x20,0x8b,0x14,0x9a,0x3c,0xa4}};
constexpr GUID iid_party_statics_b{0x87521843,0x2298,0x43c4,{0x81,0xf1,0xc7,0xc5,0x0a,0xb7,0x94,0xe1}};
constexpr GUID iid_party_statics_c{0x4b907f32,0x9165,0x4193,{0x9c,0xce,0x1d,0x5c,0xcd,0xdd,0x06,0xe0}};
constexpr GUID iid_party_statics_d{0x15946429,0x17a1,0x4fdf,{0x9d,0x67,0x76,0x6e,0xd0,0xf4,0xb8,0x68}};

std::atomic<INT64> next_token{0};

// Offline: no party exists, so a handler is never invoked and need not be retained.
HRESULT STDMETHODCALLTYPE add_party_event(WinrtObject*,IUnknown* handler,EventRegistrationToken* token) {
    if(!handler || !token) return E_POINTER;
    token->value=++next_token;
    return S_OK;
}
HRESULT STDMETHODCALLTYPE remove_party_event(WinrtObject*,EventRegistrationToken token) {
    return token.value>0 && token.value<=next_token.load() ? S_OK : E_INVALIDARG;
}

// FH2 1417A67A0 passes 0 and wraps the result in a task: the party service is unreachable offline.
HRESULT STDMETHODCALLTYPE party_service_request(WinrtObject*,INT32,void** out) {
    if(!out) return E_POINTER;
    return offline_service_operation(party_class,out);
}

struct PartyFactory { WinrtObject activation, statics, b, c, d; };
PartyFactory& party();
HRESULT party_query(WinrtObject*,REFIID iid,void** out) {
    if(!out) return E_POINTER;
    auto& p=party();
    if(iid==__uuidof(IUnknown) || iid==__uuidof(IInspectable) || iid==__uuidof(IActivationFactory) || iid==__uuidof(IAgileObject))
        *out=&p.activation;
    else if(iid==iid_party_statics) *out=&p.statics;
    else if(iid==iid_party_statics_b) *out=&p.b;
    else if(iid==iid_party_statics_c) *out=&p.c;
    else if(iid==iid_party_statics_d) *out=&p.d;
    else { *out=nullptr; return E_NOINTERFACE; }
    return S_OK;
}
PartyFactory& party() {
    static const auto plain=winrt_vtable(); // Activation slot 6 and unobserved methods trap.
    static const auto statics_vt=[] { auto t=winrt_vtable();
        for(unsigned slot=16;slot<=24;slot+=2) {
            t[slot]=reinterpret_cast<const void*>(&add_party_event);
            t[slot+1]=reinterpret_cast<const void*>(&remove_party_event);
        }
        return t; }();
    static const auto b_vt=[] { auto t=winrt_vtable(); t[6]=reinterpret_cast<const void*>(&party_service_request); return t; }();
    static PartyFactory instance{
        {plain.data(),party_class,__uuidof(IActivationFactory),&party_query},
        {statics_vt.data(),party_class,iid_party_statics,&party_query},
        {b_vt.data(),party_class,iid_party_statics_b,&party_query},
        {plain.data(),party_class,iid_party_statics_c,&party_query},
        {plain.data(),party_class,iid_party_statics_d,&party_query}};
    return instance;
}

} // namespace

HRESULT xbox_party_factory(REFIID iid,void** out) {
    if(!out) return E_POINTER;
    *out=nullptr;
    return party_query(nullptr,iid,out);
}

} // namespace xboxone::era
