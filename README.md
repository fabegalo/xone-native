# xone-native

[Português (Brasil)](README.pt-BR.md) · [Setup guide](https://fabegalo.github.io/native-projects/tutorials/#xone-native) · [Test results](STATUS.md)

Explore Xbox One software on Windows x64 with a local dashboard, a read-only inspector and the experimental xone-era runtime.

<p align="center">
  <img src="docs/assets/screenshots/sonic-mania-title.png" alt="Sonic Mania title screen" width="49%" />
  <img src="docs/assets/screenshots/forza-horizon-2-title.webp" alt="Forza Horizon 2 title screen" width="49%" />
</p>

<p align="center">
  <img src="docs/assets/screenshots/local-dashboard-home.png" alt="Local dashboard after suspending a title" width="760" />
</p>

*Sonic Mania and Forza Horizon 2 reached their title screens through xone-era. The local dashboard below is a recreation.*

## Current status

The original SystemOS boot and full commercial gameplay are still under investigation. This project currently builds from source.

## Try the current M0 inspector

The read-only inspector is a **developer tool** alongside the local dashboard. You need CMake and a C++20 compiler. From the repository root:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

Run it on files that you lawfully possess and are authorized to analyze:

```sh
./build/xone-native inspect /path/to/system.xvd --json
./build/xone-native inspect /path/to/component.exe
```

With a Windows multi-config generator, the executable is typically `build\Release\xone-native.exe`; locate the executable in the selected generator's output directory. The inspector does **not** copy, unpack, decrypt, authenticate, modify or execute the input. A PE32+ result does not identify a binary as Xbox One software on its own.


Use only files you have permission to use. Games, console firmware and keys are not included.

### Local dashboard

Run `xone-native` with no arguments (or `xone-native dashboard`). Create a local profile, then use **My games & apps → Import folder** to pick a folder with extracted title packages (each with its `AppxManifest.xml`). Titles start through `xone-era`, which must be built next to `xone-native` (MSVC x64). Keyboard: arrows, Enter = A, Esc = B, F2 = Menu, Del = X, Home = Guide (Ctrl+Home while a title has focus), PageUp/PageDown = bumpers, `[`/`]` = LT/RT (RT jumps to Pins). A title that cannot start shows the runtime's real error. Profiles, settings, the library and title saves live in `%LOCALAPPDATA%\xone-native` (override with `XONE_NATIVE_HOME`).

There are **no downloadable user releases** at this stage. Do not present the repository source archive as a playable application.

[Documentation](docs/README.md) · [Runtime progress](docs/M1-STATUS.md) · [Contributing](CONTRIBUTING.md)

Original xone-native code is under [BSD-3-Clause](LICENSE). Third-party components retain their own terms; none are vendored at M0. See the public research in [Xbox One Research](https://github.com/xboxoneresearch/wiki), [WinDurango](https://github.com/WinDurango/WinDurango) and public [Azimuth](https://almost-there-games.itch.io/azimuth) documentation. Azimuth's source is not available for reuse here. [x360-native](https://github.com/fabegalo/x360-native) is a separate, inspirational project.
