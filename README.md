# MotoGP 08 - PS2 Recomp

An unofficial native Android (ARM64) and PC (Windows x64) port of the PlayStation 2 version of **MotoGP 08**, with widescreen support, higher internal resolution, and touch controls made for racing.

This port was created using the [PS2 ELF Recomp](https://github.com/PotatoRecomp/PS2-ELFRecomp) SDK.

> [!IMPORTANT]
> This project is under active development. Most testing so far has been on Android. Graphical glitches and frame drops may still occur.

> [!NOTE]
> This project does not include any game assets. You must provide the files from your own legally acquired NTSC-U copy of the game (`SLUS_218.11`).

## Installation

### Android
1. Install the APK and allow storage access on first launch.
2. Copy your NTSC-U disc image (`.iso`, `.chd`, or `.bin`/`.cue`) into `/storage/emulated/0/MotoGP08/`.
3. Launch the game. The menu button at the top centre opens the settings.

### Windows
1. Put your NTSC-U disc image or `SLUS_218.11` in the `assets` folder beside `MotoGP08.exe`.
2. Run `MotoGP08.exe`. The first start compiles the game code for your PC, which only happens once.
3. Press <kbd>F10</kbd> to open the settings.

## Features

- **Widescreen** - The 3D view is wider instead of stretched, and the race HUD sits at the screen edges.
- **Render resolution** - Internal resolution scaling, with optional dynamic resolution on Android.
- **Image options** - Anti-aliasing and scaling filters.
- **Touch controls (Android)** - Racing layout with steering arrows, adjustable position, size, and opacity.
- **Gamepad** - Button mapping, stick deadzone, and vibration.
- **Memory card** - Saves are kept in `memcards/`, with import and export on Android.
- **Languages (Android)** - Settings in English and Indonesian.
- **Update notice (Android)** - Tells you when a new version is available.
- **Diagnostic report** - Saves details about the current frame to `reports/`. Please attach one when reporting a graphical problem.

## Requirements

- **Android**: Android 10 or newer, ARM64, with a Vulkan 1.1 GPU
- **Windows**: Windows 10 64-bit or newer, with a Direct3D 11, Direct3D 12, or Vulkan 1.1 GPU

## Building

Place the `PS2-ELFRecomp` SDK beside this repository (`../PS2-ELFRecomp`) or inside it as `sdk/`, then put `SLUS_218.11` in `assets/`.

### Windows
1. Install Visual Studio 2022 or newer with **Desktop development with C++**, **C++ Clang tools for Windows**, and **C++ CMake tools for Windows**.
2. Run `build.bat`.
3. Run `release.bat` to package a zip without game code.

### Android
1. Run the Windows build once so the game code exists in `generated/game/`.
2. Install JDK 21 and the Android SDK and NDK versions listed in `android/app/build.gradle`.
3. From `android/`, run `gradlew.bat assembleRelease`.
4. The APK is written to `android/app/build/outputs/apk/release/app-release.apk`.

The build uses the profile in `pgo/` automatically.

## Legal

This is a fan project and is not affiliated with or endorsed by the game's developers, publishers, or rights holders. All trademarks belong to their respective owners.
