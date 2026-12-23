// SPDX-License-Identifier: BSD-3-Clause
// The title's own graphics driver. A console title brings d3d11_x.dll and umd.dll in its package; they are plain
// x64 code that turns Direct3D calls into commands for the console's GPU. Here they run unchanged: this file
// answers what they ask of the console's kernel, and command_processor.h carries out the commands on Direct3D 12.
#pragma once
#include "xboxone_native/era_loader.h"

#include <cstdint>

namespace xboxone::era::graphics::original {
bool enabled(); // XONE_ERA_ORIGINAL_DRIVER=1; the runtime's own Direct3D binding serves the title otherwise
void enable();  // tests
bool driver_library(std::string_view library); // one of the driver's own files
// Imports of the driver's files that the console's kernel answers; nullptr leaves them to the title's kernelx.dll.
void* resolve_driver_import(const ImportRequest& request);
// Raw kernel calls in the mapped file are replaced with this runtime's answers. False for a driver revision whose
// kernel contract has not been verified.
bool bind_driver_image(std::string_view library, std::string_view sha256, std::uint8_t* base, std::size_t size);
} // namespace xboxone::era::graphics::original
