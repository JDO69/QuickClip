# QuickClip

QuickClip is a lightweight floating clipboard utility for Windows. It provides quick Cut, Copy, and Paste actions, a compact text clipboard history, and automatic display when you interact with text.

## Features

- Compact, always-on-top floating toolbar
- Cut, Copy, and Paste actions
- Text-only clipboard history with up to 20 entries
- Automatic toolbar display for supported text selections and editable fields
- Manual show/hide toggle with `Ctrl + Alt + V`
- Light and dark theme support based on the Windows app theme
- Draggable toolbar with saved window position
- Optional startup behavior registered for the current Windows user
- System tray icon

## Screenshots

### Dark Theme

| Floating Toolbar | Clipboard History |
|:---:|:---:|
| ![QuickClip dark toolbar](Screenshots/toolbar-dark.webp) | ![QuickClip dark history](Screenshots/history-dark.webp) |

### Light Theme

| Floating Toolbar | Clipboard History |
|:---:|:---:|
| ![QuickClip light toolbar](Screenshots/toolbar-light.webp) | ![QuickClip light history](Screenshots/history-light.webp) |

## Requirements

- Windows 10 or later
- Visual Studio 2022 with the **Desktop development with C++** workload
- MSVC v143 build tools and a Windows 10 SDK

## Build

1. Clone or download this repository.
2. Open `QuickClip.sln` in Visual Studio 2022.
3. Select `Debug` or `Release` and choose `x64` or `Win32`.
4. Build the `QuickClip` project.
5. Run the generated application.

The solution's `x86` configuration maps to `Win32` because the project defines Win32 and x64 targets.

## Keyboard Shortcut

Press `Ctrl + Alt + V` to show or hide the toolbar in manual mode.

## Clipboard History

QuickClip stores text history (up to 20 entries) under `%LOCALAPPDATA%\QuickClip`. Non-text clipboard payloads such as files and images are not added to the history.

## Notes

QuickClip uses Windows APIs and UI Automation to detect supported text interactions. Automatic display can depend on what accessibility information an application exposes.

## License

This project is licensed under the MIT License. See [LICENSE](LICENSE).