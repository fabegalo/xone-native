// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <windows.h>
#include <activation.h>

#include <string>

void log(const char* format, ...); // provider.log

namespace provider_state {
struct Redirect { const char* name; void* function; }; // an imported function of the library and its replacement
constexpr int registry_call_count = 7;
extern const Redirect registry_calls[registry_call_count]; // provider_settings.cpp
void open_registry(const std::wstring& file);

// A class of the original `library`. `exchange` is the application's temporary folder, where the
// compositor writes console states.
HRESULT original_class(HSTRING name, const std::wstring& library, const std::wstring& exchange, IActivationFactory** out);
} // namespace provider_state
