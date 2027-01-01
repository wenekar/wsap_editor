ui_src = files(
    'app.c',
    'buffer_search.c',
    'chrome.c',
    'debug.c',
    'diff_view.c',
    'dispatch.c',
    'dnd.c',
    'docking/docking.c',
    'editor/view.c',
    'editor/vim.c',
    'font/picker.c',
    'git/blame.c',
    'git/discard.c',
    'git/history.c',
    'icons/icons.c',
    'inline_changes.c',
    'lsp/edits.c',
    'modals.c',
    'mono.c',
    'panels.c',
    'preview/call.c',
    'preview/change.c',
    'python/console.c',
    'python/python.c',
    'recording/controls.c',
    'recovery.c',
    'review.c',
    'scrollbar.c',
    'symbol_picker.c',
    'terminal/links.c',
    'terminal/view.c',
    'theme/catalog.c',
    'theme/import.c',
    'theme/library.c',
    'theme/theme.c',
    'viewer_widgets.c',
    'workspace.c',
)

if system == 'darwin'
    ui_src += files('menu/macos.m', 'docking/macos.m')
endif

if use_appkit_icons
    ui_src += files('icons/macos.m')
endif

editor_css_header = custom_target(
    'wsap-editor-editor-css',
    input: files('../../assets/ui/editor.css'),
    output: 'editor_css.h',
    command: embed_text + ['WSAP_IDE_CSS_RULES', '@INPUT@', '@OUTPUT@'],
)

codicon_header = custom_target(
    'wsap-editor-codicons',
    input: codicon_files,
    output: 'codicons.h',
    command: [wui_tk_sub.get_variable('python'), files('../../tools/embed_icons.py'), '@OUTPUT@', '@INPUT@'],
)

ui_lib = static_library(
    'wsap-editor-ui',
    ui_src + [editor_css_header, codicon_header],
    include_directories: inc,
    dependencies: ui_deps,
    link_with: [editor_lib, ide_lib, terminal_lib],
)
