editor_src = files(
    'annotations.c',
    'document.c',
    'edit.c',
    'encoding.c',
    'file.c',
    'journal.c',
    'journal/backup.c',
    'largefile.c',
    'multicursor.c',
    'position.c',
    'syntax.c',
    'text.c',
    'undo.c',
    'vim/vim.c',
    'vim/text.c',
)

editor_deps = core_deps
if ts_dep.found()
    editor_deps += [ts_dep]
    if ts_c_dep.found()
        editor_deps += [ts_c_dep]
    endif
    if ts_lua_dep.found()
        editor_deps += [ts_lua_dep]
    endif
    if ts_md_dep.found()
        editor_deps += [ts_md_dep]
    endif
    if ts_query_dep.found()
        editor_deps += [ts_query_dep]
    endif
    if ts_vimdoc_dep.found()
        editor_deps += [ts_vimdoc_dep]
    endif
endif

editor_lib = static_library(
    'wsap-editor-model',
    editor_src,
    include_directories: inc,
    dependencies: editor_deps,
)
