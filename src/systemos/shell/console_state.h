// SPDX-License-Identifier: BSD-3-Clause
#pragma once
// The console's own state notices, such as "open the Guide at this page". A console keeps them in its
// kernel and Windows has none of them, so the compositor writes each one to a file of the packages'
// temporary folders, where the applications' console libraries read it. Nothing is published to the
// user's Windows. A file holds the number of the change and then the data.
#include <cstdint>
#include <cstdio>
#include <string>

namespace console_state {
inline constexpr wchar_t extension[] = L".state";
inline constexpr unsigned long largest = 4096; // the kernel's own limit
// The high half of a state's plain name says who owns it; those of "XBOX" and "XBSY" exist on consoles only.
constexpr bool console_only(std::uint64_t name) {
    const auto owner = (name ^ 0x41C64E6DA3BC0074) >> 32;
    return owner == 0x584F4258 || owner == 0x59534258;
}
inline std::wstring file(std::uint64_t name) {
    wchar_t text[24];
    swprintf_s(text, L"%016llx%ls", static_cast<unsigned long long>(name), extension);
    return text;
}
} // namespace console_state
