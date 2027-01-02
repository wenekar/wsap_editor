project(
    'wsap_editor',
    'c',
    version: '0.3.1',
    license: 'MIT',
    license_files: 'LICENSE',
    meson_version: '>=1.6.0',
    default_options: [
        'c_std=c23,c17',
        'buildtype=release',
        'b_lto=false',
        'b_ndebug=false',
        'warning_level=2',
    ],
)

cc = meson.get_compiler('c')
system = host_machine.system()
if cc.get_argument_syntax() == 'msvc'
    add_project_arguments('/utf-8', '/wd4324', '-D_CRT_SECURE_NO_WARNINGS',
                          '-D_CRT_NONSTDC_NO_WARNINGS', language: 'c')
    if cc.get_id() == 'msvc'
        add_project_arguments('/experimental:c11atomics', language: 'c')
    endif
endif

add_project_arguments(
    cc.get_supported_arguments(
        '-Werror=implicit-function-declaration',
        '-Werror=incompatible-pointer-types',
        '-Werror=return-type',
        '-ffunction-sections',
        '-fdata-sections',
    ),
    language: 'c',
)
if cc.get_argument_syntax() != 'msvc'
    add_project_link_arguments(cc.get_supported_link_arguments('-Wl,--gc-sections'), language: 'c')
endif

asset_defines = []
if system != 'windows'
    asset_defines += ['-DWSAP_EDITOR_DATADIR="' + (get_option('prefix') / get_option('datadir') / 'wsap_editor') + '"']
endif
dev_assets_arg = '-DWSAP_EDITOR_DEV_ASSETS_DIR="' + (meson.project_source_root() / 'assets') + '"'
if get_option('dev_paths')
    asset_defines += [dev_assets_arg]
endif
add_project_arguments(asset_defines, language: 'c')

m_dep = cc.find_library('m', required: false)
dl_dep = cc.find_library('dl', required: system == 'linux')
util_dep = cc.find_library('util', required: false)
thread_dep = dependency('threads')
yyjson_dep = dependency('yyjson')
md4c_dep = dependency('md4c')
archive_dep = dependency('libarchive', required: false)
# Homebrew keeps libarchive out of the default pkg-config search path.
if system == 'darwin' and not archive_dep.found()
    brew = find_program('brew', required: false)
    if brew.found()
        prefix = run_command(brew, '--prefix', 'libarchive', check: false).stdout().strip()
        if prefix != '' and import('fs').is_file(prefix / 'include/archive.h')
            archive_dep = declare_dependency(
                include_directories: include_directories(prefix / 'include'),
                dependencies: cc.find_library('archive', dirs: prefix / 'lib'),
            )
        endif
    endif
endif
pcre2_dep = dependency('libpcre2-8', required: get_option('pcre2'))
git2_dep = dependency('libgit2', required: get_option('git'))
png_dep = dependency('libpng', required: false)
jpeg_dep = dependency('libjpeg', required: false)
webp_dep = dependency('libwebp', required: false)
rsvg_dep = dependency('librsvg-2.0', required: get_option('rsvg'))
cairo_dep = dependency('cairo', required: get_option('rsvg'))

ts_dep = dependency('tree-sitter', required: get_option('tree_sitter'))
ts_c_dep = dependency('tree-sitter-c', required: false)
ts_lua_dep = dependency('tree-sitter-lua', required: false)
ts_md_dep = dependency('tree-sitter-markdown', required: false)
ts_query_dep = dependency('tree-sitter-query', required: false)
ts_vimdoc_dep = dependency('tree-sitter-vimdoc', required: false)

core_deps = [m_dep, dl_dep, thread_dep]
feature_deps = core_deps + [yyjson_dep, md4c_dep]
feature_defines = []
if system == 'darwin'
    feature_deps += [dependency('appleframeworks', modules: ['CoreFoundation', 'CoreServices', 'Foundation'])]
endif

if pcre2_dep.found()
    feature_defines += ['-DWSAP_HAS_PCRE2=1']
    feature_deps += [pcre2_dep]
endif
if archive_dep.found()
    feature_defines += ['-DWSAP_HAS_LIBARCHIVE=1']
    feature_deps += [archive_dep]
endif
if git2_dep.found()
    feature_defines += ['-DWSAP_HAS_LIBGIT2=1']
    feature_deps += [git2_dep]
endif
if ts_dep.found()
    feature_defines += ['-DWSAP_HAS_TREE_SITTER=1']
    if cc.has_function('ts_parser_parse_with_options',
            prefix: '#include <tree_sitter/api.h>', dependencies: ts_dep)
        feature_defines += ['-DWSAP_HAS_TS_PROGRESS=1']
    endif
    feature_deps += [ts_dep]
    if ts_c_dep.found()
        feature_defines += ['-DWSAP_HAS_TS_C=1']
        feature_deps += [ts_c_dep]
    endif
    if ts_lua_dep.found()
        feature_defines += ['-DWSAP_HAS_TS_LUA=1']
        feature_deps += [ts_lua_dep]
    endif
    if ts_md_dep.found()
        feature_defines += ['-DWSAP_HAS_TS_MARKDOWN=1']
        feature_deps += [ts_md_dep]
    endif
    if ts_query_dep.found()
        feature_defines += ['-DWSAP_HAS_TS_QUERY=1']
        feature_deps += [ts_query_dep]
    endif
    if ts_vimdoc_dep.found()
        feature_defines += ['-DWSAP_HAS_TS_VIMDOC=1']
        feature_deps += [ts_vimdoc_dep]
    endif
endif
if png_dep.found()
    feature_defines += ['-DWSAP_HAS_LIBPNG=1']
    feature_deps += [png_dep]
endif
if jpeg_dep.found()
    feature_defines += ['-DWSAP_HAS_LIBJPEG=1']
    feature_deps += [jpeg_dep]
endif
if webp_dep.found()
    feature_defines += ['-DWSAP_HAS_LIBWEBP=1']
    feature_deps += [webp_dep]
endif
has_rsvg = rsvg_dep.found() and cairo_dep.found()
use_lunasvg = system == 'windows' and not has_rsvg
if use_lunasvg
    add_languages('cpp', native: false)
    feature_defines += ['-DWSAP_HAS_LUNASVG=1']
    feature_deps += [dependency('lunasvg', static: true), dependency('plutovg', static: true)]
endif
use_appkit_icons = system == 'darwin' and not has_rsvg
if has_rsvg
    feature_defines += ['-DWSAP_HAS_RSVG=1']
    feature_deps += [rsvg_dep, cairo_dep]
endif
add_project_arguments(feature_defines, language: 'c')
if system == 'windows'
    add_project_arguments('-DWIN32_LEAN_AND_MEAN', '-DNOMINMAX', '-D_WIN32_WINNT=0x0A00',
                          '-DUNICODE', '-D_UNICODE', '-DPATH_MAX=4096', language: 'c')
    manifest = meson.current_source_dir() / 'assets/windows/wsap_editor.manifest'
    add_project_link_arguments('/MANIFEST:EMBED', '/MANIFESTINPUT:' + manifest,
                               language: use_lunasvg ? ['c', 'cpp'] : ['c'])
    subdir('src/platform/win32')
    core_deps += [win32_dep]
    feature_deps += [win32_dep]
endif

# wui_tk declares the same enabled_renderers option with yield: true, so the
# toolkit inherits this project's value and follows reconfiguration.
wui_tk_options = [
    'tests=false',
    'host_sdl3=disabled',
    'host_yasl=enabled',
    'json=enabled',
    'accessibility=disabled',
    'cell_grid=enabled',
    'yasl:default_library=static',
    'yasl:install=false',
    'yasl:tests=false',
    'yasl:examples=false',
]
wui_tk_sub = subproject('wui_tk', version: '>=0.1.0', default_options: wui_tk_options)
if wui_tk_sub.get_variable('enabled_renderers', ['']) != get_option('enabled_renderers')
    error('wui_tk enabled_renderers does not match enabled_renderers=' + ','.join(get_option('enabled_renderers')) + '. Refresh the downloaded wui_tk subproject, or remove an explicit conflicting -Dwui_tk:enabled_renderers override.')
endif
wui_tk_base_dep = dependency('wui_tk-base')
wui_tk_scene_dep = dependency('wui_tk-scene')
wui_tk_font_dep = dependency('wui_tk-font')
wui_tk_render_dep = dependency('wui_tk-render')
wui_tk_ui_dep = dependency('wui_tk-ui')
wui_tk_host_yasl_dep = dependency('wui_tk-host-yasl')
yasl_dep = dependency('yasl')

vtcore_options = [
    'default_library=static',
    'tests=false',
]
if system == 'darwin' or not get_option('b_lto')
    # wsap_vtcore enables LTO by default. Keep it aligned when the parent
    # build has b_lto=false (otherwise Clang emits LLVM bitcode into the
    # static archive that a non-LTO linker rejects) and always disable it on
    # macOS where Apple clang bitcode can clash with Homebrew libLTO.
    vtcore_options += ['b_lto=false', 'term:b_lto=false']
endif
vtcore_sub = subproject('wsap_vtcore', default_options: vtcore_options)
vtcore_dep = dependency('wsap_vtcore')

has_cpu_render = wui_tk_sub.get_variable('has_cpu_render')
has_metal = wui_tk_sub.get_variable('has_metal')
has_vulkan = wui_tk_sub.get_variable('has_vulkan')

ui_deps = [
    wui_tk_base_dep,
    wui_tk_scene_dep,
    wui_tk_font_dep,
    wui_tk_render_dep,
    wui_tk_ui_dep,
    wui_tk_host_yasl_dep,
    yasl_dep,
    vtcore_dep,
    util_dep,
] + feature_deps

if system == 'darwin'
    add_languages('objc', native: false)
    ui_deps += [dependency('appleframeworks', modules: ['AppKit', 'CoreGraphics'])]
endif

subdir('assets/icons')
subdir('src')

if not meson.is_subproject()
    sanitizer_common = 'halt_on_error=1:abort_on_error=1:print_summary=1'
    asan_options = sanitizer_common + ':detect_stack_use_after_return=1:strict_string_checks=1:check_initialization_order=1:strict_init_order=1:detect_invalid_pointer_pairs=2'
    if system == 'linux'
        asan_options += ':detect_leaks=1'
    endif
    add_test_setup(
        'asan',
        env: {
            'ASAN_OPTIONS': asan_options,
            'UBSAN_OPTIONS': sanitizer_common + ':print_stacktrace=1',
            'LSAN_OPTIONS': 'report_objects=1',
        },
    )
    tsan_options = sanitizer_common + ':history_size=7:second_deadlock_stack=1'
    add_test_setup(
        'tsan',
        env: {
            'TSAN_OPTIONS': tsan_options,
        },
    )
endif

if get_option('tests')
    subdir('tests')
endif

install_subdir('assets/keymaps', install_dir: get_option('datadir') / 'wsap_editor')
install_data(wui_tk_sub.get_variable('session_viewer'),
             install_dir: get_option('datadir') / 'wsap_editor' / 'session')
install_data('assets/icons/LICENSE', 'assets/icons/NOTICE.md',
             install_dir: get_option('datadir') / 'wsap_editor' / 'icons')
if system == 'linux'
    install_data('assets/wsap_editor.desktop', install_dir: get_option('datadir') / 'applications')
    install_data('assets/wsap_editor.svg',
                 install_dir: get_option('datadir') / 'icons/hicolor/scalable/apps')
endif
if has_vulkan and system == 'linux'
    install_data('assets/70-wsap-editor.conf', install_dir: get_option('datadir') / 'drirc.d')
endif

summary({
    'wui_tk': true,
    'YASL': true,
    'CPU render': has_cpu_render,
    'Metal': has_metal,
    'Vulkan': has_vulkan,
    'wsap_vtcore': true,
    'yyjson': yyjson_dep.found(),
    'md4c': md4c_dep.found(),
    'libarchive': archive_dep.found(),
    'PCRE2': pcre2_dep.found(),
    'libgit2': git2_dep.found(),
    'tree-sitter': ts_dep.found(),
    'libpng': png_dep.found(),
    'libjpeg': jpeg_dep.found(),
    'libwebp': webp_dep.found(),
    'librsvg': has_rsvg,
    'LunaSVG': use_lunasvg,
}, section: 'wsap_editor', bool_yn: true)
