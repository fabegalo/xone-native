// SPDX-License-Identifier: BSD-3-Clause
#pragma once
// Management of profiles and titles, shared by the command line and the launcher window.
#include "xboxone_native/console_state.h"

#include <filesystem>
#include <string>
#include <vector>

namespace xboxone::library {

std::string utf8(const std::filesystem::path& path);
std::filesystem::path to_path(const std::string& utf8);
std::filesystem::path program_folder(); // where the project's executables are

// Selects the profile with this name, creating it when new.
bool select_profile(const std::filesystem::path& root, std::string name, bool& created, std::string& error);

struct Import {
    std::size_t added = 0;
    std::vector<std::string> names, details; // one of each per title found, with the runtime's check of it
    std::vector<std::string> errors;         // packages left out
};
// Adds the packages under `folder`, kept in place, and checks each one with the runtime. False when nothing was
// added or saved; `error` then says why.
bool import_titles(const std::filesystem::path& root, const std::filesystem::path& folder, Import& result, std::string& error);

// Checks again the titles whose last check failed: a newer runtime may have what they lacked.
bool check_blocked(const std::filesystem::path& root, std::string& error);

} // namespace xboxone::library
