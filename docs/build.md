# Build and run

For Windows x64, see the [MSVC build and portable ZIP instructions](windows.md).

## Build from the workspace

Run these commands from `wsap_editor` on a fresh checkout. Meson downloads the pinned UI toolkit and terminal subprojects automatically.

```sh
meson setup build -Dbuildtype=debugoptimized
meson compile -C build
build/src/app/wsap_editor --dir .
```

After pulling updates that change a dependency pin in `subprojects/*.wrap`, run `meson subprojects update --reset` from `wsap_editor` before rebuilding.

A manual run of the [CI workflow](../.github/workflows/build.yml) runs the Linux suite and the native Apple silicon suite. The macOS Trash test moves a file and a folder to Finder’s Trash, restores each item, and checks the file contents.

### Python integration tests

Set `WSAP_TEST_PYTHON` to the Python executable in a virtual environment with pytest and debugpy. The [test finder](workflows.md#run-pytest-from-the-editor) checks then collect real cases, run a selection, and inspect variables at a breakpoint. Linux and macOS CI enable these checks.

```sh
python3 -m venv build-python
build-python/bin/python -m pip install pytest debugpy
WSAP_TEST_PYTHON="$PWD/build-python/bin/python" PYTEST_DISABLE_PLUGIN_AUTOLOAD=1 \
  meson test -C build --print-errorlogs ide_pytest_test ide_dap_test ui_python_test ui_panels_test
```

## Package the macOS app

From a clean checkout, build `wsap_editor.app` for the processor of your Mac. The script also needs CMake. It builds the libraries itself, so the app runs on macOS 14 or newer without Homebrew.

```sh
python3 tools/macos/build.py build-macos-app --test
python3 tools/macos/build.py build-macos-app
```

The ZIP is in `build-macos-app/out`. By default, the app has an ad-hoc signature, and macOS blocks its first launch on another Mac until you allow it in System Settings. Set `MACOS_SIGN_IDENTITY` to sign with a certificate from your keychain. The script does not notarize the app.

When you open the app from Finder, it takes `PATH` from your login shell.

## Dependencies and build options

| Dependency | Role |
|---|---|
| Meson 1.6 or newer, Ninja, a C23 compiler, Python 3.10 or newer, Git, `yyjson` | Build tools, asset generation, dependency fetches, and JSON parsing |
| `md4c` | Markdown parsing for previews, notebooks, and language server popups |
| Vulkan, Metal | Optional GPU rendering |
| `libarchive` | Optional theme downloads and local VSIX snippet import |
| `curl` executable | HTTPS requests for theme catalogs and remote icon packs |
| `libpcre2-8`, `libgit2` | Optional regular expression search and Git integration |
| Tree-sitter and language grammars | Optional syntax parsing alongside the built-in lexer |
| `libpng`, `libjpeg`, `libwebp` | Optional image previews |
| `librsvg-2.0` and Cairo on Linux, LunaSVG on Windows | SVG previews and icons |

Building on Linux also requires font and desktop backend development libraries (FreeType, HarfBuzz, Fontconfig, Wayland or X11). Meson uses an installed `md4c` library when available or downloads the pinned release automatically. On macOS, Meson also searches the Homebrew `libarchive` prefix, and AppKit renders built-in icons, SVG icon packs, and SVG previews up to 4096 pixels per side when `librsvg-2.0` and Cairo are absent. At runtime, Git network commands, theme downloads, and language features invoke `git`, `curl`, and language server executables from `PATH`.

Meson reports detected features during setup. `-Denabled_renderers` accepts a comma-separated list from `auto`, `cpu`, `metal`, and `vulkan`. Use `auto` on its own. The default `auto` selects Metal on macOS and probes for Vulkan on Linux and Windows. All builds include the CPU renderer. Pass `-Denabled_renderers=cpu` for a CPU-only build.

## Context menu tests

Run `meson test -C build ui_context_menu_test ui_native_popup_test --print-errorlogs` on Linux.
Each test starts a private headless Sway compositor. Meson reports a skip if a runtime tool
is missing. The inline test can also run directly with `WSAP_TEST_LIVE_WINDOW=1` on Wayland.

| Test | Prerequisites | Check |
|---|---|---|
| `ui_context_menu_test` | Linux, Wayland, Sway | Menu labels and order on the main surface without a pointer serial |
| `ui_native_popup_test` | Linux, Python 3, Sway, grim, Wayland client and scanner, CPU renderer | A right-click opens an `xdg_popup`. The shadow fades into the editor. Select All closes the popup and highlights both lines. |
| `ui_native_popup_test` | Windows, Python 3, interactive desktop at 100% scale, `WSAP_TEST_LIVE_WINDOW=1` | A separate layered window opens. The same shadow and selection checks run on desktop pixels. |

On Windows, keep the editor unobscured during the test. The test sends pointer messages
only to the editor and its popup and leaves the desktop cursor in place.

## Launch options and environment

```sh
build/src/app/wsap_editor [OPTIONS] [FILE[:LINE[:COL]]...]
build/src/app/wsap_editor --dir . src/ui/chrome.c:24
```

| Option or variable | Behavior |
|---|---|
| `--version` | Prints the version and exits without opening a window |
| `--dir PATH` | Opens a workspace directory for project search, Git, tasks, and debugger configuration |
| `FILE[:LINE[:COL]]` | Opens a file at an optional 1-based line and column |
| `--width N`, `--height N` | Sets initial window size (values below 320 or 240 revert to 1280 or 800) |
| `--csd`, `--ssd` | Requests client-side or server-side decorations for this launch (last flag overrides the saved preference) |
| `--vsync`, `--no-vsync` | Overrides the saved VSync preference for this launch |
| `WSAP_EDITOR_CPU=1` | Forces CPU rendering without rebuilding |
| `WSAP_DEBUG_GPU=1` | Prints the selected renderer on startup |
| `WSAP_NO_SESSION=1` | Disables saving and restoring the workspace layout and crash recovery drafts |

## Rendering and window decorations

On Linux, Vulkan builds install a Mesa profile ([`70-wsap-editor.conf`](../assets/70-wsap-editor.conf)) in `<datadir>/drirc.d`. When Mesa reads that directory, its RADV driver places `wsap_editor` command and upload buffers in system memory, reducing CPU stalls between keystrokes on discrete Radeon GPUs. For a local build outside the Mesa search path, test the setting with `radv_cs_domain=gtt build/src/app/wsap_editor` and compare against the driver default with `radv_cs_domain=auto`.

`wsap_editor` requests client-side decorations by default. To persist server-side decorations for subsequent launches, enable "Settings → Appearance → Server-side decorations" and save settings. The compositor decides the active decoration mode. On Wayland, floating client-decorated windows use rounded corners, whereas maximized, tiled, and fullscreen windows use square corners. The title bar switches to a compact menu when horizontal space is limited.
