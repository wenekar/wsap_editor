python = import('python').find_installation(required: false)
driver = files('menu.py')
if system == 'windows'
    if python.found()
        test('ui_native_popup_test', python,
             args: [driver, wsap_editor_exe], timeout: 60, is_parallel: false)
    endif
    subdir_done()
endif

if python.found()
    test('ui_context_menu_test', python, args: [driver, inline_menu_test, '--inline'], timeout: 60)
else
    test('ui_context_menu_test', inline_menu_test)
endif

wayland = dependency('wayland-client', required: false)
scanner = find_program('wayland-scanner', native: true, required: false)
if python.found() and wayland.found() and scanner.found() and has_cpu_render
    protocol = 'wlr-virtual-pointer-unstable-v1'
    pointer = executable('virtual-pointer', 'virtual_pointer.c',
        custom_target('pointer-header', input: protocol + '.xml',
                      output: protocol + '-client-protocol.h',
                      command: [scanner, 'client-header', '@INPUT@', '@OUTPUT@']),
        custom_target('pointer-code', input: protocol + '.xml',
                      output: protocol + '-protocol.c',
                      command: [scanner, 'private-code', '@INPUT@', '@OUTPUT@']),
        dependencies: wayland)
    test('ui_native_popup_test', python,
         args: [driver, wsap_editor_exe, pointer], timeout: 60)
endif
