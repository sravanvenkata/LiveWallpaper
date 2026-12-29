# LiveWallpaper

A Windows desktop wallpaper application that plays a local video behind the desktop icons. It uses FFmpeg for video decoding and Direct3D 11 for rendering.

## Current features

- Plays a selected local video as the desktop wallpaper.
- Loops the video when playback reaches the end.
- Provides a system-tray menu to choose a video, pause or resume playback, and exit.
- Uses Intel UHD Graphics hardware decoding; there is currently no software-decoding fallback.
- Can automatically load `assets/test.mp4` when it is found in the working directory or near the application executable.

## Requirements

- Windows 10 or later.
- Visual Studio 2026 (or compatible Visual Studio C++ build tools) with the **Desktop development with C++** workload.
- CMake 3.20 or later.
- An Intel UHD Graphics adapter and a video codec supported by that adapter's hardware decoder.
- vcpkg at `%USERPROFILE%\vcpkg`. The included manifest installs the required FFmpeg libraries.

## Build

Open a **Developer PowerShell for Visual Studio** in the project directory. If vcpkg is not already installed at the path above, install it once:

```powershell
git clone https://github.com/microsoft/vcpkg.git "$env:USERPROFILE\vcpkg"
& "$env:USERPROFILE\vcpkg\bootstrap-vcpkg.bat"
```

Configure the project and build its Debug configuration using the included CMake presets:

```powershell
cmake --preset windows-x64
cmake --build --preset debug
```

The executable is typically produced at `build-ffmpeg\Debug\LiveWallpaper.exe`.

## Run and use

Run `LiveWallpaper.exe`. If `assets\test.mp4` is found in the current directory or in a nearby parent directory, it starts automatically. Otherwise, use the tray icon's **Choose video...** command to select a video.

Open the LiveWallpaper tray menu to:

- **Choose video...** — select a video file. The file picker includes MP4, MKV, WebM, MOV, AVI, and M4V files.
- **Pause wallpaper** — pause the active wallpaper.
- **Resume wallpaper** — continue playback.
- **Exit** — stop playback and return to the original desktop wallpaper.

The listed file extensions are picker filters, not a guarantee that every file will play. Decoding depends on whether the selected video uses a codec supported by the Intel GPU and the FFmpeg build. H.264 MP4 is a suggested format to try if a video does not play.

## Future work

- Add music playback to wallpapers, including audio playback and suitable controls.
- Make wallpapers react to mouse movement, such as by animating or changing visual effects in response to the pointer.

These are planned ideas; music playback and mouse-reactive behavior are not implemented yet.

## Authors

- Sravan
- ChatGPT (AI assistant)
