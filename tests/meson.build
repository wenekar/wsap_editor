fs = import('fs')

test('app_version_test', wsap_editor_exe, args: ['--version'])

# Tests set feature-test macros such as _POSIX_C_SOURCE, which hide Darwin
# extensions like mkdtemp on macOS unless _DARWIN_C_SOURCE is requested.
test_support_args = system == 'darwin' ? ['-D_DARWIN_C_SOURCE'] : []

if system == 'windows'
    test_support_args += ['/FI' + (meson.current_source_dir() / 'win32' / 'clock.h')]
endif

editor_test_src = files(
    'editor/annotations_test.c',
    'editor/array_test.c',
    'editor/document_test.c',
    'editor/edit_test.c',
    'editor/encoding_test.c',
    'editor/file_test.c',
    'editor/journal_test.c',
    'editor/largefile_test.c',
    'editor/multicursor_test.c',
    'editor/position_test.c',
    'editor/syntax_test.c',
    'editor/text_test.c',
    'editor/undo_test.c',
    'editor/vim_test.c',
)

foreach source : editor_test_src
    name = 'editor_' + fs.stem(source)
    test(name, executable(name, source,
                          link_with: editor_lib,
                          include_directories: inc,
                          c_args: test_support_args,
                          dependencies: core_deps))
endforeach

ide_test_src = files(
    'ide/action_coverage_test.c',
    'ide/dap_test.c',
    'ide/debug_config_test.c',
    'ide/diff_test.c',
    'ide/framing_test.c',
    'ide/git_test.c',
    'ide/icon_pack_test.c',
    'ide/js_debug_test.c',
    'ide/keymap_test.c',
    'ide/lsp_test.c',
    'ide/problems_test.c',
    'ide/checker_test.c',
    'ide/project_test.c',
    'ide/python_test.c',
    'ide/kernel_test.c',
    'ide/pytest_test.c',
    'ide/rich_text_test.c',
    'ide/search_test.c',
    'ide/snippets_test.c',
    'ide/subprocess_test.c',
    'ide/symbol_index_test.c',
    'ide/tasks_test.c',
    'ide/viewers_test.c',
    'ide/watcher_test.c',
)
if system == 'darwin'
    ide_test_src += files('ide/login_env_test.c', 'ide/trash_macos_test.m')
endif

foreach source : ide_test_src
    name = 'ide_' + fs.stem(source)
    args = test_support_args
    # Only the coverage test reads the source keymaps for all three platforms.
    if name == 'ide_action_coverage_test' and not get_option('dev_paths')
        args += [dev_assets_arg]
    endif
    test(name, executable(name, source,
                          link_with: [ide_lib, editor_lib],
                          include_directories: inc,
                          c_args: args,
                          dependencies: feature_deps))
endforeach

terminal_test = executable(
    'terminal_test',
    files('terminal/terminal_test.c'),
    link_with: terminal_lib,
    include_directories: inc,
    c_args: test_support_args,
    dependencies: [core_deps, vtcore_dep, util_dep],
)
test('terminal_test', terminal_test)

ui_test_src = files(
    'ui/buffer_search_test.c',
    'ui/chrome_test.c',
    'ui/debug_test.c',
    'ui/diff_view_test.c',
    'ui/dispatch_test.c',
    'ui/dnd_test.c',
    'ui/editor_scale_test.c',
    'ui/lsp_commands_test.c',
    'ui/lsp_settings_test.c',
    'ui/modals_test.c',
    'ui/newline_test.c',
    'ui/navigation_test.c',
    'ui/panels_test.c',
    'ui/panes_test.c',
    'ui/indent_guide_test.c',
    'ui/inline_changes_test.c',
    'ui/popup_test.c',
    'ui/project_search_test.c',
    'ui/python_test.c',
    'ui/python_console_test.c',
    'ui/recording_test.c',
    'ui/recovery_test.c',
    'ui/save_test.c',
    'ui/scrollbar_test.c',
    'ui/settings_test.c',
    'ui/snippet_test.c',
    'ui/tasks_test.c',
    'ui/terminal_input_test.c',
    'ui/terminal_links_test.c',
    'ui/terminal_scale_test.c',
    'ui/theme_test.c',
    'ui/timing_test.c',
    'ui/viewer_scale_test.c',
)

test_wayland = system == 'linux'
if test_wayland and yasl_dep.type_name() == 'internal'
    test_wayland = subproject('yasl').get_variable('has_wayland', true)
endif
if test_wayland
    ui_test_src += files('ui/context_menu_test.c')
endif
if system == 'darwin'
    ui_test_src += files('ui/menu_macos_test.m')
endif
if find_program('ty', required: false).found()
    ui_test_src += files('ui/ty_navigation_test.c')
endif

if has_rsvg or use_appkit_icons or use_lunasvg
    ui_test_src += files('ui/icons_test.c')
endif
if has_cpu_render
    ui_test_src += files('ui/text_alignment_test.c')
endif

foreach source : ui_test_src
    name = 'ui_' + fs.stem(source)
    binary = executable(name, source,
                        link_with: [ui_lib, ide_lib, terminal_lib, editor_lib],
                        include_directories: inc,
                        c_args: test_support_args,
                        dependencies: ui_deps)
    if name == 'ui_context_menu_test'
        inline_menu_test = binary
    else
        test(name, binary)
    endif
endforeach

if test_wayland or system == 'windows'
    subdir('popup')
endif
