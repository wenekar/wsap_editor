# Color themes

## Follow the Linux desktop

New Linux profiles follow the desktop by default. Choose a theme or an accent
in WSAP Settings to update open editor windows. The editor uses the desktop
colors for text, backgrounds, controls, and selections. Syntax highlighting
and terminal colors start from One Light or One Dark to match the desktop.

An existing profile retains its selected theme. To follow the desktop again,
press `Ctrl+K`, then `Ctrl+T`, and choose **Follow Desktop**. The editor saves
`"theme_name": "Desktop"` in that profile. If the desktop has yet to publish
its palette, the editor uses One Dark until the first update.

## Download a theme

`wsap_editor` searches and installs color themes from the Zed extension catalog and Open VSX. Open the Theme Selector (`Cmd+K`, `Cmd+T` on macOS; `Ctrl+K`, `Ctrl+T` on Linux and Windows), enter a query, select "Search Themes on Web...", and press `Enter`. Select a theme—and a variant when the package provides multiple—to install and apply the palette.

## Searching and installing themes

Typing in the Theme Selector filters installed themes locally. Submitting a web search queries the Zed extension catalog and Open VSX. Results identify the registry and package, and either catalog can return matches when the other is unavailable. Press `Escape` to cancel a pending request without applying a theme.

`wsap_editor` supports Zed themes and VS Code color themes, preserving built-in light or dark defaults for any colors a theme omits. Theme installation reads color definitions only and never executes extension code.

## Storage

`wsap_editor` loads installed palettes offline from `$XDG_DATA_HOME/wsap_editor/themes/installed.json` (falling back to `~/.local/share/wsap_editor/themes/installed.json`) and saves the active theme selection in `settings.json`. Reinstalling a variant updates its stored palette.
