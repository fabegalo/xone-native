// SPDX-License-Identifier: BSD-3-Clause
#pragma once
// The console's own system compositor (XboxUIChrome, XboxUI.Chrome.dll 22000) running inside this
// process and drawing into one window. The files come from <console root>/systemos/compositor.
#include <windows.h>

#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace xboxone::shell::compositor {
// Gives this process a message registrar of its own, so that the console's servers cannot reach, or
// be reached by, those of the user's Windows. Call it before anything else uses window messaging.
bool isolate(std::string& error);
// The only application containers that may call this process are those of the console applications, which
// use the classes the compositor owns. Call it once COM is initialized and before anything else uses it.
bool admit_applications(std::string& error);
// What the launch server needs from the host. The functions are called on other threads.
struct Titles {
    std::vector<std::filesystem::path> exchanges; // folders the applications read: the references of the compositor's classes go there
    std::function<bool(const wchar_t* aumid)> known;
    std::function<HRESULT(const wchar_t* aumid)> launch; // returns once the title runs or fails
};
// Loads the console modules and starts the compositor on its own threads. They never end: close the
// session with TerminateProcess.
bool start(const std::filesystem::path& folder, const std::filesystem::path& log_file, HWND window, const Titles&, std::string& error);
// False once the compositor has failed for good.
bool running(std::string& error);
// The session is ending: the compositor opens nothing any more.
void close();

// The Xbox button of a controller went down or up. The console's own handler decides what that means.
void xbox_button(bool down, DWORD controller);

// The dashboard's own window, kept outside the visible screen; null until Windows creates it.
HWND dashboard();
DWORD dashboard_process();
bool dashboard_shown(); // the compositor shows its live picture
// The Guide's window and process, in the same way.
HWND guide();
DWORD guide_process();
// The window of the one that the console's focus manager gives keyboard and controller.
HWND focused();
bool guide_open(); // the focus manager gave them to the Guide
void hide_guide(); // as the console does once a title it opened runs
bool take_home(); // true once after the compositor brought the dashboard up, as "Home" in the Guide asks
// A title is a window above the compositor's picture. While covered, that picture is above the title instead,
// without the dashboard or its black background, so that the Guide opens over the title as on a console.
void cover_title(bool covered);
bool owns(HWND window); // it belongs to one of the two
// Keeps those windows outside the screen and their pictures current. Call it often from the window's thread.
void update();
} // namespace xboxone::shell::compositor
