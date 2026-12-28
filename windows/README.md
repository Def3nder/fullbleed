# FullBleed on Windows

FullBleed runs natively on 64-bit Windows 10 (1703 or newer) and Windows 11. It needs a Direct3D 12 graphics driver. Blood's Windows support is still marked experimental, so treat this version as a preview.

## Install

Extract the ZIP, open PowerShell in the extracted `FullBleed` folder and run

```powershell
powershell -ExecutionPolicy Bypass -File .\install.ps1
```

This installs for your account in `%LOCALAPPDATA%\Programs\FullBleed`, without administrator rights. It adds a Start menu entry, puts the `fullbleed` command on your PATH and offers FullBleed under **Open with** for Markdown files. Run it again from a newer ZIP to upgrade. `uninstall.ps1` in the installed folder removes everything except your settings.

To try FullBleed first, double-click `FullBleed.exe` in the extracted folder. The build is not signed, so SmartScreen may ask for confirmation.

Windows reserves the choice of a default app for you. **Settings → General → Make Default…** registers FullBleed and opens the matching Windows Settings page.

## What differs from Linux and Mac

The [Linux guide](../linux/README.md) describes the shared interface and its shortcuts. On Windows

- Settings, themes and Locations are in `%APPDATA%\FullBleed`. Set `FULLBLEED_CONFIG` to use another folder.
- `FullBleed.exe` is the app and `fullbleed.com` is the same program for terminals and MCP clients. Typing `fullbleed` in a terminal finds the second one. `fullbleed open notes.md` returns at once and uses the running window.
- CLI and MCP requests use a named pipe that only your account can open. It rejects network clients, and the CLI checks who serves the pipe before it sends anything. Access is off until you enable it in Settings.
- PDF export uses Microsoft Edge (or Chrome) in the background with a temporary profile. Printing opens the Windows print dialog with a preview, page ranges and your printer's options. If that dialog is unavailable, FullBleed uses the classic one. PDFs use the paper size of your Windows region.
- Image paths can use `/` or `\`. Images and links on network shares (`\\server\…`) are not loaded from a document, because Windows could send your sign-in to that server. Use a mapped drive instead.
- WebP images need the WebP codec. Windows 11 includes it, and Windows 10 offers it in the Microsoft Store as WebP Image Extensions.

## Screen readers and Magnifier

Narrator, NVDA and other UI Automation clients can read the open document by character, word, line and paragraph, follow the caret and selection, and select text. Lines match the wrapped lines on screen. The document reads as its Markdown source in every view, including Visual and Preview, and its name says which view is open. Preview is read-only. Buttons, tabs, tasks and images have names. Magnifier follows the caret.

Input methods compose text normally but can't reconvert text that is already in the document.

## Build

Install

- [Blood 0.0.25](https://github.com/anomalyco/blood/releases/tag/v0.0.25) for Windows
- [LLVM](https://github.com/llvm/llvm-project/releases) 16 or newer with `clang`, `lld-link` and `llvm-rc`
- Visual Studio Build Tools with the C++ workload and a Windows 11 SDK
- Rust with Cargo, Python 3.9 or newer, and Git

Put `blood` and LLVM on PATH, or unpack them into `.toolchain\blood` and `.toolchain\llvm` at the repository root. Then run from the repository root

```powershell
python windows/build.py            # .build/windows/FullBleed
python windows/build.py dev        # faster build without size optimization
python windows/build.py test       # native service tests and the Blood tests
python windows/build.py access     # read the built app like a screen reader
python windows/build.py package    # portable ZIP in .build/distribution
```

## How it fits together

[build.py](build.py) stages the locked `pkg/ui`, the shared modules from [blood](../blood) and the desktop interface from [linux](../linux). [platform.blood](platform.blood) and [transport.blood](transport.blood) replace the modules that call the operating system. The build adds the Blood half of three Linux patches to `pkg/ui`, plus [host.patch](host.patch), which keeps the window's size when you zoom and makes room for the document in its UI Automation tree.

- [desktop.c](desktop.c) has dialogs, clipboard, file drops, appearance and shell integration.
- [pictures.cpp](pictures.cpp) decodes images with WIC, loads remote ones with WinHTTP and draws diagrams and equations with Direct2D and DirectWrite.
- [access.cpp](access.cpp) is the UI Automation text provider. [access.blood](access.blood) tells it where the text is, and [access_test.cs](access_test.cs) checks it with a real client.
- [pipe.c](pipe.c) carries CLI, MCP and single-window requests.
- [print.cpp](print.cpp) draws the exported PDF for the print preview and the printer.
- [native_test.c](native_test.c) tests these on a private window station with its own clipboard.
