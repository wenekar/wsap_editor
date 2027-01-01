ide_src = files(
    'actions.c',
    'checker.c',
    'config_file.c',
    'debug/config.c',
    'debug/dap.c',
    'debug/js.c',
    'diff.c',
    'font_size.c',
    'git.c',
    'icon_pack.c',
    'keymap.c',
    'lsp/config.c',
    'lsp/lsp.c',
    'problems.c',
    'process/framing.c',
    'process/subprocess.c',
    'project.c',
    'python/kernel.c',
    'python/pytest.c',
    'python/python.c',
    'rich_text.c',
    'search.c',
    'settings.c',
    'snippets.c',
    'symbol_index.c',
    'task/launch.c',
    'task/tasks.c',
    'viewers.c',
    'watcher.c',
)

if use_lunasvg
    ide_src += files('svg.cpp')
endif

if system != 'windows'
    ide_src += files('process/posix.c')
endif
if system == 'darwin'
    ide_src += files('login_env.c', '../platform/macos/trash.m')
endif

default_keymap = {
    'darwin': 'default-macos.json',
    'windows': 'default-windows.json',
}.get(system, 'default-linux.json')
keymap_header = custom_target(
    'wsap-editor-default-keymap',
    input: '../../assets/keymaps' / default_keymap,
    output: 'default_keymap.h',
    command: embed_text + ['WSAP_DEFAULT_KEYMAP', '@INPUT@', '@OUTPUT@'],
)

editor_shortcuts_header = custom_target(
    'wsap-editor-shortcuts',
    input: '../../assets/keymaps/editor-shortcuts.json',
    output: 'editor_shortcuts.h',
    command: embed_text + ['WSAP_EDITOR_SHORTCUTS', '@INPUT@', '@OUTPUT@'],
)

kernel_header = custom_target(
    'wsap-editor-python-kernel',
    input: 'python/kernel.py',
    output: 'python_kernel.h',
    command: embed_text + ['WSAP_PYTHON_KERNEL', '@INPUT@', '@OUTPUT@'],
)

pytest_header = custom_target(
    'wsap-editor-pytest-runner',
    input: 'python/pytest_runner.py',
    output: 'pytest_runner.h',
    command: embed_text + ['WSAP_PYTEST_RUNNER', '@INPUT@', '@OUTPUT@'],
)

ide_lib = static_library(
    'wsap-editor-ide',
    ide_src + [keymap_header, editor_shortcuts_header, kernel_header, pytest_header],
    override_options: use_lunasvg ? ['cpp_std=c++17', 'cpp_eh=sc'] : [],
    c_args: ['-DWSAP_DEFAULT_KEYMAP_FILE="' + default_keymap + '"'],
    include_directories: inc,
    dependencies: feature_deps,
    link_with: editor_lib,
)
