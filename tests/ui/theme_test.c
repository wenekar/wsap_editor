#define _XOPEN_SOURCE 700
#ifdef NDEBUG
#undef NDEBUG
#endif

#include "ui/modals.h"
#ifdef __linux__
#include <wui_tk/desktop.h>
#include <yasl/yasl.h>
#endif
#include "ui/theme/catalog.h"
#include "ui/theme/import.h"

#include <assert.h>
#include <time.h>
#include "../test_curl.h"

#ifdef __APPLE__
#include <yasl/yasl.h>

static void test_cocoa_clear(void)
{
    /* A mounted UI without a native window exposes the frame background. */
    assert(yasl_init(NULL) == 0);
    wsap_theme theme = *wsap_theme_at(0);
    theme.bg = wui_tk_rgba(250, 180, 60, 80);
    wsap_ide ide = { .theme = &theme, .window = wui_tk_yasl_window_create(NULL, NULL) };
    assert(ide.window && wui_tk_yasl_ui_mount(ide.window, &(wui_tk_yasl_ui_spec){0}));
    wsap_ide_refresh_style(&ide);
    assert(wui_tk_yasl_window_background(ide.window) == 0xfffab43cu);
    assert(theme.bg.a == 80);
    wui_tk_yasl_window_close(ide.window);
    wui_tk_css_sheet_destroy(&ide.css_sheet);
    assert(yasl_shutdown() == 0);
}
#endif

static void choose(wsap_ide *ide, const char *label)
{
    for (size_t i = 0; i < ide->picker_count; i++) {
        if (strcmp(ide->picker_items[i].label, label)) continue;
        ide->picker_selected = i;
        assert(wsap_modals_confirm(ide, false));
        return;
    }
    assert(!"Missing picker row");
}

#ifdef WSAP_HAS_LIBARCHIVE

#include <archive.h>
#include <archive_entry.h>

static void member(struct archive *a, const char *path, const char *text)
{
    struct archive_entry *e = archive_entry_new();
    assert(e);
    archive_entry_set_pathname(e, path);
    archive_entry_set_filetype(e, AE_IFREG);
    archive_entry_set_perm(e, 0644);
    archive_entry_set_size(e, (la_int64_t)strlen(text));
    assert(archive_write_header(a, e) == ARCHIVE_OK);
    assert(archive_write_data(a, text, strlen(text)) == (la_ssize_t)strlen(text));
    archive_entry_free(e);
}

static void make_packages(void)
{
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), getenv("HOME"), "zed.tar.gz");
    struct archive *a = archive_write_new();
    assert(archive_write_set_format_pax_restricted(a) == ARCHIVE_OK);
    assert(archive_write_add_filter_gzip(a) == ARCHIVE_OK);
    assert(archive_write_open_filename(a, path) == ARCHIVE_OK);
    member(a, "./themes/modern.json",
        "{\"themes\":[{\"name\":\"VSCode Dark Modern\",\"appearance\":\"dark\",\"style\":{"
        "\"editor.background\":\"#1f1f1f\",\"editor.foreground\":\"#ccc\","
        "\"panel.background\":\"#181818\",\"terminal.ansi.bright_red\":\"#f14c4c\","
        "\"modified\":\"#E2C08D\",\"version_control.modified\":\"#0078D4\","
        "\"created\":\"#81B88B\",\"version_control.added\":\"#2EA043\","
        "\"version_control.deleted\":\"#F85149\","
        "\"players\":[{\"cursor\":\"#aeafad\",\"selection\":\"#264f78\"}],"
        "\"syntax\":{\"keyword\":{\"color\":\"#569cd6\"},\"string\":{\"color\":\"#ce9178\"},"
        "\"variable\":{\"color\":\"#9cdcfe\"},\"property\":{\"color\":\"#99bbff\"}}}}]}");
    member(a, "themes/../bad.json",
        "{\"themes\":[{\"name\":\"Bad\",\"appearance\":\"dark\",\"style\":{\"text\":\"#fff\"}}]}");
    member(a, "extension.wasm", "ignored");
    assert(archive_write_free(a) == ARCHIVE_OK);

    test_path_join(path, sizeof(path), getenv("HOME"), "test.vsix");
    a = archive_write_new();
    assert(archive_write_set_format_zip(a) == ARCHIVE_OK);
    assert(archive_write_open_filename(a, path) == ARCHIVE_OK);
    member(a, "extension/colors/base.json",
        "{ // VS Code accepts JSON with comments\n"
        "\"colors\":{\"editor.background\":\"#abc\",\"terminal.ansiBlue\":\"#123456\","
        "\"gitDecoration.modifiedResourceForeground\":\"#c8aa77\","
        "\"editorGutter.modifiedBackground\":\"#2288dd\"},"
        "\"tokenColors\":[{\"scope\":[\"comment\",\"string\"],\"settings\":{\"foreground\":\"#eeddaa\"}},"
        "{\"scope\":\"variable.other.readwrite\",\"settings\":{\"foreground\":\"#99ccff\"}},"
        "{\"scope\":\"keyword, entity.name.function\",\"settings\":{\"foreground\":\"#076\"}}],}");
    member(a, "extension/package.nls.json", "{\"lightLabel\":\"One Light\"}");
    member(a, "extension/package.json",
        "{\"contributes\":{\"themes\":["
        "{\"label\":\"Night\",\"uiTheme\":\"vs-dark\",\"path\":\"./colors/base.json\"},"
        "{\"label\":\"%lightLabel%\",\"uiTheme\":\"vs\",\"path\":\"colors/light.json\"},"
        "{\"label\":\"Loop\",\"path\":\"colors/loop.json\"},"
        "{\"label\":\"Unsafe\",\"path\":\"../bad.json\"}]}}");
    member(a, "extension/colors/light.json",
        "{\"include\":\"./base.json\",\"colors\":{\"editor.background\":\"#ffffff\","
        "\"editor.selectionBackground\":\"#12345678\"}}");
    member(a, "extension/colors/loop.json",
        "{\"include\":\"loop.json\",\"colors\":{\"editor.foreground\":\"#111\"}}");
    member(a, "bad.json", "{\"colors\":{\"editor.foreground\":\"#111\"}}");
    assert(archive_write_free(a) == ARCHIVE_OK);
}

/* Keep the real argv encoding, subprocess, archive reader, and UI polling. */
static int send_mock_archive(const char *name)
{
    char path[PATH_MAX], buf[8192];
    test_path_join(path, sizeof(path), getenv("HOME"), name);
    FILE *file = fopen(path, "rb");
    assert(file);
#ifdef _WIN32
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    size_t count;
    while ((count = fread(buf, 1, sizeof(buf), file)))
        assert(fwrite(buf, 1, count, stdout) == count);
    assert(!ferror(file));
    return fclose(file);
}

static int mock_catalog(const char *url)
{
    if (strstr(url, "api.zed.dev/extensions/") && strstr(url, "/0.1.6/download"))
        return send_mock_archive("zed.tar.gz");
    if (!strcmp(url, "https://open-vsx.org/api/test/pkg/file/test.vsix"))
        return send_mock_archive("test.vsix");
    if (strstr(url, "provides=themes") && strstr(url, "filter=VSCode%20Dark"))
        puts("{\"data\":[{\"name\":\"VSCode Dark Modern\",\"id\":\"vscode-dark-modern\","
             "\"version\":\"0.1.6\"},{\"name\":\"Invalid\",\"id\":\"../bad\"}]}");
    else if (strstr(url, "category=Themes") && strstr(url, "query=VSCode%20Dark"))
        puts("{\"extensions\":[{\"displayName\":\"Test Pack\",\"namespace\":\"test\",\"name\":\"pkg\","
             "\"files\":{\"download\":\"https://open-vsx.org/api/test/pkg/file/test.vsix\"}},"
             "{\"namespace\":\"test\",\"name\":\"bad\",\"files\":{\"download\":\"file:///bad\"}}]}");
    else if (strstr(url, "filter=A%26B%20%2B")) puts("{\"data\":[]}");
    else if (strstr(url, "filter=broken")) puts("{\"data\":[{\"id\":\"bad\",\"name\":\"Broken\"}]}");
    else if (strstr(url, "query=metadata"))
        puts("{\"extensions\":[{\"namespace\":\"test\",\"name\":\"pkg\",\"version\":\"1.2.0\"}]}");
    else if (!strcmp(url, "https://open-vsx.org/api/test/pkg/1.2.0"))
        puts("{\"files\":{\"download\":\"https://open-vsx.org/api/test/pkg/file/test.vsix\"}}");
    else return 22;
    return 0;
}

static void wait_for_picker(wsap_ide *ide)
{
    assert(wsap_modals_theme_pending(ide));
    for (size_t i = 0; i < 5000; i++) {
        if (wsap_modals_poll_async(ide)) {
            assert(!wsap_modals_theme_pending(ide));
            return;
        }
        nanosleep(&(struct timespec){ .tv_nsec = 1000000 }, NULL);
    }
    assert(!"Theme job timed out");
}

static void type_query(wsap_ide *ide, const char *text)
{
    wui_tk_ui_event event = wui_tk_ui_event_text(text, strlen(text), 0);
    assert(wui_tk_widget_event(wui_tk_input_widget(ide->modal_input), &event));
    assert(!strcmp(ide->modal_query, text));
}

static void check_modern(const wsap_theme *t)
{
    assert(t->dark && !strcmp(t->name, "VSCode Dark Modern"));
    assert(wui_tk_color_to_argb32(t->bg) == 0xff1f1f1f);
    assert(wui_tk_color_to_argb32(t->panel) == 0xff181818);
    assert(wui_tk_color_to_argb32(t->tok[WSAP_TOK_DEFAULT]) == 0xffcccccc);
    assert(wui_tk_color_to_argb32(t->tok[WSAP_TOK_KEYWORD]) == 0xff569cd6);
    assert(wui_tk_color_to_argb32(t->tok[WSAP_TOK_STRING]) == 0xffce9178);
    assert(wui_tk_color_to_argb32(t->tok[WSAP_TOK_VARIABLE]) == 0xff9cdcfe);
    assert(wui_tk_color_to_argb32(t->tok[WSAP_TOK_FIELD]) == 0xff99bbff);
    assert(wui_tk_color_to_argb32(t->git_modified) == 0xffe2c08d);
    assert(wui_tk_color_to_argb32(t->diff_modified) == 0xff0078d4);
    assert(wui_tk_color_to_argb32(t->git_added) == 0xff81b88b);
    assert(wui_tk_color_to_argb32(t->diff_added) == 0xff2ea043);
    assert(wui_tk_color_to_argb32(t->git_deleted) == 0xfff85149);
    assert(wui_tk_color_to_argb32(t->selection) == 0xff264f78);
    assert(wui_tk_color_to_argb32(t->caret) == 0xffaeafad);
    assert(t->ansi[9] == 0xfff14c4c);
}

static void test_web_themes(const char *self)
{
    make_packages();
    test_install_curl(getenv("HOME"), self);
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    wsap_modals_build_overlays(&ide);
    wsap_modals_open(&ide, WSAP_MODAL_THEMES);
    type_query(&ide, "VSCode Dark Theme");
    assert(!wsap_modals_theme_pending(&ide));
    assert(!strcmp(ide.picker_items[0].label, "Search Themes on Web..."));
    assert(wsap_modals_confirm(&ide, false));
    assert(ide.modal_kind == WSAP_MODAL_WEB_THEMES);
    wait_for_picker(&ide);
    assert(ide.picker_count == 2);
    assert(strstr(ide.picker_items[0].detail, "Zed"));
    assert(strstr(ide.picker_items[1].detail, "Open VSX"));
    choose(&ide, "VSCode Dark Modern");
    wait_for_picker(&ide);
    assert(ide.modal_kind == WSAP_MODAL_NONE);
    check_modern(ide.theme);
    assert(ide.has_css_sheet);
    assert(ide.installed_themes && !ide.installed_themes->next);
    wsap_ide_destroy(&ide);

    assert(wsap_ide_init(&ide, true));
    check_modern(ide.theme);
    wsap_modals_build_overlays(&ide);
    wsap_modals_open(&ide, WSAP_MODAL_COMMAND_PALETTE);
    choose(&ide, "Search Themes on Web...");
    type_query(&ide, "VSCode Dark Theme");
    assert(wsap_modals_confirm(&ide, false));
    wait_for_picker(&ide);
    choose(&ide, "Test Pack");
    wait_for_picker(&ide);
    assert(ide.picker_count == 2);
    check_modern(ide.theme);
    type_query(&ide, "Light");
    assert(wsap_modals_confirm(&ide, false));
    assert(!ide.theme->dark && !strcmp(ide.theme->name, "One Light"));
    assert(ide.theme != wsap_theme_find("One Light"));
    assert(wui_tk_color_to_argb32(ide.theme->bg) == 0xffffffff);
    assert(wui_tk_color_to_argb32(ide.theme->selection) == 0x78123456);
    assert(wui_tk_color_to_argb32(ide.theme->git_modified) == 0xffc8aa77);
    assert(wui_tk_color_to_argb32(ide.theme->diff_modified) == 0xff2288dd);
    assert(wui_tk_color_to_argb32(ide.theme->tok[WSAP_TOK_STRING]) == 0xffeeddaa);
    assert(wui_tk_color_to_argb32(ide.theme->tok[WSAP_TOK_FUNCTION]) == 0xff007766);
    assert(wui_tk_color_to_argb32(ide.theme->tok[WSAP_TOK_VARIABLE]) == 0xff99ccff);
    assert(wui_tk_color_to_argb32(ide.theme->tok[WSAP_TOK_FIELD]) == 0xff99ccff);
    assert(ide.theme->ansi[4] == 0xff123456);
    wsap_ide_destroy(&ide);

    assert(wsap_ide_init(&ide, true));
    assert(ide.theme->key && strstr(ide.theme->key, "Open VSX"));
    wsap_modals_build_overlays(&ide);
    wsap_modals_open(&ide, WSAP_MODAL_THEMES);
    choose(&ide, "VSCode Dark Modern");
    check_modern(ide.theme);
    wsap_modals_open(&ide, WSAP_MODAL_WEB_THEMES);
    type_query(&ide, "A&B +");
    assert(wsap_modals_confirm(&ide, false));
    wait_for_picker(&ide);
    assert(!ide.picker_count && strstr(ide.modal_title, "Open VSX unavailable"));
    wsap_modals_close(&ide);
    wsap_modals_open(&ide, WSAP_MODAL_WEB_THEMES);
    type_query(&ide, "broken");
    assert(wsap_modals_confirm(&ide, false));
    wait_for_picker(&ide);
    assert(ide.picker_count == 1 && strstr(ide.modal_title, "Open VSX unavailable"));
    choose(&ide, "Broken");
    wait_for_picker(&ide);
    assert(!ide.picker_count && strstr(ide.modal_title, "Download failed"));
    check_modern(ide.theme);

    wsap_modals_open(&ide, WSAP_MODAL_WEB_THEMES);
    type_query(&ide, "metadata");
    assert(wsap_modals_confirm(&ide, false));
    wait_for_picker(&ide);
    assert(ide.picker_count == 1 && strstr(ide.modal_title, "Zed unavailable"));
    choose(&ide, "pkg");
    wait_for_picker(&ide);
    assert(ide.picker_count == 2);
    wsap_modals_close(&ide);
    check_modern(ide.theme);

    /* Closing before the next poll must discard the download. */
    wsap_modals_open(&ide, WSAP_MODAL_WEB_THEMES);
    type_query(&ide, "VSCode Dark Theme");
    assert(wsap_modals_confirm(&ide, false));
    wait_for_picker(&ide);
    choose(&ide, "VSCode Dark Modern");
    wsap_modals_close(&ide);
    assert(!wsap_modals_theme_pending(&ide));
    wsap_modals_open(&ide, WSAP_MODAL_THEMES);
    choose(&ide, "One Dark");
    assert(!wsap_modals_poll_async(&ide));
    assert(ide.theme == wsap_theme_find("One Dark"));
    wsap_ide_destroy(&ide);
}

#endif

#ifdef WSAP_HAS_LIBARCHIVE

static void test_import_streaming_and_limits(void)
{
    /* Streaming ZIP members omit size in local headers (data descriptors). */
    char zip_buf[262144];
    size_t zip_used = 0u;
    struct archive *a = archive_write_new();
    assert(a);
    assert(archive_write_set_format_zip(a) == ARCHIVE_OK);
    assert(archive_write_open_memory(a, zip_buf, sizeof(zip_buf), &zip_used) == ARCHIVE_OK);

    /* Non-JSON member with unset size exercises streaming skip accounting. */
    struct archive_entry *e = archive_entry_new();
    assert(e);
    archive_entry_set_pathname(e, "extension/README.txt");
    archive_entry_set_filetype(e, AE_IFREG);
    archive_entry_set_perm(e, 0644);
    assert(archive_write_header(a, e) == ARCHIVE_OK);
    const char *readme = "ignored readme payload";
    assert(archive_write_data(a, readme, strlen(readme)) == (la_ssize_t)strlen(readme));
    archive_entry_free(e);

    const char *pkg_json =
        "{\"contributes\":{\"themes\":["
        "{\"label\":\"StreamDark\",\"uiTheme\":\"vs-dark\",\"path\":\"./theme.json\"}]}}";
    e = archive_entry_new();
    assert(e);
    archive_entry_set_pathname(e, "extension/package.json");
    archive_entry_set_filetype(e, AE_IFREG);
    archive_entry_set_perm(e, 0644);
    assert(archive_write_header(a, e) == ARCHIVE_OK);
    assert(archive_write_data(a, pkg_json, strlen(pkg_json)) == (la_ssize_t)strlen(pkg_json));
    archive_entry_free(e);

    /* Pad theme JSON past 64 KiB so deflate decompression spans multiple reads. */
    size_t pad_len = 70000u;
    char *big_json = malloc(pad_len + 256u);
    assert(big_json);
    size_t head = (size_t)snprintf(big_json, 256u,
        "{\"colors\":{\"editor.background\":\"#223344\",\"editor.foreground\":\"#eeddcc\"},"
        "\"pad\":\"");
    memset(big_json + head, 'x', pad_len);
    size_t tail = (size_t)snprintf(big_json + head + pad_len, 32u, "\"}");
    size_t total_len = head + pad_len + tail;

    e = archive_entry_new();
    assert(e);
    archive_entry_set_pathname(e, "extension/theme.json");
    archive_entry_set_filetype(e, AE_IFREG);
    archive_entry_set_perm(e, 0644);
    assert(archive_write_header(a, e) == ARCHIVE_OK);
    assert(archive_write_data(a, big_json, total_len) == (la_ssize_t)total_len);
    archive_entry_free(e);
    assert(archive_write_free(a) == ARCHIVE_OK);
    free(big_json);

    wsap_theme_entry *imported = wsap_theme_import(zip_buf, zip_used, false, "Open VSX · stream");
    assert(imported && !imported->next);
    assert(strcmp(imported->name, "StreamDark") == 0);
    assert(wui_tk_color_to_argb32(imported->theme.bg) == 0xff223344u);
    wsap_theme_entries_free(imported);

    /* Oversized single JSON (> 2 MiB) must be rejected cleanly. */
    size_t huge_len = 2u * 1024u * 1024u + 64u;
    char *huge_json = malloc(huge_len + 64u);
    assert(huge_json);
    size_t hprefix = (size_t)snprintf(huge_json, 64u, "{\"themes\":[{\"pad\":\"");
    memset(huge_json + hprefix, 'a', huge_len);
    size_t hsuffix = (size_t)snprintf(huge_json + hprefix + huge_len, 32u, "\"}]}");
    size_t huge_total = hprefix + huge_len + hsuffix;

    size_t gz_cap = 256u * 1024u;
    char *gz_buf = malloc(gz_cap);
    assert(gz_buf);
    size_t gz_used = 0u;
    a = archive_write_new();
    assert(a);
    assert(archive_write_set_format_pax_restricted(a) == ARCHIVE_OK);
    assert(archive_write_add_filter_gzip(a) == ARCHIVE_OK);
    assert(archive_write_open_memory(a, gz_buf, gz_cap, &gz_used) == ARCHIVE_OK);
    e = archive_entry_new();
    assert(e);
    archive_entry_set_pathname(e, "themes/huge.json");
    archive_entry_set_filetype(e, AE_IFREG);
    archive_entry_set_perm(e, 0644);
    archive_entry_set_size(e, (la_int64_t)huge_total);
    assert(archive_write_header(a, e) == ARCHIVE_OK);
    assert(archive_write_data(a, huge_json, huge_total) == (la_ssize_t)huge_total);
    archive_entry_free(e);
    assert(archive_write_free(a) == ARCHIVE_OK);
    free(huge_json);

    assert(wsap_theme_import(gz_buf, gz_used, true, "Zed · huge") == NULL);
    free(gz_buf);
}

#endif

static void test_library(void)
{
    assert(wsap_theme_entry_new(NULL, "Test", "Zed · test") == NULL);
    wsap_theme_entry *list = NULL;
    wsap_theme_entry *entry = wsap_theme_entry_new(wsap_theme_at(0), "Test", "Zed · test");
    assert(entry && wsap_theme_install(&list, entry));
    const wsap_theme *active = &list->theme;
    entry->theme.bg = wui_tk_rgb(1, 2, 3);
    assert(wsap_theme_install(&list, entry));
    assert(!list->next && active == &list->theme);
    wsap_theme_entries_free(list);
    list = wsap_theme_library_load();
    assert(list && !list->next && wui_tk_color_eq(list->theme.bg, entry->theme.bg));

    char path[PATH_MAX];
    test_path_join(path, sizeof(path), getenv("XDG_DATA_HOME"), "wsap_editor/themes/installed.json");
    test_write_string(path, "broken");
    entry->theme.bg = wui_tk_rgb(3, 2, 1);
    assert(!wsap_theme_install(&list, entry));
    assert(!wui_tk_color_eq(list->theme.bg, entry->theme.bg));
    struct stat st;
    assert(stat(path, &st) == 0 && st.st_size == 6);
    assert(unlink(path) == 0);
    wsap_theme_entries_free(list);
    wsap_theme_entries_free(entry);

    /* A stale caller key must not bypass deduplication against the canonical key. */
    list = NULL;
    entry = wsap_theme_entry_new(wsap_theme_at(0), "Canon", "Zed · canon");
    assert(entry && wsap_theme_install(&list, entry));
    strcpy(entry->key, "stale / mismatch");
    entry->theme.bg = wui_tk_rgb(9, 8, 7);
    assert(wsap_theme_install(&list, entry));
    assert(list && !list->next && wui_tk_color_eq(list->theme.bg, entry->theme.bg));
    assert(strcmp(list->key, "Zed · canon / Canon") == 0);
    assert(unlink(path) == 0);
    wsap_theme_entries_free(list);
    wsap_theme_entries_free(entry);

    /* Font family validation rejects empty, control, and CSS-breaking characters. */
    assert(wsap_font_family_valid("JetBrains Mono"));
    assert(!wsap_font_family_valid(NULL));
    assert(!wsap_font_family_valid(""));
    assert(!wsap_font_family_valid("Bad\"Font"));
    assert(!wsap_font_family_valid("Bad;Font"));
    assert(!wsap_font_family_valid("Bad\x01" "Font"));
    assert(!wsap_font_family_valid("Bad\x7f" "Font"));
    assert(!wsap_font_family_valid("Bad\nFont"));

    /* Empty/whitespace/NULL/oversized queries and NULL selections are rejected without spawning jobs. */
    char too_long[300];
    memset(too_long, 'a', sizeof(too_long) - 1u);
    too_long[sizeof(too_long) - 1u] = '\0';
    assert(wsap_theme_search_async(NULL) == NULL);
    assert(wsap_theme_search_async("   \t ") == NULL);
    assert(wsap_theme_search_async(too_long) == NULL);
    assert(wsap_theme_download_async(NULL) == NULL);
    wsap_theme_result empty_sel = {0};
    assert(wsap_theme_download_async(&empty_sel) == NULL);
    assert(wsap_theme_job_poll(NULL) == NULL);
    wsap_theme_job_release(NULL);
}

#ifdef __linux__
static void test_follow_desktop(void)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    wsap_modals_build_overlays(&ide);
    yasl_loop *loop = yasl_loop_create();
    assert(loop);
    ide.loop = loop;
    wsap_ide_apply_theme(&ide, ide.settings.theme_name);
    assert(!strcmp(ide.settings.theme_name, "Desktop"));
    const wsap_theme *dark = wsap_theme_find("One Dark");
    assert(wui_tk_color_to_argb32(ide.theme->bg) == wui_tk_color_to_argb32(dark->bg));
    wui_tk_desktop_theme theme = {
        .palette = wui_tk_palette_preset(WUI_TK_THEME_LIGHT),
        .surface_active = wui_tk_rgb(178, 188, 198),
        .selection_bg = wui_tk_rgb(162, 172, 182),
        .accent_fg = wui_tk_rgb(10, 12, 16),
        .light = true,
    };
    theme.palette.background = wui_tk_rgb(241, 233, 227);
    theme.palette.accent = wui_tk_rgb(25, 50, 75);
    assert(wui_tk_desktop_theme_publish(&theme) == WUI_TK_OK);
    for (int i = 0; i < 100 && ide.theme->dark; ++i) yasl_loop_step(loop, 5);
    assert(!ide.theme->dark && !ide.settings.dark_mode);
    assert(wui_tk_color_to_argb32(ide.theme->bg) == 0xfff1e9e3u);
    assert(wui_tk_color_to_argb32(ide.theme->selection) == 0xffa2acb6u);
    assert(wui_tk_color_to_argb32(ide.theme->tok[WSAP_TOK_DEFAULT]) ==
           wui_tk_color_to_argb32(theme.palette.text_primary));
    assert(wui_tk_color_to_argb32(ide.theme->tok[WSAP_TOK_KEYWORD]) ==
           wui_tk_color_to_argb32(wsap_theme_find("One Light")->tok[WSAP_TOK_KEYWORD]));
    struct wsap_vtcore_theme vt;
    wsap_theme_fill_vtcore(ide.theme, &vt);
    assert(vt.fg == wui_tk_color_to_argb32(theme.palette.text_primary));
    theme.palette.accent = wui_tk_rgb(75, 50, 25);
    assert(wui_tk_desktop_theme_publish(&theme) == WUI_TK_OK);
    for (int i = 0; i < 100 && ide.theme->accent.r != 75; ++i) yasl_loop_step(loop, 5);
    assert(wui_tk_color_to_argb32(ide.theme->accent) == 0xff4b3219u);
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), getenv("XDG_CONFIG_HOME"), WUI_TK_DESKTOP_PATH);
    test_write_string(path, ":root { --accent: broken; }");
    for (int i = 0; i < 5; i++) yasl_loop_step(loop, 5);
    assert(wui_tk_color_to_argb32(ide.theme->accent) == 0xff4b3219u);

    wsap_modals_open(&ide, WSAP_MODAL_THEMES);
    choose(&ide, "One Dark");
    assert(wui_tk_desktop_theme_publish(&theme) == WUI_TK_OK);
    for (int i = 0; i < 5; i++) yasl_loop_step(loop, 5);
    assert(ide.theme == dark);
    wsap_ide_destroy(&ide);
    assert(wsap_ide_init(&ide, true));
    assert(ide.theme == dark);
    ide.loop = loop;
    wsap_modals_build_overlays(&ide);
    wsap_modals_open(&ide, WSAP_MODAL_THEMES);
    assert(ide.picker_count && !strcmp(ide.picker_items[0].label, "Follow Desktop"));
    choose(&ide, "Follow Desktop");
    assert(!ide.theme->dark && !strcmp(ide.settings.theme_name, "Desktop"));
    wsap_ide_destroy(&ide);
    assert(wsap_ide_init(&ide, true));
    assert(!ide.theme->dark && !strcmp(ide.settings.theme_name, "Desktop"));
    ide.loop = loop;
    wsap_ide_apply_theme(&ide, ide.settings.theme_name);
    assert(unlink(path) == 0);
    for (int i = 0; i < 100 && !ide.theme->dark; ++i) yasl_loop_step(loop, 5);
    assert(ide.theme->dark && !strcmp(ide.settings.theme_name, "Desktop"));
    assert(wui_tk_color_to_argb32(ide.theme->bg) == wui_tk_color_to_argb32(dark->bg));
    wsap_ide_destroy(&ide);
    yasl_loop_destroy(loop);
}
#endif

int main(int argc, char **argv)
{
#ifdef WSAP_HAS_LIBARCHIVE
    if (argc > 1) return mock_catalog(argv[argc - 1]);
#else
    (void)argc;
    (void)argv;
#endif
    char root[PATH_MAX];
    test_temp_dir_create(root, sizeof(root), "web-themes");
    test_env_isolate(root);
#ifdef __linux__
    test_follow_desktop();
#endif
#ifdef __APPLE__
    test_cocoa_clear();
#endif
    test_library();
    assert(!wsap_theme_import("invalid", 7, true, "Zed"));
    assert(!wsap_theme_import("invalid", 7, true, NULL));
#ifdef WSAP_HAS_LIBARCHIVE
    test_import_streaming_and_limits();
    test_web_themes(argv[0]);
#else
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    wsap_modals_open(&ide, WSAP_MODAL_THEMES);
    choose(&ide, "Search Themes on Web...");
    assert(strstr(ide.toast_text, "libarchive"));
    wsap_ide_destroy(&ide);
#endif
    test_temp_dir_remove(root);
    return 0;
}
