// SPDX-License-Identifier: BSD-3-Clause
// The management launcher: library, profiles and preparation. Its window is drawn by Windows' own XAML, the
// technology of the original dashboard, hosted in an ordinary window, so no package is registered. The games
// themselves run in the original dashboard, which xone-native.exe opens.
#include "library.h"
#include "xboxone_native/original_shell.h"

#include <windows.h>
#undef GetCurrentTime // XAML has a member with this name
#include <dwmapi.h>
#include <shcore.h>
#include <shellapi.h>
#include <shlwapi.h>
#include <shobjidl.h>
#include <windows.ui.xaml.hosting.desktopwindowxamlsource.h>
#include <xinput.h>

#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Storage.Streams.h>
#include <winrt/Windows.UI.Core.h>
#include <winrt/Windows.UI.Xaml.Automation.h>
#include <winrt/Windows.UI.Xaml.Controls.Primitives.h>
#include <winrt/Windows.UI.Xaml.Controls.h>
#include <winrt/Windows.UI.Xaml.Hosting.h>
#include <winrt/Windows.UI.Xaml.Input.h>
#include <winrt/Windows.UI.Xaml.Markup.h>
#include <winrt/Windows.UI.Xaml.Media.Imaging.h>
#include <winrt/Windows.UI.Xaml.Media.h>
#include <winrt/Windows.UI.Xaml.h>

#include <algorithm>
#include <ctime>
#include <fstream>
#include <functional>
#include <iterator>
#include <optional>
#include <thread>

namespace {
namespace fs = std::filesystem;
namespace console = xboxone::console;
namespace library = xboxone::library;
namespace xaml = winrt::Windows::UI::Xaml;
namespace controls = winrt::Windows::UI::Xaml::Controls;
using controls::Button;
using controls::TextBlock;
using winrt::hstring;

enum class Page { games, profiles, system };

constexpr wchar_t window_class[] = L"XoneNativeLauncher";
constexpr UINT_PTR controller_timer = 1, session_timer = 2;

constexpr wchar_t frame_xaml[] = LR"(
<Grid xmlns="http://schemas.microsoft.com/winfx/2006/xaml/presentation" xmlns:x="http://schemas.microsoft.com/winfx/2006/xaml"
      RequestedTheme="Dark" Background="#FF0E0E10" XYFocusKeyboardNavigation="Enabled">
  <Grid.Resources>
    <SolidColorBrush x:Key="ToggleSwitchFillOn" Color="#FF107C10"/>
    <SolidColorBrush x:Key="ToggleSwitchFillOnPointerOver" Color="#FF13A10E"/>
    <SolidColorBrush x:Key="ToggleSwitchFillOnPressed" Color="#FF0E6A0E"/>
    <Style TargetType="Button">
      <Setter Property="CornerRadius" Value="6"/>
      <Setter Property="MinHeight" Value="44"/>
      <Setter Property="Padding" Value="22,8"/>
      <Setter Property="FontSize" Value="16"/>
      <Setter Property="Background" Value="#33FFFFFF"/>
      <Setter Property="UseSystemFocusVisuals" Value="True"/>
      <Setter Property="FocusVisualPrimaryBrush" Value="White"/>
      <Setter Property="FocusVisualPrimaryThickness" Value="3"/>
      <Setter Property="FocusVisualSecondaryThickness" Value="0"/>
      <Setter Property="FocusVisualMargin" Value="-5"/>
    </Style>
  </Grid.Resources>
  <Image x:Name="Art" Stretch="UniformToFill" HorizontalAlignment="Center" VerticalAlignment="Center"/>
  <Grid x:Name="Shade">
    <Rectangle><Rectangle.Fill><LinearGradientBrush StartPoint="0,0" EndPoint="1,0">
      <GradientStop Color="#F20E0E10" Offset="0"/><GradientStop Color="#990E0E10" Offset=".5"/><GradientStop Color="#330E0E10" Offset="1"/>
    </LinearGradientBrush></Rectangle.Fill></Rectangle>
    <Rectangle><Rectangle.Fill><LinearGradientBrush StartPoint="0,0" EndPoint="0,1">
      <GradientStop Color="#B30E0E10" Offset="0"/><GradientStop Color="#000E0E10" Offset=".3"/><GradientStop Color="#E60E0E10" Offset="1"/>
    </LinearGradientBrush></Rectangle.Fill></Rectangle>
  </Grid>
  <Grid Padding="56,30,56,34">
    <Grid.RowDefinitions><RowDefinition Height="Auto"/><RowDefinition Height="*"/><RowDefinition Height="Auto"/></Grid.RowDefinitions>
    <Grid>
      <StackPanel x:Name="Tabs" Orientation="Horizontal" Spacing="10"/>
      <StackPanel Orientation="Horizontal" HorizontalAlignment="Right" Spacing="18">
        <TextBlock x:Name="Who" FontSize="16" VerticalAlignment="Center"/>
        <TextBlock x:Name="Clock" FontSize="16" VerticalAlignment="Center" Opacity=".75"/>
      </StackPanel>
    </Grid>
    <ContentControl x:Name="Page" Grid.Row="1" IsTabStop="False" HorizontalContentAlignment="Stretch" VerticalContentAlignment="Stretch"/>
    <StackPanel x:Name="Notice" Grid.Row="2" Spacing="8" Margin="0,18,0,0" Visibility="Collapsed">
      <ProgressBar x:Name="Progress" IsIndeterminate="True" Foreground="#FF13A10E"/>
      <TextBlock x:Name="Message" FontSize="15" TextWrapping="Wrap" MaxLines="3"/>
    </StackPanel>
  </Grid>
</Grid>)";

constexpr wchar_t games_xaml[] = LR"(
<Grid xmlns="http://schemas.microsoft.com/winfx/2006/xaml/presentation" xmlns:x="http://schemas.microsoft.com/winfx/2006/xaml">
  <Grid.RowDefinitions><RowDefinition Height="*"/><RowDefinition Height="Auto"/></Grid.RowDefinitions>
  <StackPanel VerticalAlignment="Bottom" HorizontalAlignment="Left" MaxWidth="760" Spacing="10" Margin="0,0,0,34">
    <TextBlock x:Name="Name" FontSize="46" FontWeight="SemiBold" TextWrapping="Wrap" MaxLines="2" TextTrimming="CharacterEllipsis"/>
    <TextBlock x:Name="Facts" FontSize="16" Opacity=".8" TextWrapping="Wrap"/>
    <TextBlock x:Name="Detail" FontSize="14" Opacity=".6" TextWrapping="Wrap" MaxLines="3" TextTrimming="CharacterEllipsis"/>
    <StackPanel x:Name="Actions" Orientation="Horizontal" Spacing="14" Margin="0,14,0,0"/>
  </StackPanel>
  <ScrollViewer Grid.Row="1" HorizontalScrollBarVisibility="Auto" HorizontalScrollMode="Auto" VerticalScrollMode="Disabled" VerticalScrollBarVisibility="Disabled" Margin="-8,0">
    <StackPanel x:Name="Tiles" Orientation="Horizontal" Spacing="18" Padding="8,8,8,16"/>
  </ScrollViewer>
</Grid>)";

constexpr wchar_t list_xaml[] = LR"(
<ScrollViewer xmlns="http://schemas.microsoft.com/winfx/2006/xaml/presentation" xmlns:x="http://schemas.microsoft.com/winfx/2006/xaml" VerticalScrollBarVisibility="Auto">
  <StackPanel x:Name="Items" Spacing="14" Padding="8,40,24,24" MaxWidth="860" HorizontalAlignment="Left"/>
</ScrollViewer>)";

constexpr wchar_t card_xaml[] = LR"(
<Grid xmlns="http://schemas.microsoft.com/winfx/2006/xaml/presentation" xmlns:x="http://schemas.microsoft.com/winfx/2006/xaml"
      Background="#FF1F1F23" CornerRadius="8" Padding="24,18" MinWidth="640" ColumnSpacing="24">
  <Grid.ColumnDefinitions><ColumnDefinition Width="*"/><ColumnDefinition Width="Auto"/></Grid.ColumnDefinitions>
  <StackPanel VerticalAlignment="Center" Spacing="4">
    <TextBlock x:Name="Title" FontSize="18" FontWeight="SemiBold" TextWrapping="Wrap"/>
    <TextBlock x:Name="Text" FontSize="14" Opacity=".7" TextWrapping="Wrap"/>
  </StackPanel>
  <StackPanel x:Name="Actions" Grid.Column="1" Orientation="Horizontal" Spacing="12" VerticalAlignment="Center"/>
</Grid>)";

winrt::Windows::UI::Color color(BYTE r, BYTE g, BYTE b) { return {255, r, g, b}; }
xaml::Media::SolidColorBrush brush(winrt::Windows::UI::Color c) { return xaml::Media::SolidColorBrush(c); }
template <class T> T load(const wchar_t* text) { return xaml::Markup::XamlReader::Load(text).as<T>(); }
template <class T> T part(const xaml::FrameworkElement& parent, const wchar_t* name) { return parent.FindName(name).as<T>(); }

xaml::Media::ImageSource picture(const std::string& file, int width) { // null when there is none
    winrt::com_ptr<IStream> stream;
    winrt::Windows::Storage::Streams::IRandomAccessStream content{nullptr};
    if (file.empty() || FAILED(SHCreateStreamOnFileEx(library::to_path(file).c_str(), STGM_READ | STGM_SHARE_DENY_WRITE, 0, FALSE, nullptr, stream.put())) ||
        FAILED(CreateRandomAccessStreamOverStream(stream.get(), BSOS_DEFAULT, winrt::guid_of<decltype(content)>(), winrt::put_abi(content)))) return nullptr;
    xaml::Media::Imaging::BitmapImage image;
    image.DecodePixelWidth(width);
    image.SetSourceAsync(content); // a damaged picture only leaves its place empty
    return image;
}

std::optional<fs::path> choose_folder(HWND owner, const wchar_t* title) {
    const auto dialog = winrt::create_instance<IFileOpenDialog>(CLSID_FileOpenDialog);
    winrt::com_ptr<IShellItem> item;
    wchar_t* name = nullptr;
    dialog->SetOptions(FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    dialog->SetTitle(title);
    if (FAILED(dialog->Show(owner)) || FAILED(dialog->GetResult(item.put())) || FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &name))) return std::nullopt;
    const fs::path chosen(name);
    CoTaskMemFree(name);
    return chosen;
}

std::wstring quoted(const fs::path& path) { // folder names cannot hold quotes; a final backslash would escape ours
    auto text = path.wstring();
    if (text.ends_with(L'\\')) text += L'\\';
    return L'"' + text + L'"';
}

// ERA resolves these two legacy imports from the system directory.
// Use the adjacent interpreter only when needed, never a copy from PATH.
bool check_runtime(bool probe = false) {
    if (!probe) {
        wchar_t folder[MAX_PATH];
        const UINT length = GetSystemDirectoryW(folder, MAX_PATH);
        if (length && length < MAX_PATH) {
            std::error_code ec;
            if (fs::is_regular_file(fs::path(folder) / "msvcr110.dll", ec) &&
                fs::is_regular_file(fs::path(folder) / "msvcp110.dll", ec)) return true;
        }
    }
    const auto tools = library::program_folder() / "tools";
    const auto python = tools / "python/python.exe";
    auto command = quoted(python) + L" -I -B " + quoted(tools / "era_runtime.py") +
                   (probe ? L" --probe" : L" --setup");
    STARTUPINFOW startup{sizeof startup};
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(python.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                        nullptr, tools.c_str(), &startup, &process)) return false;
    CloseHandle(process.hThread);
    const winrt::handle running(process.hProcess);
    WaitForSingleObject(running.get(), INFINITE);
    DWORD code = 1;
    return GetExitCodeProcess(running.get(), &code) && code == 0;
}

// Runs the preparation and returns whether it worked, with the last thing it said.
bool prepare_dashboard(const fs::path& tool, const fs::path& image, const fs::path& root, std::string& said) {
    std::error_code ec;
    fs::create_directories(root / "logs", ec);
    const auto log = root / "logs" / "preparation.log";
    SECURITY_ATTRIBUTES inherit{sizeof inherit, nullptr, TRUE};
    winrt::file_handle output(CreateFileW(log.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &inherit, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!output) { said = library::utf8(log); return false; }
    STARTUPINFOW startup{sizeof startup};
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdOutput = startup.hStdError = output.get();
    PROCESS_INFORMATION process{};
    const auto python = tool.parent_path() / "python" / "python.exe";
    auto command = quoted(python) + L" -I -B " + quoted(tool) + L' ' + quoted(image) + L" --root " + quoted(root);
    if (!CreateProcessW(python.c_str(), command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, tool.parent_path().c_str(), &startup, &process)) {
        said = GetLastError() == ERROR_FILE_NOT_FOUND ? "Incomplete installation: tools/python/python.exe is missing" : "Win32 " + std::to_string(GetLastError());
        return false;
    }
    CloseHandle(process.hThread);
    const winrt::handle running(process.hProcess);
    WaitForSingleObject(running.get(), INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(running.get(), &code);
    output.close();
    std::ifstream in(log, std::ios::binary);
    for (std::string line; std::getline(in, line);) if (line.find_first_not_of(" \r\t") != std::string::npos) said = line;
    return code == 0;
}

class Launcher {
public:
    explicit Launcher(HWND window) : window_(window) {
        source_ = xaml::Hosting::DesktopWindowXamlSource();
        const auto native = source_.as<IDesktopWindowXamlSourceNative2>();
        winrt::check_hresult(native->AttachToWindow(window));
        winrt::check_hresult(native->get_WindowHandle(&island_));
        native_ = native;
        frame_ = load<controls::Grid>(frame_xaml);
        source_.Content(frame_);
        frame_.PreviewKeyDown([this](auto&&, const xaml::Input::KeyRoutedEventArgs& key) {
            // Windows may deliver the controller by itself; then it must not be read twice.
            if (key.OriginalKey() >= winrt::Windows::System::VirtualKey::GamepadA) own_controller_ = false;
        });
        reload();
        resize();
        ShowWindow(island_, SW_SHOW);
        show(Page::games);
        check_all();
        SetTimer(window_, controller_timer, 16, nullptr);
        SetTimer(window_, session_timer, 500, nullptr);
    }
    ~Launcher() { source_.Close(); }

    bool take(const MSG& message) {
        BOOL taken = FALSE;
        return SUCCEEDED(native_->PreTranslateMessage(&message, &taken)) && taken;
    }
    void resize() {
        RECT area{};
        GetClientRect(window_, &area);
        SetWindowPos(island_, nullptr, 0, 0, area.right, area.bottom, SWP_NOZORDER | SWP_NOACTIVATE);
    }
    void focus() { SetFocus(island_); }
    void timer(UINT_PTR id) { id == controller_timer ? read_controller() : watch_session(); }
    bool may_close() {
        if (busy_) say(text(L"Wait until this finishes: ", L"Espere terminar: ") + std::wstring(doing_));
        return !busy_;
    }

private:
    const wchar_t* text(const wchar_t* english, const wchar_t* portuguese) const { return state_.settings.language == "pt-BR" ? portuguese : english; }
    std::wstring join(const wchar_t* a, const std::wstring& b) const { return a + b; }
    static std::wstring wide(const std::string& value) { return std::wstring(winrt::to_hstring(value)); }
    bool locked() const { return busy_ || open_; }

    // --- State ---------------------------------------------------------------
    void reload() {
        std::string error;
        readable_ = console::load(root_, state_, error);
        if (!error.empty()) say(wide(error));
        const auto* profile = current_profile();
        part<TextBlock>(frame_, L"Who").Text(profile ? winrt::to_hstring(profile->name) : hstring(text(L"No profile", L"Sem perfil")));
        xaml::ElementSoundPlayer::State(state_.settings.ui_sounds ? xaml::ElementSoundPlayerState::On : xaml::ElementSoundPlayerState::Off);
        xaml::ElementSoundPlayer::Volume(state_.settings.ui_volume / 100.0);
        SetWindowTextW(window_, (L"xone-native  " + wide(NATIVE_VERSION)).c_str());
        if (!console::find_title(state_, selected_)) selected_ = state_.titles.empty() ? std::string{} : latest()->id;
    }
    const console::Title* latest() const {
        return &*std::max_element(state_.titles.begin(), state_.titles.end(), [](const auto& a, const auto& b) { return a.last_played < b.last_played; });
    }
    const console::Profile* current_profile() {
        if (const auto* profile = console::find_profile(state_, state_.settings.last_profile)) return profile;
        return state_.profiles.empty() ? nullptr : &state_.profiles.front();
    }
    // The file may have changed since it was read: the change is applied to what it holds now.
    void change(const std::function<void(console::State&)>& apply, bool redraw = true) {
        std::string error;
        console::State now;
        if (locked() || !readable_) return;
        if (console::load(root_, now, error)) {
            apply(now);
            if (console::save(root_, now, error)) error.clear();
        }
        reload();
        if (!error.empty()) say(wide(error));
        if (redraw || !error.empty()) show(page_);
    }

    // --- Notices and work ----------------------------------------------------
    void say(const std::wstring& message, bool working = false) {
        part<TextBlock>(frame_, L"Message").Text(message);
        part<controls::ProgressBar>(frame_, L"Progress").Visibility(working ? xaml::Visibility::Visible : xaml::Visibility::Collapsed);
        part<controls::StackPanel>(frame_, L"Notice").Visibility(message.empty() ? xaml::Visibility::Collapsed : xaml::Visibility::Visible);
    }
    // `work` runs on a thread of its own, and what it returns runs here afterwards.
    void work(const std::wstring& doing, std::function<std::function<void()>()> job) {
        if (busy_) return;
        busy_ = true;
        doing_ = doing;
        say(doing, true);
        show(page_);
        std::thread([this, job = std::move(job), queue = frame_.Dispatcher()] {
            std::function<void()> finish;
            try {
                finish = job();
            } catch (const std::exception& failure) {
                finish = [this, what = std::string(failure.what())] { say(wide(what)); };
            }
            queue.RunAsync(winrt::Windows::UI::Core::CoreDispatcherPriority::Normal, [this, finish] {
                busy_ = false;
                say({});
                reload();
                finish();
                show(page_);
            });
        }).detach();
    }
    void check_all() {
        work(text(L"Checking the original dashboard and the games", L"Conferindo a dash original e os jogos"), [this] {
            std::string problem;
            if (!xboxone::shell::session_open()) library::check_blocked(root_, problem); // an open session owns the state
            std::string source, error;
            const bool ready = xboxone::shell::verify_stage(root_ / "systemos", source, error);
            return [this, ready, source, error, problem] {
                prepared_ = ready;
                dashboard_ = ready ? source : error;
                say(wide(problem));
            };
        });
    }
    void add_games() {
        const auto folder = choose_folder(window_, text(L"Choose a game's folder, or a folder that holds games", L"Escolha a pasta de um jogo, ou uma pasta com jogos"));
        if (!folder) return;
        work(text(L"Looking for games and checking them", L"Procurando e conferindo os jogos"), [this, folder = *folder] {
            library::Import result;
            std::string error;
            const bool ready = check_runtime();
            if (!ready) error = "Microsoft Visual C++ 2012 x64 required / componente necessário";
            const bool done = ready && library::import_titles(root_, folder, result, error);
            return [this, done, result, error] {
                auto message = done ? std::to_wstring(result.added) + text(L" added, ", L" adicionados, ") + std::to_wstring(result.names.size()) + text(L" found", L" encontrados") : wide(error);
                for (const auto& left_out : result.errors) message += L"\n" + wide(left_out);
                say(message);
            };
        });
    }
    void prepare() {
        const auto tool = library::program_folder() / "tools" / "systemos_shell.py";
        if (!fs::is_regular_file(tool)) return say(text(L"tools/systemos_shell.py was not found near the program", L"tools/systemos_shell.py nÃ£o foi encontrado perto do programa"));
        const auto image = choose_folder(window_, text(L"Choose the extracted console system (the folder with C, X and Y)", L"Escolha o sistema extraÃ­do do console (a pasta com C, X e Y)"));
        if (!image) return;
        std::error_code ec;
        for (const auto* needed : {L"C", L"X", L"Y"})
            if (!fs::is_directory(*image / needed, ec)) return say(join(text(L"That folder does not have ", L"Essa pasta nÃ£o tem "), needed));
        work(text(L"Preparing the original dashboard. This takes a few minutes", L"Preparando a dash original. Leva alguns minutos"), [this, tool, image = *image] {
            std::string said, source, error;
            const bool done = prepare_dashboard(tool, image, root_, said);
            const bool ready = xboxone::shell::verify_stage(root_ / "systemos", source, error);
            return [this, done, said, ready, source, error] {
                prepared_ = ready;
                dashboard_ = ready ? source : error;
                if (!done) say(join(text(L"The preparation failed: ", L"A preparaÃ§Ã£o falhou: "), wide(said)));
            };
        });
    }

    // --- The original dashboard ----------------------------------------------
    void open_console(const std::string& title) {
        if (locked()) return;
        if (!current_profile()) { show(Page::profiles); return say(text(L"Create a profile first", L"Crie um perfil primeiro")); }
        if (!prepared_) { show(Page::system); return say(text(L"Prepare the original dashboard first", L"Prepare a dash original primeiro")); }
        if (!check_runtime()) return say(text(L"Microsoft Visual C++ 2012 x64 is required", L"É necessário o Microsoft Visual C++ 2012 x64"));
        const auto program = library::program_folder() / "xone-native.exe";
        auto command = quoted(program) + (title.empty() ? L"" : L" play " + wide(title)); // the identifier is plain hexadecimal
        STARTUPINFOW startup{sizeof startup};
        PROCESS_INFORMATION process{};
        if (!CreateProcessW(program.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, library::program_folder().c_str(), &startup, &process))
            return say(L"xone-native.exe: Win32 " + std::to_wstring(GetLastError()));
        AllowSetForegroundWindow(process.dwProcessId);
        CloseHandle(process.hThread);
        console_.attach(process.hProcess);
        open_ = true;
        if (!title.empty()) selected_ = title;
        say(text(L"The original dashboard is open. This window comes back when it closes", L"A dash original estÃ¡ aberta. Esta janela volta quando ela fechar"));
        show(page_);
    }
    void watch_session() {
        const auto now = std::time(nullptr);
        std::tm local{};
        localtime_s(&local, &now);
        wchar_t clock[8];
        wcsftime(clock, std::size(clock), L"%H:%M", &local);
        part<TextBlock>(frame_, L"Clock").Text(clock);
        const bool ours = console_ && WaitForSingleObject(console_.get(), 0) == WAIT_TIMEOUT, open = ours || xboxone::shell::session_open();
        if (open == open_) return;
        open_ = open;
        if (open) say(text(L"The original dashboard is open", L"A dash original estÃ¡ aberta"));
        else {
            const bool returned = static_cast<bool>(console_);
            console_.close();
            say({});
            reload();
            if (returned) SetForegroundWindow(window_);
        }
        show(page_);
    }

    // --- Pages ---------------------------------------------------------------
    Button button(const std::wstring& label, bool enabled, const std::function<void()>& action, bool main = false) {
        Button made;
        made.Content(winrt::box_value(hstring(label)));
        made.IsEnabled(enabled);
        if (main) made.Background(brush(color(0x10, 0x7C, 0x10)));
        made.Click([action](auto&&...) { action(); });
        return made;
    }
    controls::Grid card(const std::wstring& title, const std::wstring& detail, std::initializer_list<xaml::UIElement> actions) {
        const auto made = load<controls::Grid>(card_xaml);
        part<TextBlock>(made, L"Title").Text(title);
        part<TextBlock>(made, L"Text").Text(detail);
        for (const auto& action : actions) part<controls::StackPanel>(made, L"Actions").Children().Append(action);
        return made;
    }
    void show(Page page) {
        page_ = page;
        const auto tabs = part<controls::StackPanel>(frame_, L"Tabs").Children();
        tabs.Clear();
        first_ = nullptr;
        for (const auto& [target, label] : {std::pair{Page::games, text(L"Games", L"Jogos")}, {Page::profiles, text(L"Profiles", L"Perfis")}, {Page::system, text(L"System", L"Sistema")}}) {
            const auto tab = button(label, true, [this, target] { if (page_ != target) show(target); });
            tab.Background(brush(target == page ? color(0x3A, 0x3A, 0x40) : winrt::Windows::UI::Color{0, 0, 0, 0}));
            tabs.Append(tab);
            if (target == page) first_ = tab;
        }
        part<controls::Image>(frame_, L"Art").Source(nullptr);
        const auto content = page == Page::games ? games() : page == Page::profiles ? profiles() : system();
        part<controls::ContentControl>(frame_, L"Page").Content(content);
        focus_later(); // what had it is gone
    }
    void focus_later() { // an element takes the focus only once it is laid out
        frame_.Dispatcher().RunAsync(winrt::Windows::UI::Core::CoreDispatcherPriority::Low, [target = first_] {
            if (target) target.Focus(xaml::FocusState::Programmatic);
        });
    }

    xaml::UIElement games() {
        games_ = load<controls::Grid>(games_xaml);
        const auto tiles = part<controls::StackPanel>(games_, L"Tiles").Children();
        std::vector<const console::Title*> order;
        for (const auto& title : state_.titles) order.push_back(&title);
        std::stable_sort(order.begin(), order.end(), [](const auto* a, const auto* b) { return a->last_played > b->last_played; });
        for (const auto* title : order) {
            auto tile = button({}, true, [] {});
            tile.Width(196);
            tile.Height(196);
            tile.Padding({});
            tile.HorizontalContentAlignment(xaml::HorizontalAlignment::Stretch);
            tile.VerticalContentAlignment(xaml::VerticalAlignment::Stretch);
            xaml::Automation::AutomationProperties::SetName(tile, winrt::to_hstring(title->name));
            unsigned rgb = 0x107C10; // the console's green when the package declares no colour
            if (title->background_color.size() == 7 && title->background_color[0] == '#') rgb = std::strtoul(title->background_color.c_str() + 1, nullptr, 16);
            tile.Background(brush(color(BYTE(rgb >> 16), BYTE(rgb >> 8), BYTE(rgb))));
            controls::Image image;
            image.Stretch(xaml::Media::Stretch::UniformToFill);
            image.Source(picture(title->logo, 392));
            tile.Content(image);
            const auto id = title->id;
            // Moving to a tile selects it. A mouse click does both at once, so it only starts a tile already selected.
            tile.GotFocus([this, id, tile](auto&&...) {
                by_pointer_ = tile.FocusState() == xaml::FocusState::Pointer && selected_ != id;
                select(id);
            });
            tile.Click([this, id](auto&&...) { if (!std::exchange(by_pointer_, false)) open_console(id); });
            tiles.Append(tile);
            if (id == selected_) first_ = tile;
        }
        auto add = button(text(L"Add games", L"Adicionar jogos"), !locked(), [this] { add_games(); });
        add.Width(196);
        add.Height(196);
        tiles.Append(add);
        if (order.empty()) {
            first_ = add;
            part<TextBlock>(games_, L"Name").Text(text(L"Add your first game", L"Adicione seu primeiro jogo"));
            part<TextBlock>(games_, L"Facts").Text(text(L"The games stay in their folder; nothing is copied.", L"Os jogos ficam na pasta deles; nada Ã© copiado."));
        } else select(selected_);
        return games_;
    }
    void select(const std::string& id) {
        const auto* title = console::find_title(state_, id);
        if (!title || !games_) return;
        const auto actions = part<controls::StackPanel>(games_, L"Actions").Children();
        if (id == selected_ && actions.Size()) return;
        selected_ = id;
        part<TextBlock>(games_, L"Name").Text(winrt::to_hstring(title->name));
        auto facts = join(text(L"Version ", L"VersÃ£o "), wide(title->version));
        if (title->play_count) {
            std::tm day{};
            const auto when = static_cast<std::time_t>(title->last_played);
            localtime_s(&day, &when);
            wchar_t date[32];
            wcsftime(date, std::size(date), text(L"%m/%d/%Y", L"%d/%m/%Y"), &day);
            facts += join(text(L"  Â·  Last played ", L"  Â·  Jogado em "), date);
        }
        if (title->readiness == console::Readiness::blocked) facts += text(L"  Â·  Needs something this version does not have", L"  Â·  Precisa de algo que esta versÃ£o ainda nÃ£o tem");
        part<TextBlock>(games_, L"Facts").Text(facts);
        part<TextBlock>(games_, L"Detail").Text(title->readiness == console::Readiness::blocked ? winrt::to_hstring(title->check_detail) : hstring{});
        const auto* profile = current_profile();
        const auto saves = profile ? console::title_storage(root_, *profile, *title) : fs::path{};
        std::error_code ec;
        actions.Clear();
        actions.Append(button(text(L"Play", L"Jogar"), !locked(), [this, id] { open_console(id); }, true));
        actions.Append(button(text(L"Saves folder", L"Pasta dos saves"), profile && fs::is_directory(saves, ec), [this, saves] { ShellExecuteW(window_, L"explore", saves.c_str(), nullptr, nullptr, SW_SHOWNORMAL); }));
        actions.Append(button(text(L"Remove from the list", L"Remover da lista"), !locked(), [this, id] { remove(id); }));
        part<controls::Image>(frame_, L"Art").Source(picture(xboxone::shell::artwork(*title).splash, 1920));
    }

    xaml::UIElement profiles() {
        const auto view = load<controls::ScrollViewer>(list_xaml);
        const auto items = part<controls::StackPanel>(view, L"Items").Children();
        const auto* current = current_profile();
        for (const auto& profile : state_.profiles) {
            const bool chosen = current && current->id == profile.id;
            const auto use = button(chosen ? text(L"In use", L"Em uso") : text(L"Use", L"Usar"), !chosen && !locked(), [this, name = profile.name] { use_profile(name); });
            items.Append(card(wide(profile.name), chosen ? text(L"The dashboard opens with this profile", L"A dash abre com este perfil") : text(L"Has saves of its own", L"Tem saves prÃ³prios"), {use}));
        }
        items.Append(button(text(L"New profile", L"Novo perfil"), !locked(), [this] { new_profile(); }));
        return view;
    }
    void use_profile(const std::string& name) {
        bool created = false;
        std::string error;
        if (locked()) return;
        const bool done = library::select_profile(root_, name, created, error);
        reload();
        say(done ? std::wstring{} : wide(error));
        show(page_);
    }

    xaml::UIElement system() {
        const auto view = load<controls::ScrollViewer>(list_xaml);
        const auto items = part<controls::StackPanel>(view, L"Items").Children();
        std::error_code missing;
        const auto status = prepared_ ? join(text(L"Ready: ", L"Pronta: "), wide(dashboard_)) : dashboard_.empty() ? std::wstring(text(L"Checking", L"Conferindo"))
                          : !fs::exists(root_ / "systemos", missing) ? std::wstring(text(L"Not prepared yet. It comes from a console system you extracted", L"Ainda nÃ£o preparada. Ela vem de um sistema de console que vocÃª extraiu")) : wide(dashboard_);
        items.Append(card(text(L"Original dashboard", L"Dash original"), status,
                          {button(text(L"Open", L"Abrir"), prepared_ && !locked(), [this] { open_console({}); }, true),
                           button(prepared_ ? text(L"Prepare again", L"Preparar de novo") : text(L"Prepare", L"Preparar"), !locked(), [this] { prepare(); })}));
        const auto toggle = [&](const std::wstring& name, bool on, const std::function<void(console::State&, bool)>& apply) {
            controls::ToggleSwitch made;
            made.IsOn(on);
            xaml::Automation::AutomationProperties::SetName(made, name);
            made.OnContent(winrt::box_value(text(L"On", L"Ligado")));
            made.OffContent(winrt::box_value(text(L"Off", L"Desligado")));
            made.IsEnabled(!locked());
            made.Toggled([this, made, apply](auto&&...) { change([value = made.IsOn(), apply](console::State& state) { apply(state, value); }, false); }); // the switch already shows it
            return made;
        };
        items.Append(card(text(L"Original graphics driver", L"Driver grÃ¡fico original"),
                          text(L"Games use the console's own driver, which comes in their package. Off: the project's earlier graphics path.",
                               L"Os jogos usam o driver do prÃ³prio console, que vem no pacote deles. Desligado: o caminho grÃ¡fico anterior do projeto."),
                          {toggle(text(L"Original graphics driver", L"Driver grÃ¡fico original"), state_.settings.original_driver, [](console::State& state, bool on) { state.settings.original_driver = on; })}));
        items.Append(card(text(L"Navigation sounds", L"Sons de navegaÃ§Ã£o"), text(L"Sounds of this window", L"Sons desta janela"),
                          {toggle(text(L"Navigation sounds", L"Sons de navegaÃ§Ã£o"), state_.settings.ui_sounds, [](console::State& state, bool on) { state.settings.ui_sounds = on; })}));
        const bool portuguese = state_.settings.language == "pt-BR";
        items.Append(card(text(L"Language", L"Idioma"), portuguese ? L"PortuguÃªs" : L"English",
                          {button(portuguese ? L"English" : L"PortuguÃªs", !locked(), [this, portuguese] { change([portuguese](console::State& state) { state.settings.language = portuguese ? "en" : "pt-BR"; }); })}));
        items.Append(card(text(L"Data folder", L"Pasta de dados"), root_.wstring(),
                          {button(text(L"Open folder", L"Abrir pasta"), true, [this] { ShellExecuteW(window_, L"explore", root_.c_str(), nullptr, nullptr, SW_SHOWNORMAL); })}));
        return view;
    }

    // --- Questions -----------------------------------------------------------
    controls::ContentDialog dialog(const std::wstring& title, const std::wstring& yes) {
        controls::ContentDialog made;
        made.XamlRoot(frame_.XamlRoot());
        made.RequestedTheme(xaml::ElementTheme::Dark);
        made.Title(winrt::box_value(hstring(title)));
        made.PrimaryButtonText(yes);
        for (const auto* state : {L"AccentButtonBackground", L"AccentButtonBackgroundPointerOver", L"AccentButtonBackgroundPressed"})
            made.Resources().Insert(winrt::box_value(state), brush(color(0x10, 0x7C, 0x10)));
        made.CloseButtonText(text(L"Cancel", L"Cancelar"));
        return made;
    }
    winrt::fire_and_forget remove(std::string id) {
        const auto* title = console::find_title(state_, id);
        if (!title || asking_) co_return;
        const auto question = dialog(join(text(L"Remove ", L"Remover "), wide(title->name)) + L"?", text(L"Remove", L"Remover"));
        question.Content(winrt::box_value(text(L"Only the entry in the list goes. The game's files and its saves stay where they are.",
                                               L"SÃ³ sai da lista. Os arquivos do jogo e os saves ficam onde estÃ£o.")));
        question.DefaultButton(controls::ContentDialogButton::Close);
        asking_ = true;
        const auto answer = co_await question.ShowAsync();
        asking_ = false;
        if (answer == controls::ContentDialogResult::Primary) change([id](console::State& state) { std::erase_if(state.titles, [&](const auto& t) { return t.id == id; }); });
    }
    winrt::fire_and_forget new_profile() {
        if (asking_) co_return;
        const auto question = dialog(text(L"New profile", L"Novo perfil"), text(L"Create", L"Criar"));
        controls::TextBox name;
        name.MaxLength(32);
        name.VerticalAlignment(xaml::VerticalAlignment::Top);
        name.PlaceholderText(text(L"Name", L"Nome"));
        question.Content(name);
        question.DefaultButton(controls::ContentDialogButton::Primary);
        asking_ = true;
        const auto answer = co_await question.ShowAsync();
        asking_ = false;
        if (answer == controls::ContentDialogResult::Primary) use_profile(winrt::to_string(name.Text()));
    }

    // --- Controller ----------------------------------------------------------
    // XAML in an ordinary window does not always hear the controller. It is read here and becomes the keys that
    // XAML already understands, only while this window is the active one.
    static void press(WORD key) {
        INPUT events[2]{};
        for (auto& event : events) { event.type = INPUT_KEYBOARD; event.ki.wVk = key; event.ki.dwFlags = key >= VK_LEFT && key <= VK_DOWN ? KEYEVENTF_EXTENDEDKEY : 0; }
        events[1].ki.dwFlags |= KEYEVENTF_KEYUP;
        SendInput(2, events, sizeof(INPUT));
    }
    void read_controller() {
        if (!own_controller_ || GetForegroundWindow() != window_) { held_ = 0xFFFF; return; } // what is held on return does nothing
        const auto now = GetTickCount64();
        XINPUT_STATE pad{};
        WORD down = 0;
        for (DWORD i = 0; i < XUSER_MAX_COUNT; ++i) {
            if (now < retry_[i]) continue;
            if (XInputGetState(i, &pad) != ERROR_SUCCESS) { retry_[i] = now + 2000; continue; } // asking for an absent one is slow
            down |= pad.Gamepad.wButtons;
            constexpr SHORT reach = 16000;
            if (pad.Gamepad.sThumbLX < -reach) down |= XINPUT_GAMEPAD_DPAD_LEFT;
            if (pad.Gamepad.sThumbLX > reach) down |= XINPUT_GAMEPAD_DPAD_RIGHT;
            if (pad.Gamepad.sThumbLY > reach) down |= XINPUT_GAMEPAD_DPAD_UP;
            if (pad.Gamepad.sThumbLY < -reach) down |= XINPUT_GAMEPAD_DPAD_DOWN;
        }
        constexpr WORD directions = 0xF;
        WORD fresh = down & ~held_;
        if (fresh & directions) repeat_ = now + 400;
        else if (down & held_ & directions && now >= repeat_) { fresh |= down & directions; repeat_ = now + 120; }
        held_ = down;
        struct Key { WORD button, key; };
        constexpr Key keys[] = {{XINPUT_GAMEPAD_DPAD_UP, VK_UP}, {XINPUT_GAMEPAD_DPAD_DOWN, VK_DOWN}, {XINPUT_GAMEPAD_DPAD_LEFT, VK_LEFT},
                                {XINPUT_GAMEPAD_DPAD_RIGHT, VK_RIGHT}, {XINPUT_GAMEPAD_A, VK_SPACE}, {XINPUT_GAMEPAD_B, VK_ESCAPE}};
        for (const auto& [mask, key] : keys)
            if (fresh & mask) press(key);
        if (asking_) return;
        const int side = (fresh & XINPUT_GAMEPAD_RIGHT_SHOULDER ? 1 : 0) - (fresh & XINPUT_GAMEPAD_LEFT_SHOULDER ? 1 : 0);
        if (side) show(static_cast<Page>((static_cast<int>(page_) + 3 + side) % 3));
    }

    HWND window_, island_ = nullptr;
    xaml::Hosting::DesktopWindowXamlSource source_{nullptr};
    winrt::com_ptr<IDesktopWindowXamlSourceNative2> native_;
    controls::Grid frame_{nullptr}, games_{nullptr};
    Button first_{nullptr}; // takes the focus when a page opens
    const fs::path root_ = console::default_root();
    console::State state_;
    std::string selected_, dashboard_; // title shown; identity of the prepared dashboard, or what it lacks
    std::wstring doing_;
    winrt::handle console_; // the xone-native this window started
    Page page_ = Page::games;
    bool readable_ = false, prepared_ = false, busy_ = false, open_ = false, asking_ = false, by_pointer_ = false, own_controller_ = true;
    WORD held_ = 0xFFFF;
    ULONGLONG repeat_ = 0, retry_[XUSER_MAX_COUNT]{};
};

Launcher* launcher = nullptr;

LRESULT CALLBACK on_message(HWND window, UINT message, WPARAM a, LPARAM b) {
    if (launcher) switch (message) {
    case WM_SIZE: launcher->resize(); break;
    case WM_SETFOCUS: launcher->focus(); return 0;
    case WM_TIMER: launcher->timer(a); return 0;
    case WM_CLOSE: if (!IsWindowEnabled(window) || !launcher->may_close()) return 0; break; // disabled while choosing a folder
    }
    switch (message) {
    case WM_GETMINMAXINFO: reinterpret_cast<MINMAXINFO*>(b)->ptMinTrackSize = {900, 620}; return 0;
    case WM_ERASEBKGND: return 1;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(window, message, a, b);
}

int run(HINSTANCE instance, int show) {
    winrt::init_apartment(winrt::apartment_type::single_threaded);
    const auto xaml_core = xaml::Hosting::WindowsXamlManager::InitializeForCurrentThread();
    WNDCLASSW kind{};
    kind.lpfnWndProc = on_message;
    kind.hInstance = instance;
    kind.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(101));
    kind.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    kind.lpszClassName = window_class;
    winrt::check_bool(RegisterClassW(&kind));
    const UINT dpi = GetDpiForSystem();
    const HWND window = CreateWindowExW(0, window_class, L"xone-native", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, CW_USEDEFAULT, CW_USEDEFAULT, MulDiv(1280, dpi, 96), MulDiv(800, dpi, 96), nullptr, nullptr, instance, nullptr);
    winrt::check_pointer(window);
    const BOOL dark = TRUE;
    DwmSetWindowAttribute(window, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof dark);
    {
        Launcher shown(window);
        launcher = &shown;
        ShowWindow(window, show);
        for (MSG message; GetMessageW(&message, nullptr, 0, 0) > 0;) {
            if (shown.take(message)) continue;
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        launcher = nullptr;
    }
    return 0;
}
} // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR arguments, int show) {
    if (arguments && wcscmp(arguments, L"--check") == 0) return check_runtime(true) ? 0 : 1;
    const winrt::handle single(CreateMutexW(nullptr, FALSE, L"Local\\xone-native-launcher"));
    if (GetLastError() == ERROR_ALREADY_EXISTS) { // one window is enough: bring the open one forward
        if (const HWND open = FindWindowW(window_class, nullptr)) {
            if (IsIconic(open)) ShowWindow(open, SW_RESTORE);
            SetForegroundWindow(open);
        }
        return 0;
    }
    try {
        return run(instance, show);
    } catch (const winrt::hresult_error& failure) {
        MessageBoxW(nullptr, failure.message().c_str(), L"xone-native", MB_ICONERROR);
    } catch (const std::exception& failure) {
        MessageBoxA(nullptr, failure.what(), "xone-native", MB_ICONERROR);
    }
    return 1;
}
