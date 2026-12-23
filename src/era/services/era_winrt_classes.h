// SPDX-License-Identifier: BSD-3-Clause
// Title-layer WinRT class factories served by the activation boundary.
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>
#include <array>

struct GameInputGamepadState;
struct GameInputRumbleParams;
struct _XINPUT_GAMEPAD;

namespace xboxone::appmodel { struct Manifest; }
namespace xboxone::era {

// Windows.Xbox.Services.XboxLiveConfiguration (static class).
HRESULT xbox_live_configuration_factory(REFIID iid, void** factory);
// EntryPoint of the package manifest's first Application element.
HRESULT title_entry_point(std::wstring& entry_point);
HRESULT title_chunk_installed(std::uint32_t chunk, bool& installed);
HRESULT title_installed_chunks(std::vector<std::uint32_t>& chunks);
HRESULT title_package_metadata(appmodel::Manifest& manifest, std::wstring& root, std::string& revision);
std::wstring title_package_root();
std::wstring title_executable_path(); // empty before the package is set
HRESULT package_factory(REFIID iid, void** factory);
// HWND behind a CoreWindow handed to the title, or null if `window` is not ours.
HWND core_window_hwnd(const void* window);
HWND title_window(); // the title's one window, from any thread; null before it exists
// Windows.Xbox.System.User (statics; observed slots only).
HRESULT xbox_user_factory(REFIID iid, void** factory);
std::wstring title_storage_root();
void reset_title_users();
HRESULT title_local_user_identity(GUID* identity, std::uint32_t* local_id);
HRESULT title_local_user(void** user); // Retained snapshot of the selected session profile.
// Windows.Xbox.UI.SystemUI (statics; observed slots only).
HRESULT xbox_system_ui_factory(REFIID iid, void** factory);
// Windows.Xbox.Multiplayer.Party (offline statics: events only; other slots trap).
HRESULT xbox_party_factory(REFIID iid, void** factory);
// Async operation already completed with HRESULT_FROM_WIN32(ERROR_NETWORK_UNREACHABLE) (offline service).
HRESULT offline_service_operation(const wchar_t* runtime_class, void** operation);
HRESULT connected_storage_factory(REFIID iid, void** factory);
// Host lifecycle: start before title initialization, flush accepted snapshots,
// then close/join before changing profiles or unmapping the title image.
HRESULT begin_connected_storage(bool enabled);
HRESULT flush_connected_storage();
HRESULT close_connected_storage();
bool title_writable_path(const std::wstring& path);
HRESULT xbox_controller_factory(REFIID iid, void** factory);
HRESULT xbox_gamepad_factory(REFIID iid, void** factory);
HRESULT translate_host_gamepad(const GameInputGamepadState& input,_XINPUT_GAMEPAD& output);
HRESULT prepare_host_rumble(UINT motors,const std::array<float,4>& levels,GameInputRumbleParams& output,UINT& unavailable);
HRESULT game_transport_factory(REFIID iid,void** factory);
struct RawGamepadReading {
    std::uint64_t timestamp = 0; // Monotonic 100 ns units, not wall-clock time.
    std::uint32_t buttons = 0;
    float left_trigger = 0, right_trigger = 0;
    float left_x = 0, left_y = 0, right_x = 0, right_y = 0;
};
static_assert(sizeof(RawGamepadReading)==40 && offsetof(RawGamepadReading,left_trigger)==12);
HRESULT poll_title_input();
HRESULT start_title_input(); // Called on the session dispatcher before title initialization.
void stop_title_input();
std::size_t xbox_user_removed_handlers(); // Test observation.
// Windows.Xbox.Management.Deployment.DownloadableContentPackageManager.
HRESULT dlc_package_manager_factory(REFIID iid, void** factory);
HRESULT package_transfer_manager_factory(REFIID iid, void** factory);
HRESULT package_transfer_watcher_factory(REFIID iid, void** factory);
// Windows.ApplicationModel.Core.CoreApplication (view lifecycle driven here).
HRESULT core_application_factory(REFIID iid, void** factory);
HRESULT core_window_factory(REFIID iid, void** factory);
// Process lifetime: raise the title's Suspending handlers on its window thread and
// wait for its deferrals, at most budget_ms.
enum class SuspendOutcome { suspended, deadline, no_handler };
SuspendOutcome suspend_title(DWORD budget_ms);
bool start_suspend_watch(); // Watches the supervisor's suspend event, then ends the process.
inline constexpr char dlc_package_view_signature[] =
    "pinterface({bbe1fa4c-b0e3-4583-baef-1f1b2e483e56};rc(Windows.Xbox.Management.Deployment.DownloadableContentPackage;"
    "{696996e9-f0f6-4497-a05e-514d915b7d05}))";

} // namespace xboxone::era
