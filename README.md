# xone-native

[Português (Brasil)](README.pt-BR.md) · [Setup guide](https://fabegalo.github.io/native-projects/tutorials/#xone-native) · [Test results](STATUS.md)

Explore Xbox One software on Windows x64 with the console's original dashboard, a read-only inspector and the experimental xone-era runtime.

<p align="center">
  <img src="docs/assets/screenshots/sonic-mania-angel-island.png" alt="Sonic and Tails on Angel Island in Sonic Mania" width="49%" />
  <img src="docs/assets/screenshots/forza-horizon-2-coast.png" alt="A Lamborghini approaching a tunnel in Forza Horizon 2" width="49%" />
</p>

*Sonic Mania and Forza Horizon 2 running in xone-era on December 24, 2026.*

## Current status

The original SystemOS boot and full commercial gameplay are still under investigation. A Windows x64 technical preview is available from [Releases](https://github.com/fabegalo/xone-native/releases).

## Build from source

Source builds use Python 3.12+ to fetch and verify Kitware CMake and CTest 4.5.2 in `.local/toolchains`. For offline use, place the official archive for the build host there first. The packaged launcher needs none of these build tools.

On Windows x64, use PowerShell 7, Ninja and the Visual Studio C++ build tools with the Windows SDK. The script downloads and verifies LLVM 23.1.7.

```powershell
./tools/build-windows.ps1
python tools/bootstrap_cmake.py ctest --test-dir build-clang --output-on-failure
```

On Linux and macOS, build the read-only inspector with a C++20 compiler.

```sh
python3 tools/bootstrap_cmake.py cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
python3 tools/bootstrap_cmake.py cmake --build build --config Release
python3 tools/bootstrap_cmake.py ctest --test-dir build -C Release --output-on-failure
```

Run it on files that you lawfully possess and are authorized to analyze:

```sh
./build/xone-native inspect /path/to/system.xvd --json
./build/xone-native inspect /path/to/component.exe
```

On Windows, use `build-clang/xone-native.exe`. The inspector does **not** copy, unpack, decrypt, authenticate, modify or execute the input. A PE32+ result does not identify a binary as Xbox One software on its own.


Use only files you have permission to use. Games, console firmware and keys are not included.

### Original dashboard

The retail Xbox One dashboard runs from console files you extracted yourself. It needs Windows 11 x64 with Developer Mode on. The launcher includes a private Python runtime in the adjacent `tools/` directory. Prepare it once, choose a profile and add folders with extracted title packages (each with its `AppxManifest.xml`):

```sh
.\tools\python\python.exe -I -B .\tools\systemos_shell.py /path/to/extracted/Xbox
xone-native profile "Player"
xone-native import /path/to/games
xone-native
```

`xone-launcher` does the same from a window: it adds games, chooses the profile, prepares the dashboard, chooses the graphics driver and starts a title through the dashboard.

Titles start from the dashboard through `xone-era`, which must be built next to `xone-native` (Windows x64), and stay in place. The Guide button opens the console's own Guide over the dashboard or a running title; its Home entry, or Home on the keyboard, returns to the dashboard. Accounts, the network and the store do not work. Profiles, the library and title saves live in `%LOCALAPPDATA%\xone-native` (override with `XONE_NATIVE_HOME`).

Open `xone-launcher.exe` in the extracted release. The launcher offers Microsoft's out-of-support Visual C++ 2012 x64 runtime if missing. Windows may ask for permission. Game performance, graphics and audio remain experimental.

[Documentation](docs/README.md) · [Runtime progress](docs/M1-STATUS.md) · [Contributing](CONTRIBUTING.md)

Original xone-native code is under [BSD-3-Clause](LICENSE). Third-party components retain their own terms; none are vendored at M0. See the public research in [Xbox One Research](https://github.com/xboxoneresearch/wiki), [WinDurango](https://github.com/WinDurango/WinDurango) and public [Azimuth](https://almost-there-games.itch.io/azimuth) documentation. Azimuth's source is not available for reuse here. [x360-native](https://github.com/fabegalo/x360-native) is a separate, inspirational project.
