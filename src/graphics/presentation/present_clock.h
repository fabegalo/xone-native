// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <windows.h>
#include <wrl/wrappers/corewrappers.h>

namespace xboxone::era::graphics {
// Each swap chain advances its own fractional 60 Hz clock under its presentation lock.
class PresentClock {
    LONGLONG frequency=0, tick=0;
    UINT fraction=0;
    Microsoft::WRL::Wrappers::FileHandle timer;
public:
    HRESULT pace(UINT interval);
};
}
