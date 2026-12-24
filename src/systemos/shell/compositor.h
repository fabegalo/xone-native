// SPDX-License-Identifier: BSD-3-Clause
#pragma once
// The console's own system compositor (XboxUIChrome, XboxUI.Chrome.dll 22000) running inside this
// process and drawing into one window. The files come from <console root>/systemos/compositor.
#include <windows.h>

#include <filesystem>
#include <functional>
#include <iterator>
#include <string>
#include <vector>

namespace xboxone::shell::compositor {
// The original console applications of a session. tools/systemos_shell.py prepares the same ones.
struct ConsoleApplication {
    const wchar_t *folder, *package, *family, *id; // `package` names the only version the block maps accept
    const char* label;
};
constexpr ConsoleApplication console_applications[] = { // the dashboard first, then the Guide
    {L"dashboard", L"Xbox.Dashboard_2111.0.2109.24002_x64__8wekyb3d8bbwe", L"Xbox.Dashboard_8wekyb3d8bbwe",
     L"Xbox.Dashboard_8wekyb3d8bbwe!Xbox.Dashboard.Application", "the dashboard"},
    {L"guide", L"Xbox.Guide_2111.0.2109.24002_x64__8wekyb3d8bbwe", L"Xbox.Guide_8wekyb3d8bbwe",
     L"Xbox.Guide_8wekyb3d8bbwe!Xbox.Guide.Application", "the Guide"},
    {L"settings", L"Microsoft.Xbox.Settings_2111.0.2109.24002_x64__8wekyb3d8bbwe", L"Microsoft.Xbox.Settings_8wekyb3d8bbwe",
     L"Microsoft.Xbox.Settings_8wekyb3d8bbwe!Xbox.Settings.Application", "Settings"}};
constexpr std::size_t application_count = std::size(console_applications), dashboard_index = 0, guide_index = 1;
// Gives this process a message registrar of its own, so that the console's servers cannot reach, or
// be reached by, those of the user's Windows. Call it before anything else uses window messaging.
bool isolate(std::string& error);
// The only application containers that may call this process are those of the console applications, which
// use the classes the compositor owns. Call it once COM is initialized and before anything else uses it.
bool admit_applications(std::string& error);
// Makes `folder` the place of the console's shared settings and state notices (console_state.h): this user and
// the containers of the console applications may use it, no other one. The notices of an earlier session go.
bool share_console(const std::filesystem::path& folder, std::string& error);
// What the launch server needs from the host. The functions are called on other threads.
struct Titles {
    std::vector<std::filesystem::path> exchanges; // folders the applications read: the references of the compositor's classes go there
    std::filesystem::path console; // the settings and state notices all of them share, see share_console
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
DWORD process(std::size_t application); // zero until Windows starts it
bool dashboard_shown(); // the compositor shows its live picture
HWND guide(); // the Guide's window, in the same way
// The window of the one that the console's focus manager gives keyboard and controller.
HWND focused();
bool guide_open(); // the focus manager gave them to the Guide
bool application_open(); // or to an application that takes the dashboard's place, such as Settings
bool take_opened(); // true once after such an application was opened, also when it was there already
void hide_guide(); // as the console does once a title it opened runs
void open_title(std::wstring aumid); // asks the console's launch server, as the dashboard does; it answers on a thread of its own
void leave(std::size_t application); // its process has ended: opens the dashboard if it had the focus
bool take_home(); // true once after the compositor brought the dashboard up, as "Home" in the Guide asks
// A title is a window above the compositor's picture. While covered, that picture is above the title instead,
// without the dashboard or its black background, so that the Guide opens over the title as on a console.
void cover_title(bool covered);
bool owns(HWND window); // it belongs to one of the applications
// Keeps those windows outside the screen and their pictures current. Call it often from the window's thread.
void update();
} // namespace xboxone::shell::compositor
