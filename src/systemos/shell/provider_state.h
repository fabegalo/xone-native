// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <windows.h>
#include <activation.h>

#include <cstddef>
#include <string>
#include <vector>

void log(const char* format, ...); // provider.log
void load_resource_indexes(const std::wstring& folder); // provider_resources.cpp; `folder` ends with a separator
void xaml_as_on_console(); // provider_xaml.cpp; until XAML has started it does nothing

namespace provider_state {
struct Redirect { const char* name; void* function; }; // an imported function of the library and its replacement
std::size_t redirect_imports(HMODULE module, const std::vector<Redirect>& functions); // how many of its imports now lead to them
constexpr int registry_call_count = 7;
extern const Redirect registry_calls[registry_call_count]; // provider_settings.cpp
void open_registry(const std::wstring& file);

// A class of the original `library`, which stands in the package folder.
HRESULT original_class(HSTRING name, const std::wstring& library, IActivationFactory** out);
} // namespace provider_state
