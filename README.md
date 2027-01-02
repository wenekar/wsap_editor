# <img src="assets/wsap_editor.svg" width="44" height="44" alt=""> wsap_editor

**World's first 2420 Hz ready IDE**\
2420 Hz is roughly 413.22 µs; key-to-frame CPU time is 413.40 µs ([benchmark](docs/typing-benchmark.md)).

`wsap_editor` is a local code editor with project search, Git integration, an integrated terminal powered by [`wsap_term`](https://github.com/wenekar/wsap_term), language servers, debugging, tasks, and Vim bindings.

| Editing C and running tests in the terminal | Previewing the editor icon beside its SVG source |
|---|---|
| [![C source, minimap, and passing text and undo tests in One Dark](docs/screenshots/editor.png)](docs/screenshots/editor.png) | [![SVG source and a live preview of the icon in One Light](docs/screenshots/svg.png)](docs/screenshots/svg.png) |

## Install on Linux

Choose a Linux x86-64 package from the [0.3.1 release](https://github.com/wenekar/wsap_editor/releases/tag/v0.3.1). Run the command in your download directory.

| Package | Install or run |
|---|---|
| [AppImage](https://github.com/wenekar/wsap_editor/releases/download/v0.3.1/wsap_editor-0.3.1-x86_64.AppImage) | `chmod +x wsap_editor-0.3.1-x86_64.AppImage && ./wsap_editor-0.3.1-x86_64.AppImage` |
| [Ubuntu 24.04 and 26.04](https://github.com/wenekar/wsap_editor/releases/download/v0.3.1/wsap-editor_0.3.1-1_amd64.deb) | `sudo apt install ./wsap-editor_0.3.1-1_amd64.deb && wsap_editor` |
| [Fedora 44 and 45](https://github.com/wenekar/wsap_editor/releases/download/v0.3.1/wsap-editor-0.3.1-1.fc44.x86_64.rpm) | `sudo dnf install ./wsap-editor-0.3.1-1.fc44.x86_64.rpm && wsap_editor` |
| [Arch Linux package](https://github.com/wenekar/wsap_editor/releases/download/v0.3.1/wsap_editor-0.3.1-1-x86_64.pkg.tar.zst) | `sudo pacman -U ./wsap_editor-0.3.1-1-x86_64.pkg.tar.zst && wsap_editor` |

All four builds support Wayland and X11 and fall back to CPU rendering when Vulkan 1.3 is unavailable. The AppImage requires glibc 2.38 or newer, Fontconfig, Expat, `libxkbcommon`, and `libwayland-client`. If FUSE is unavailable, add `--appimage-extract-and-run` to the launch command. The release includes the [SVG icon](assets/wsap_editor.svg) and [SHA-256 checksums](https://github.com/wenekar/wsap_editor/releases/download/v0.3.1/SHA256SUMS).

## Install on Windows

Download the [Windows x64 ZIP](https://github.com/wenekar/wsap_editor/releases/download/v0.3.1/wsap_editor-0.3.1-windows-x86_64-msvc.zip), extract the entire folder, and run `wsap_editor.exe`. The [Windows guide](docs/windows.md) covers checksum verification, the integrated terminal, settings, and building with MSVC.

## Build and run

```sh
meson setup build -Dbuildtype=debugoptimized
meson compile -C build
build/src/app/wsap_editor --dir .
```

## Documentation

- [Documentation index](docs/README.md)
- [Build and run](docs/build.md)
- [Local workflows](docs/workflows.md)
- [Find, run, and debug individual pytest cases](docs/workflows.md#run-pytest-from-the-editor)
- [Record and inspect frame timings](docs/workflows.md#record-and-inspect-frame-timings)
- [Vim navigation and Zed shortcuts](docs/vim-and-shortcuts.md)
- [Language servers](docs/language-servers.md)
- [Color theme downloads](docs/themes.md)
- [Local VSIX snippet support](docs/vsix.md)

## License

[MIT](LICENSE). Copyright (c) Berke Güzel.
