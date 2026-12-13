// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <Windows.h>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>
namespace xboxone::era {
// Locate a complete frame boundary in one 2-KiB XMA packet; output is unchanged on failure.
HRESULT xma_seek_frames(std::span<const BYTE> packet,UINT bit_offset,UINT& frames);
// Reference 1404937e0/1404935f0: optional, hash-bound FFmpeg 62/60 DLLs beside the runtime.
// FFmpeg is separately licensed under LGPL-2.1-or-later; no decoder code is incorporated here.
class XmaDecoder {
    struct State;
    std::unique_ptr<State> state;
public:
    XmaDecoder();
    ~XmaDecoder();
    HRESULT initialize(UINT channels,UINT rate);
    HRESULT decode(std::span<const BYTE> packet,std::vector<std::int16_t>& pcm);
};
}
