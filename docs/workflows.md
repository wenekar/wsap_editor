# Local workflows

## Files, search, and editing

In Files, select a folder to expand or collapse it and keep keyboard focus in the tree.
Delete or Backspace asks to move the selected item to Trash. **Delete** in the context menu
asks to remove it permanently, including the contents of a folder. Press `Escape` to cancel.
If the contents change while the dialog is open, select the item again to review it.
To restore an item, open Trash on Linux or macOS, or Recycle Bin on Windows. Setting
`XDG_DATA_HOME` on macOS selects the Trash directory under that path.

Text files larger than 50 MiB open as read-only snapshots. You can scroll, search, select,
and copy. The editor skips wrapping, the minimap, syntax analysis, Git annotations, and
language server requests for that tab. Linux uses a copy-on-write snapshot on filesystems
that support it. Otherwise the editor keeps one copy in memory.

Click **Large file (read-only)** in the status bar or run **Editor: Enable Large File Editing**
from the command palette. Choose **Enable Editing** to load the snapshot into the regular editor. This operation can take time and use more memory.
Cancel keeps the snapshot open. Neither choice changes the file on disk.

Click the search field in the title bar to open the picker and switch between Files, Recent, Find in Files, Symbols, Commands, and Commits (Commits appears when a Git repository is open). The arrows beside the search field and the mouse Back and Forward buttons step through your navigation history, and the three layout buttons on the right toggle the primary sidebar, bottom panel, and secondary sidebar.

| Shortcut (macOS / Linux and Windows) | Action |
|---|---|
| `Ctrl+-` / `Alt+Left` | Go back |
| `Ctrl+_` / `Alt+Right` | Go forward |
| `Cmd+F` / `Ctrl+F` | Find in the current file |
| `Cmd+Shift+F` / `Ctrl+Shift+F` | Search across the project |
| `Cmd+Shift+H` / `Ctrl+Shift+H` | Search and replace across the project |
| `Cmd+P` / `Ctrl+P` | Open File Finder |
| `Cmd+Enter` / `Ctrl+Enter` | Open the selected file side by side (from Files or Recent) |
| `Cmd+Shift+P` / `Ctrl+Shift+P` | Open the command palette |
| `Cmd+K`, `Cmd+D` / `Ctrl+K`, `Ctrl+D` | Skip the latest selection and move to the next match |
| `Cmd+T` / `Ctrl+T` | Search project symbols |
| `Cmd+Option+P` / `Ctrl+Alt+P` | Toggle previews in File Finder, Recent, Project Symbols, Outline, and References (remembered across sessions) |
| `Cmd+N` / `Ctrl+N` | Open a new untitled tab |
| `Cmd+S` / `Ctrl+S` | Save the active file |

File Finder matches all words in your query against filenames and folders in any order (for example, `user tasks` finds `backend/user/tasks.py`), ranking filename matches first. When the query is empty, recently opened files appear at the top so pressing `Enter` jumps straight back to your previous file. Append `:line` or `:line:column` (such as `tasks.py:12:5`) to jump directly to that location, or choose "Create File" at the bottom of the list to create a new file along with any missing parent folders in the active project. In multi-folder workspaces, paths are prefixed with their workspace folder name.

In File Finder, Recent Files, and Project Symbols, navigate with the arrow keys, press `Enter` to focus an already-open tab or open the file, or press `Escape` to cancel. Press `Cmd+Enter` on macOS or `Ctrl+Enter` on Linux and Windows in Files or Recent to open a file side by side; save unsaved edits first because side-by-side copies do not share edits. "File → Open Recent Files" (or Recent in the picker) remembers up to 64 files per window and restores your cursor and scroll position when reopening a closed file.

Unsaved tabs show a dot in the close button; hover or focus the button with the keyboard to reveal the close icon without shifting neighboring tabs. In "Files", scroll horizontally with a touchpad, `Shift`+wheel, or the bottom scrollbar to read long filenames; refreshing the file tree preserves your scroll position. In document views, pan in both directions with a touchpad or scroll horizontally with `Shift`+wheel. Soft wrap aligns wrapped lines at the left edge, and thin overlay scrollbars expand when the pointer moves near them.

Each editor pane retains its own Find query, replacement string, and search options. Project Search opens in the left sidebar by default and follows the panel if you move it to another dock. To limit a search to one folder, right-click a folder or file in Files and choose "Search in Directory"; clear the folder pill above the query to search the entire workspace again, or expand the filter row to add include and exclude globs.

To keep a set of search results while running another query, press `Cmd+Enter` on macOS or `Ctrl+Enter` on Linux and Windows in Search, or choose "Edit → Open Search Results in Editor Tab". Matches open in a read-only tab that stays available until you close the tab or window; use the arrow keys to select a match, press `Enter` to jump to it, and use Back to return. Project Search caps results at 5,000 matches and notifies you when results are truncated. If a file has changed since the search ran, jumping to an outdated match moves to the recorded line and displays a warning.

Choose "Edit → Find TODO and FIXME" to search the current scope (including unsaved edits) for uppercase `TODO` and `FIXME` markers; this preset requires PCRE2, and editing the query restores your previous search options. For literal replacements in Find or Project Search, enable Preserve Case to match lowercase, capitalized, and uppercase words (`red`, `Red`, and `RED` become `blue`, `Blue`, and `BLUE`); mixed-case and non-ASCII matches use the replacement verbatim.

In the Selection menu, "Sort Lines Ascending", "Sort Lines Descending", and "Remove Duplicate Lines" act on your selection—or on the entire file when nothing is selected—in a single undo step. Sorting compares lines by UTF-8 byte order, and removing duplicates retains the first occurrence. Choose "Copy File Location" from a tab's context menu to copy `path:line` or `path:first-last`, or right-click an item in Problems for "Copy Message" or "Copy Location" (`path:line:column`).

Typing either character of `()`, `[]`, `{}`, `<>`, single or double quotes, or backticks wraps selected text. Selections stay inside the added pair so you can wrap again, and Undo removes one layer across all cursors.

Pressing `Enter` preserves indentation and adds one level after an opening bracket, after `:` in Python and YAML, or after block openers such as `then` and `do` in shell scripts and Lua. It automatically dedents after `return`, `pass`, `break`, `continue`, and `raise` in Python or `;;` in shell scripts, and dedents closing or continuation keywords such as `else:`, `fi`, and `end` as you type them. Pressing `Enter` between matching brackets moves the closing bracket onto its own line. "Editor: Newline Below", "Editor: Newline Above", and `o` and `O` in Vim mode follow the same rules.

When saving an untitled file, relative paths resolve against the project shown in "Save As" (the active project when the tab was created, or the launch directory when no project is open), while absolute paths save anywhere. Save All saves every modified file across open tabs, prompts for untitled files, and runs format-on-save when a language server is attached; canceling stops any remaining saves.

Clean files reload automatically when modified on disk. When an open file has unsaved edits, `wsap_editor` preserves your changes and pauses autosave for that tab; use "Save As" to keep both versions or "Save" to review the overwrite prompt.

## Git history, diffs, and blame

| Shortcut (macOS / Linux and Windows) | Action |
|---|---|
| `Ctrl+Shift+G` | Focus the Git panel |
| `Cmd+1` and `Cmd+2` / `Ctrl+1` and `Ctrl+2` | Switch between Changes and History while Git has focus |
| `Down` (in the commit message) | Move into the list of changed files |
| `Space` (in Changes) | Stage or unstage the selected file |
| `Enter` (in Changes or History) | Open the selected diff or commit |
| `Cmd+Option+C` / `Ctrl+Alt+C` (in Changes) | Copy the selected file path |
| `Cmd+'` / `Ctrl+'` | Toggle the inline diff at the cursor |
| `Cmd+"` / `Ctrl+"` | Toggle all inline diffs in the file |
| `Cmd+click` / `Ctrl+click` | Open the source file at the clicked diff line |

In Changes, use the branch button to switch branches and the menu beside Commit for additional Git actions; switching to History preserves your draft commit message. Select a file with `Up` and `Down`, press `Enter` to open its diff, or press `Alt+Enter` on Linux and Windows to open the file itself. Choose Unified or Split to set the layout for new diff tabs. Inside a diff tab, use the toolbar arrows to step between changes, use the hunk or file buttons to stage, unstage, or discard a hunk or the whole file, and click any collapsed gap to expand unchanged lines. Diff tabs stay synchronized with edits, commits, and external file changes and support Find, copy, and Vim motions.

In the branch picker, click **Filter** or press `Ctrl+K` (`Cmd+K` on macOS) to choose All,
Local, or Remote. Press `Escape` to return to the same query without changing the filter.
`Ctrl+Shift+I` (`Cmd+Shift+I` on macOS) cycles the filter directly.

**Git: Trash Untracked Files** and **Git: Restore Tracked Files** open a review of the affected
paths. Select a file to inspect its diff. Press `Escape` to cancel. Trash moves the listed
files to the system Trash or Recycle Bin. Restore replaces unstaged changes with the staged
contents. The editor checks the list again before applying either command.

To stage only part of a file, place the cursor on a changed line or select a range in an unstaged diff and choose "Stage Lines" (or "Git: Stage Range" in the command palette); open the staged diff and choose "Unstage Lines" ("Git: Unstage Range") to unstage selected lines without modifying the file on disk. In Split view, selecting a side-by-side modified row stages the replacement, while selecting an added or removed row stages only that addition or deletion. In Unified view, select `-` lines to stage deletions, `+` lines to stage additions, or both for a replacement. Context lines, headers, and missing-newline notices are ignored, and a selection ending at column 1 of the next line stops on the previous line. If the file or index changes externally, the diff refreshes so you can verify your selection before retrying.

Git History loads up to 200 recent commits and filters them by commit ID, author, subject, or message body. Navigate with `Up` and `Down`, press `Enter` to open a commit in a read-only tab showing its message and changed files (files larger than 8 MiB show a size notice instead of a diff), or choose "Copy Commit ID" to copy the full hash. Click the arrow beside a file to collapse its diff, and open the commit graph from the History toolbar. History and the graph show added and removed line counts (hover a truncated count in a narrow pane to see the full numbers) and compare merge commits against their first parent. "Show File History" follows renames along first-parent history, and "Open Line Commit" jumps from an attributed line in the editor directly to its commit.

Click the colored change bar in the gutter—or press `Cmd+'` / `Ctrl+'`—to preview unstaged changes inline with removed lines above and changed words highlighted; click the bar again to hide it. Open inline diffs update live as you edit.

Inline Git blame supports files up to 20,000 lines, stays attached to unchanged lines during edits, and hides attribution on new or modified lines until they are committed. Undoing an edit restores the original attribution, and larger files update blame in the background after you pause typing.

## Splits, docks, and sessions

| Shortcut (macOS / Linux and Windows) | Action |
|---|---|
| `Ctrl+Alt+PageUp` and `Ctrl+Alt+PageDown` | Move the active tab to the previous or next editor split |
| `Cmd+J` / `Ctrl+J` | Focus the selected bottom panel, or return to the active editor pane |
| `Ctrl+Tab`, `Ctrl+Shift+Tab` | Open the tab switcher in the editor or cycle tabs in a dock or terminal |
| `Cmd+Shift+[` and `Cmd+Shift+]` / `Ctrl+PageUp` and `Ctrl+PageDown` | Switch directly to the previous or next tab |
| `Escape` (while dragging) | Restore starting split size or cancel dock snapping |
| `Ctrl` (while dragging) | Suppress dock edge snapping |

On macOS, "File", "Edit", "Selection", "View", "Go", "Debug", "Terminal", and "Help" appear in the system menu bar, while the application and "Window" menus retain their macOS commands.

Closing or moving the last tab removes the split. When all tabs close, the workspace stays empty if a folder is open or shows "Welcome" otherwise. Drag a divider to resize a split or dock, or drag the bottom panel divider upward to expand the bottom panel to full workspace height. Splits preserve their proportions across window resizes and display scale changes.

In the tab switcher, type part of a filename and press `Enter` to open the selected tab. Enable [Zed Shortcuts](vim-and-shortcuts.md#zed-shortcuts-preset) to cycle editor tabs directly with `Ctrl+Tab` and `Ctrl+Shift+Tab`. These shortcuts always cycle within the focused dock or terminal. Switching terminal sessions restores the selected split.

To float a tool or dock group, drag a tool tab out of the editor, drag the grip to move its whole group, double-click the tab or grip to toggle floating and docked states, or run commands such as "Float Search" and "Float Bottom Dock" in the command palette. To dock a floating window, drag the window to a highlighted edge guide on the left, right, top, or bottom, or drop the window onto a tab strip to join that group. Closing a floating window returns its tabs to the editor. On systems without global desktop coordinates, dock through double-click or a command such as "Dock Search".

Session restore preserves dock groups, active tabs, window sizes, available desktop positions, split layout, pinned tabs, selections, and scroll positions. The layout skips missing files, untitled documents, and running shells. Run "Reset Dock Layout" in the command palette to restore default dock groups and sizes without closing open documents.

### Recover unsaved edits

After an unexpected exit, start the editor without arguments to reopen unsaved text, including untitled tabs. Starting with file or folder arguments limits recovery to those files and folders. The editor leaves drafts open in another window alone.

| Situation | What happens |
|---|---|
| Original file still matches | The tab reopens with your edits. Review them and save explicitly to resume autosave. |
| File changed or disappeared | The editor opens a separate recovered copy. Choose Save As to keep it. |
| Last record was incomplete | The editor recovers through the last complete edit and shows a warning. |
| The editor exited while it was copying a large original | The editor can still replay edits if the disk file matches. Otherwise it keeps the draft files and reports incomplete recovery. |
| Save, undo to the saved version, or confirm Don’t Save | The editor removes that draft. Cancel keeps the draft. |

Drafts contain unencrypted text in the `recovery` directory beside `session.json`. A large draft may also have a matching `.base` file. Keep the pair together. Set `WSAP_NO_SESSION=1` before launch to disable saving and restoring drafts and layout. Recovery covers an editor crash. A power failure can still lose recent writes.

## Record and inspect frame timings

Try the [timing demo](../demos/timing/README.md) to inspect a recorded click and a delayed callback before recording your own session.

Choose **Help → Start Performance Recording** or run `Dev: Start Performance Recording` in the command palette. The **REC** button appears in the status bar. The performance overlay can stay off.

Reproduce the delay, including any pauses between actions. The editor keeps the latest 65,536 timing events in memory. It records input, frame, rendering, and presentation timestamps without capturing screenshots, typed text, or document paths.

Click **REC** or choose **Help → Stop and Save Performance Recording**. Recording stops before the path prompt opens. Press `Enter` to accept the suggested `.wui.json` file in your home directory, or enter a new path. Relative paths start in your home directory. The editor preserves existing files.

If you press `Escape` or the save fails, click **Save trace** in the status bar to retry. In narrow windows, the status bar shows Stop and Save icons in place of **REC** and **Save trace**. To delete the samples, choose **Help → Discard Performance Recording** and confirm. The editor asks about unsaved recordings before quitting.

Open `viewer.html` in a browser and drop the JSON file onto the page. The viewer reads the file locally and works offline. You can share the HTML file and the recording together. The recording also opens in tools that support Chrome Trace Event JSON, including Perfetto.

| Installation | Viewer location |
|---|---|
| Linux | `share/wsap_editor/session/viewer.html` under the installation prefix |
| Windows or macOS portable archive | `viewer.html` alongside `README.txt` |
| Source checkout after setup | [`subprojects/wui_tk/tools/session/viewer.html`](https://github.com/wenekar/wui_tk/blob/main/tools/session/viewer.html) |

Press `Space` to play or pause, or use the arrow keys to step through events. Select **Longest stall** or a percentile to inspect a sample. Press `F` to zoom to its frame. Search for a frame number such as `#10` or a reason such as `Waiting for compositor`.

| Observation | Interpretation |
|---|---|
| `No redraw requested` | The input changed no visible content. Hovering without requesting a redraw leaves the next click's timing independent of the pause. |
| Long `Input dispatch` or `I/O poll` | The UI was processing an event or polling for work. Compare elapsed time with the UI thread's CPU time when available. |
| `Timer overdue` | A scheduled callback started late. It can overlap the work that delayed it. |
| Long `Redraw wait` | Inspect the planned start, actual frame start, and any deferrals. The renderer may have started on schedule after waiting for a refresh. |
| Long `Frame work` | Inspect the render calls. The difference between elapsed and CPU time can include blocking and time waiting to run. |
| Long `Display wait` | The presentation timestamp came more than two refresh intervals after submission. The feedback delivery marker can arrive even later. |

The overlay and timeline measure input from the first dispatched event that requested a redraw for that frame. The measurement excludes device polling and time before dispatch. `input->present` ends at submission. `input->screen` uses the corresponding presentation timestamp. The overlay marks estimates with `~` and missing samples with `n/a`. The viewer groups estimates separately. The frame gap measures time between frames and can include ordinary idle time.

## Terminals

| Shortcut (macOS, with Terminal focused) | Action |
|---|---|
| `Cmd+J` | Open or focus the bottom panel |
| `Cmd+N` | Add a terminal session in the same dock, floating window, or editor pane |
| `Cmd+D` | Split the focused terminal |
| `Cmd+W` | Close the focused terminal split or tab |
| `Cmd+Shift+W` | Reattach a floating terminal group |
| `Cmd+Shift+T` | Start a fresh shell in the last closed terminal directory |
| `Cmd+1` through `Cmd+9` | Select a terminal tab directly |
| `Cmd+F` | Search the focused terminal scrollback |
| `Cmd+G`, `Cmd+Shift+G` | Move to the next or previous search match |
| `Cmd+A` | Select the search query while Find is open |
| `Escape` | Return input from Find to the shell |

Reopening a terminal starts a fresh shell in the last closed terminal directory if that directory still exists, without replaying prior commands. Editor tabs maintain a separate history of closed tabs.

Click an HTTP or HTTPS link in terminal output to open the system browser, or click a file reference such as `src/main.c:42:7` or `main.py#L12` to open that location in the editor. Relative paths check the terminal working directory before project roots. Drag to select terminal text, or press and hold `Shift` while dragging to select text in applications that enable mouse reporting.

## Running and debugging Python

Open a saved Python file and click Run or Debug beside the breadcrumbs. The first run asks whether to trust the project folder, which also permits project tasks and debug configurations. Before starting, `wsap_editor` saves changes to the active file and stops if the file has a disk conflict.

| Command | Action |
|---|---|
| "Python → Select Interpreter" | Choose a Python environment for the active project root (each root keeps its own setting) |
| "Python → Run File" | Run the current script from its project root in a dedicated terminal (reuses the terminal after exit) |
| "Python → Debug File" | Launch the current script with [debugpy](https://github.com/microsoft/debugpy) installed in the selected environment |
| "Editor → Edit Breakpoint Condition" | Pause on the current line only when an expression evaluates to true (clear to pause unconditionally) |

Press `F9` to toggle a breakpoint before launch, or `Shift+F9` to add a log message. While paused, select any stack frame to inspect its source, locals, and watch expressions, expand variables to inspect their children, and evaluate expressions in the debug console.

| Shortcut while paused (Linux and Windows) | Action |
|---|---|
| `F5` | Continue |
| `F10` | Step over |
| `F11` | Step into |
| `Shift+F11` | Step out |
| `Shift+F5` | Stop |

### Run pytest from the editor

Install [pytest](https://docs.pytest.org/en/stable/how-to/usage.html) in the selected Python environment. Add [debugpy](https://github.com/microsoft/debugpy) to use breakpoints.

Press `F1` and choose "Python: Show Tests". The first time you open the Tests panel in a trusted project, pytest collects cases from disk using the project's settings, including `testpaths`. For a standalone Python file, collection covers that file. Pytest imports test modules and plugins without running the test functions. In an untrusted folder, choose "Discover Tests" to review the trust prompt first.

To debug a parameterized test, set a breakpoint in the test body. Place the cursor on the function or its decorator and choose "Python: Debug Test at Cursor". A single case starts immediately. If pytest finds several cases, the panel lists each combination with its pytest ID and parameter values.

```python
import pytest


@pytest.mark.parametrize("currency,scale", [
    pytest.param("EUR", 100, id="euros"),
    pytest.param("JPY", 1, id="yen"),
])
def test_scale(currency, scale):
    assert scale == {"EUR": 100, "JPY": 1}[currency]
```

Type `currency=JPY scale=1` in the filter and press `Shift+Enter` to debug just the yen case. You can also search for part of a file name, test name, ID, or parameter value. Each `name=value` term matches a complete displayed value, so `scale=1` excludes `scale=100`. Use quotes for spaces, as in `city="New York"`. The filter ignores ASCII case.

| Select the yen case | Check the values at the breakpoint |
|---|---|
| [![The Tests panel shows one match for currency=JPY scale=1](screenshots/pytest-filter.png)](screenshots/pytest-filter.png) | [![The debugger pauses in test_scale with currency set to JPY and scale set to 1](screenshots/pytest-breakpoint.png)](screenshots/pytest-breakpoint.png) |

| In the test filter | Action |
|---|---|
| `Up` or `Down` | Select a matching case and inspect its inputs or failure |
| `Enter` | Open the selected case at its source line |
| `Ctrl+Enter` (`Cmd+Enter` on macOS) or the play button | Run the selected case and keep the other results |
| `Shift+Enter` or the bug button | Debug the selected case and show its output in the Console panel |
| `Escape` | Clear the filter |

Run and Debug save the selected case's source file first. If the ID is missing or ambiguous, or the displayed inputs changed, the editor asks you to discover tests again. The panel abbreviates long values and shows type names for custom objects. For parameterized fixtures, the preview shows the input to the fixture. Inspect the debugger's variables to see the value the fixture returned.

| Command | Action |
|---|---|
| "Python: Discover Tests" | Refresh the list from saved files in the active project or standalone file |
| "Python: Run Tests in File" | Run all tests in the active file. The flask button beside the breadcrumbs does the same. |
| "Python: Run Test at Cursor" | Run every case of the function or method at the cursor |
| "Python: Rerun Failed Tests" | Retry failures in their original project. After a collection error, repeat project discovery or rerun the original file. |
| "Python: Stop Tests" | Stop collection or a test run and keep the results received so far |

### Python console

Open a Python file and press `Alt+Shift+E` to run the current selection or line—including unsaved edits—in the Python console, so you can define a function and call it within the same session. Choose "Python → Show Console" to open an interactive session without sending code from the editor.

| Control | Action |
|---|---|
| `Enter` | Run a command or reply to `input()` (replies are omitted from history) |
| `Up` and `Down` | Cycle single-line command history and return to the current draft |
| `Ctrl+C` (in input) | Copy selected text, or interrupt the running command when nothing is selected |
| Header left and right arrows | Switch between project and interpreter sessions (each keeps its own variables and history) |
| Clear Output | Clear visible output while keeping session variables |
| Close Console | Stop the interpreter and close the session |

Console sessions require project trust and are not restored after closing the project or quitting the editor. Each window supports up to eight sessions, with limits of 4 MiB per selection, 32 single-line history entries, and 1,024 output rows or 1 MiB of scrollback per session.

### Start a program or test in the debugger

Choose "Debug → Choose Program or Test..." to discover runnable programs and tests across your open project folders, with targets for the active file listed first.

| Project | Discovered targets | Debugger |
|---|---|---|
| Python | Pytest tests (at the cursor, current file, or whole suite), Django, FastAPI with auto-reload, Flask, and the active script or module | `debugpy` in the selected environment |
| JavaScript and TypeScript | Vitest, Jest, Mocha, Playwright, and `node:test` tests (at the cursor or current file), the active file with Node.js, tsx, ts-node, or Deno, `package.json` scripts, and the page of a web dev server in Chrome | [js-debug](https://github.com/microsoft/vscode-js-debug) with Node.js |
| Rust | Cargo binaries | `lldb-dap` or GDB 14 or newer |
| C and C++ | Executables in configured Meson, CMake, and Make build directories | `lldb-dap` or GDB 14 or newer |
| Go | Active package, package tests, test at the cursor, and other main packages | [Delve](https://github.com/go-delve/delve) |
| Zig and Swift | Build output executables | `lldb-dap` or GDB 14 or newer |

Press `Enter` to launch a target: `wsap_editor` saves the active file, runs any build step in a terminal, and attaches the debugger once the build succeeds (keeping the terminal open if the build fails). The first launch asks whether to trust the project folder. "Debug → Stop" cancels an active build, and "Debug → Restart" rebuilds and relaunches.

Press `Cmd+Enter` on macOS or `Ctrl+Enter` on Linux and Windows to save a suggested target into `debug.json` so you can customize its arguments or environment, or to jump directly to an entry that is already configured. Press `F4` to launch the first configuration in `debug.json` (or debug the active Python file, or open the picker if no configuration exists). Use the "Attach" tab to attach to a running process by PID; stopping an attached session detaches without terminating the process.

JavaScript and TypeScript need Node.js. The first launch downloads js-debug (1.3 MB) from GitHub into `~/.local/share/wsap_editor/debug_adapters` and verifies its checksum. Start a web dev server before you open its page in Chrome. Chrome keeps a separate profile for each project, so logins survive a restart. The "Attach" tab also works for a Node.js process that was started without a debugger. js-debug does not support Bun.

### Debug configurations

`wsap_editor` reads `.wsap/debug.json` or `.zed/debug.json` in the project root and uses the [Zed debug configuration format](https://zed.dev/docs/debugger). This example configures a Django development server, a compiled Rust binary, and a website in Chrome:

```json
[
    {
        "label": "Django",
        "adapter": "Debugpy",
        "request": "launch",
        "program": "$ZED_WORKTREE_ROOT/manage.py",
        "args": ["runserver"],
        "django": true,
        "env": { "DJANGO_SETTINGS_MODULE": "mysite.settings.dev" }
    },
    {
        "label": "Server",
        "adapter": "CodeLLDB",
        "request": "launch",
        "build": { "command": "cargo", "args": ["build", "--bin", "server"] },
        "program": "$ZED_WORKTREE_ROOT/target/debug/server"
    },
    {
        "label": "Website",
        "adapter": "JavaScript",
        "type": "pwa-chrome",
        "request": "launch",
        "url": "http://localhost:5173"
    }
]
```

Save edited files first, including `debug.json`, which `wsap_editor` reloads on every launch.

| Key | Behavior |
|---|---|
| `adapter` | `Debugpy`, `CodeLLDB` (uses `lldb-dap`), `GDB`, `Delve`, `JavaScript` (uses js-debug), or a custom debug adapter executable |
| `adapterArgs` | Arguments passed to the custom `adapter` executable |
| `build` | Pre-launch build step: a `{ "command", "args" }` object or a task label from `.zed/tasks.json` |
| `cwd` | Working directory (defaults to the project root) |
| `env` | Environment variable overrides merged with the editor environment (`null` removes a variable) |

All other keys (such as `module` and `justMyCode` for `debugpy`) pass directly to the debug adapter. String fields expand `$ZED_WORKTREE_ROOT`, `$ZED_FILE`, `$ZED_RELATIVE_FILE`, `$ZED_FILENAME`, `$ZED_STEM`, `$ZED_DIRNAME`, and `$ZED_RELATIVE_DIR`.

For `JavaScript`, set `type` to `pwa-node` (default), `pwa-chrome`, or `pwa-msedge`. Set `program` to `npm`, `npx`, `pnpm`, or `yarn` and `args` to `["run", "dev"]` to debug a script.

For Python, JavaScript, and TypeScript, the debugger attaches automatically to child processes with the same breakpoints, so auto-reloading servers such as Django stay attached across reloads. When multiple processes pause on breakpoints, continuing the current process moves focus to the next paused process.

## Code intelligence and previews

Markdown, SVG, and CSV previews follow unsaved edits from the source tab and move with the tab when saved under a new name. In image previews, pan with a touchpad or by dragging, and zoom with the scroll wheel or by holding `Ctrl` or `Cmd` while scrolling vertically on a touchpad.

With a language server that supports call hierarchy, run "Call Hierarchy → Show Incoming Calls" and switch direction to inspect callees. Hover a symbol or call for its path, line, column, and nearby code (open documents include unsaved edits), and click to jump to the marked line. Run Find All References (`gA` or `grr` in Vim mode) to list symbol references sorted by file, line, and column in a picker without moving the cursor until you select a match; previews reflect unsaved edits, and pressing `Escape` closes the picker without moving the cursor.

Press `F2` on a symbol, enter the new name, and press `Enter`. Single-file renames apply immediately in one undo step. Multi-file renames open "Review Rename" so you can inspect affected files with the arrow keys, switch between Unified and Split diffs, expand unchanged lines, or press `Escape` to cancel. Applying a rename opens closed target files in background tabs with one undo step per file; use Save All to write them to disk. Before making any edits, `wsap_editor` checks that no target file changed externally or conflicts with an open tab, canceling the entire rename if any check fails. Multi-file rename covers text edits inside the current file and open project folders, up to 256 files and 128 MiB of combined original and updated text.

Click the gutter lightbulb—or press `Cmd+.` on macOS or `Ctrl+.` on Linux and Windows—to open code actions and preview the lines each action adds or removes. Extract refactorings appear automatically when the language server provides them. Press `Enter` to apply the selected action; code actions can also modify unopened files.

Configure language servers through "Settings → Language & Tools → Language Servers" or the status bar server entry ([language servers](language-servers.md)). Install local snippet archives through "Extensions & Tooling → Install VSIX..." and insert snippets via "Snippets: Insert Snippet..." in the command palette ([local VSIX snippet support](vsix.md)).

## Fonts, themes, icons, and keymaps

| Setting or file | Default, range, or path |
|---|---|
| UI font size | 16 px (8–36 px or 6–27 pt) |
| Buffer font size | 15 px (8–48 px or 6–36 pt) |
| Terminal font size | 14 px (8–48 px or 6–36 pt) |
| Font hinting (`font_hinting`) | `auto` (`auto`, `none`, `slight`, or `full`) |
| Font antialiasing (`font_antialiasing`) | `auto` (`auto`, `none`, `grayscale`, `rgb`, `bgr`, `vrgb`, or `vbgr`) |
| VSync | Enabled (synchronizes frames with the display refresh rate) |
| Settings file | `$XDG_CONFIG_HOME/wsap_editor/settings.json` (defaults to `~/.config/wsap_editor/settings.json`) |
| User keymap file | `$XDG_CONFIG_HOME/wsap_editor/keymap.json` (defaults to `~/.config/wsap_editor/keymap.json`) |

In "Settings → Appearance → Fonts", click a size to edit it or a font name to search installed families. Press `Tab` from the search field to edit the size. The arrow keys move up and down the family list. Each family shows a sample at the draft size.

Choose `px` (logical pixels) or `pt` (points) separately for each font. Switching units keeps the text the same size. For example, `10 px` becomes `7.5 pt`. Type `10 pt` to change the size to ten points. A bare number uses the selected unit. The `+` and `−` buttons and zoom shortcuts step in that unit. Reset restores the default size and keeps the unit.

The editor converts points at 96 logical pixels per inch, then multiplies the logical size by the window's display scale. When the result falls between device pixels, the picker compares your size with the nearest whole device pixel size in range. Both samples use the same magnification. Each grid square represents one source pixel. Alignment applies to the font's em size. Individual strokes can still have antialiased edges.

| Entry | Display scale | Device pixels | Suggested size | Device pixels after alignment |
|---|---:|---:|---:|---:|
| 10 pt | 100% | 13⅓ | 9.75 pt | 13 |
| 10 pt | 150% | 20 | Already aligned | 20 |
| 10 pt | 200% | 26⅔ | 10.125 pt | 27 |
| 10.25 px | 100% | 10.25 | 10 px | 10 |
| 10.25 px | 125% | 12.8125 | 10.4 px | 13 |
| 10.25 px | 200% | 20.5 | 10.5 px | 21 |

At an exact half pixel, the picker suggests the larger size when both choices fit. Click the suggestion or press `Tab` and `Enter` from the size field to try it. The picker keeps your original size unless you select the suggestion. The terminal uses whole points for its cell grid, so cell spacing can differ from the sample.

Click "Apply", press `Enter` in either field, or click a family to apply the family, size, and unit together. Press `Escape` or click "Cancel" to discard the draft. Click "Save Settings" to keep changes across launches.

In `settings.json`, numeric sizes keep their original meaning in logical pixels. The editor also accepts strings with a unit, such as `"10 pt"` and `"10.25 px"`. It saves pixel sizes as numbers and point sizes as strings. Named profiles keep the UI and buffer units.

"Font Hinting" aligns the strokes of all text in the interface, editors, and terminals to the pixel grid. A change takes effect immediately.

| Style | Linux and Windows | macOS |
|---|---|---|
| Auto | Follows Fontconfig on Linux and acts as Slight on Windows. Small Noto Sans and Noto Sans Mono text always gets light vertical hinting | Acts as Slight |
| None | Keeps the original outlines | Keeps the original outlines |
| Slight | Aligns strokes vertically only | Aligns strokes vertically only |
| Full | Applies the hinting instructions in the font | Aligns strokes vertically and horizontally, which looks sharper |

On macOS, hinting applies only to displays without Retina scaling.

"Font Antialiasing" smooths the edges of the same text. A change also takes effect immediately.

| Mode | Linux and Windows | macOS |
|---|---|---|
| Auto | Follows Fontconfig on Linux and the font smoothing setting on Windows | Smooths edges in gray |
| None | Draws each pixel fully on or off | Draws each pixel fully on or off |
| Grayscale | Smooths edges in gray | Acts as Auto |
| RGB, BGR, VRGB, VBGR | Smooths edges with the subpixels of an LCD in that order. VRGB and VBGR are for vertical subpixels and are available only in `settings.json` | Acts as Auto |

To change VSync, toggle "Settings → Appearance → VSync", save settings, and relaunch, or override per launch with `--vsync` and `--no-vsync`.

Each Settings tab preserves its category and scroll position. You can also save with `Cmd+S` on macOS or `Ctrl+S` on Linux and Windows. Removing a key from `settings.json` restores its default on reload. Edit `$XDG_CONFIG_HOME/wsap_editor/keymap.json` or use the Keymap tab to customize keyboard shortcuts.

Install color themes through "Theme Selector → Search Themes on Web..." or "Search Themes on Web..." in the command palette ([color theme downloads](themes.md)). Change file and directory icons through "Settings → Appearance → Icon Pack", or return to "Codicons (built-in)". UI controls retain the bundled [Microsoft Codicons](../assets/icons/NOTICE.md) and follow the active color theme.

`settings.json` and `keymap.json` reload automatically when modified on disk. If a file cannot be parsed, `wsap_editor` preserves the last working configuration. The Settings and Keymap tabs do not overwrite unsaved JSON edits or external changes; resolve conflicts in the JSON tab before saving from the controls.
