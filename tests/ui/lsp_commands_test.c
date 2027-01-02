#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE
#ifdef NDEBUG
#undef NDEBUG
#endif

#include <assert.h>
#include <limits.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <wui_tk/font.h>
#include <wui_tk/scene.h>

#include "editor/document.h"
#include "ide/actions.h"
#include "ide/lsp/lsp.h"
#include "ui/preview/call.h"
#include "ui/lsp/edits.h"
#include "ui/dispatch.h"
#include "ui/docking/docking.h"
#include "ui/panels.h"
#include "ui/modals.h"
#include "ui/workspace.h"
#include "../test_support.h"

static const char SAMPLE_SOURCE[] =
    "int add(int a, int b) {\n"
    "    return a + b;\n"
    "}\n"
    "\n"
    "int main(void) {\n"
    "    return add(1, 2);\n"
    "}\n";

#define AT(line_, col_) "{\"line\":" #line_ ",\"character\":" #col_ "}"
#define SPAN(a, b) "{\"start\":" a ",\"end\":" b "}"
static const char import_completions[] =
    "{\"items\":[{\"label\":\"PatSnippet\",\"insertTextFormat\":2},"
    "{\"label\":\"Path\",\"labelDetails\":{\"detail\":\" (import pathlib)\"},"
    "\"textEdit\":{\"insert\":" SPAN(AT(1,3), AT(1,6)) ",\"replace\":" SPAN(AT(1,3), AT(1,9))
    ",\"newText\":\"Path\"},\"additionalTextEdits\":[{\"range\":" SPAN(AT(2,0), AT(2,0))
    ",\"newText\":\"# end\\n\"},{\"range\":" SPAN(AT(0,0), AT(0,0))
    ",\"newText\":\"from pathlib import Path\\n\"}]},"
    "{\"label\":\"PathOverlap\",\"additionalTextEdits\":[{\"range\":" SPAN(AT(1,4), AT(1,5))
    ",\"newText\":\"invalid\"}]},"
    "{\"label\":\"PathInvalid\",\"additionalTextEdits\":[{\"range\":" SPAN(AT(1,1), AT(1,1))
    ",\"newText\":\"inside surrogate\"}]},"
    "{\"label\":\"PathMissing\",\"additionalTextEdits\":[{\"newText\":\"missing range\"}]},"
    "{\"label\":\"PathStale\",\"insertText\":\"Path\",\"additionalTextEdits\":[{\"range\":"
    SPAN(AT(0,0), AT(0,0)) ",\"newText\":\"from pathlib import Path\\n\"}]},"
    "{\"label\":\"PathLong\",\"insertText\":\""
    "...................................................................................................."
    "...................................................................................................."
    "....................................................................................................\"}]}";

/* For definition requests name is the target URI. For code actions it
 * names the action to return, or "none" for an empty response. */
static int fake_action_server(const char *name)
{
    char header[128];
    while (fgets(header, sizeof(header), stdin)) {
        size_t len = 0u;
        if (sscanf(header, "Content-Length: %zu", &len) != 1) continue;
        assert(fgets(header, sizeof(header), stdin));
        char *body = calloc(1u, len + 1u);
        assert(body && fread(body, 1u, len, stdin) == len);
        const char *id = strstr(body, "\"id\":");
        const char *plain = NULL;
        if (id && strstr(body, "\"initialize\""))
            plain = "{\"capabilities\":{\"documentHighlightProvider\":true}}";
        else if (id && strstr(body, "\"textDocument/documentHighlight\""))
            plain = "[{\"range\":" SPAN(AT(0,0), AT(0,4)) ",\"kind\":2}]";
        if (plain) {
            char reply[256];
            int n = snprintf(reply, sizeof(reply), "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"result\":%s}",
                             strtoll(id + 5, NULL, 10), plain);
            assert(n > 0 && (size_t)n < sizeof(reply));
            printf("Content-Length: %d\r\n\r\n%s", n, reply);
            fflush(stdout);
        } else if (id && strstr(body, "\"textDocument/definition\"")) {
            char reply[PATH_MAX + 256];
            int n = snprintf(reply, sizeof(reply),
                "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"result\":{\"uri\":\"%s\","
                "\"range\":{\"start\":{\"line\":0,\"character\":6},"
                "\"end\":{\"line\":0,\"character\":9}}}}", strtoll(id + 5, NULL, 10), name);
            assert(n > 0 && (size_t)n < sizeof(reply));
            printf("Content-Length: %d\r\n\r\n%s", n, reply);
            fflush(stdout);
        } else if (id && (strstr(body, "\"textDocument/signatureHelp\"") ||
                          strstr(body, "\"textDocument/completion\""))) {
            bool signature = strstr(body, "signatureHelp") != NULL;
            const char *result = signature ?
                "{\"signatures\":[{\"label\":\"one()\"},{\"label\":\"two()\"}]}" :
                "[{\"label\":\"example\"}]";
            if (!signature && !strcmp(name, "completion") && strstr(body, "\"character\":0"))
                result = "[]";
            if (!signature && !strcmp(name, "imports")) result = import_completions;
            char reply[sizeof(import_completions) + 256];
            int n = snprintf(reply, sizeof(reply), "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"result\":%s}",
                             strtoll(id + 5, NULL, 10), result);
            printf("Content-Length: %d\r\n\r\n%s", n, reply);
            fflush(stdout);
        } else if (id && strstr(body, "\"textDocument/documentSymbol\"")) {
            if (strstr(body, "outline-wait.c")) {
                free(body);
                continue;
            }
            if (strstr(body, "outline-nested.c")) {
                /* struct point { int x, y; } p; as clangd reports it. */
                static const struct { const char *name; int kind, start, end; } nested[] = {
                    {"point", 23, 0, 26}, {"x", 8, 15, 20}, {"y", 8, 15, 23}, {"p", 13, 0, 28},
                };
                char reply[1024];
                int n = snprintf(reply, sizeof(reply), "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"result\":[",
                                 strtoll(id + 5, NULL, 10));
                for (size_t i = 0; i < 4; ++i)
                    n += snprintf(reply + n, sizeof(reply) - (size_t)n,
                        "%s{\"name\":\"%s\",\"kind\":%d,\"range\":{\"start\":{\"line\":0,\"character\":%d},"
                        "\"end\":{\"line\":0,\"character\":%d}},\"selectionRange\":{\"start\":{\"line\":0,"
                        "\"character\":%d},\"end\":{\"line\":0,\"character\":%d}}}", i ? "," : "", nested[i].name,
                        nested[i].kind, nested[i].start, nested[i].end, nested[i].end - 1, nested[i].end);
                n += snprintf(reply + n, sizeof(reply) - (size_t)n, "]}");
                assert(n > 0 && (size_t)n < sizeof(reply));
                printf("Content-Length: %d\r\n\r\n%s", n, reply);
                fflush(stdout);
                free(body);
                continue;
            }
            char reply[512];
            int n = snprintf(reply, sizeof(reply),
                "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"result\":[{\"name\":\"remote\",\"kind\":12,"
                "\"range\":{\"start\":{\"line\":1,\"character\":0},\"end\":{\"line\":1,\"character\":7}},"
                "\"selectionRange\":{\"start\":{\"line\":1,\"character\":5},"
                "\"end\":{\"line\":1,\"character\":6}}}]}", strtoll(id + 5, NULL, 10));
            assert(n > 0 && (size_t)n < sizeof(reply));
            printf("Content-Length: %d\r\n\r\n%s", n, reply);
            fflush(stdout);
        } else if (id && (strstr(body, "prepareCallHierarchy") ||
                          strstr(body, "callHierarchy/"))) {
            bool prepare = strstr(body, "prepareCallHierarchy") != NULL;
            bool incoming = strstr(body, "incomingCalls") != NULL;
            char reply[PATH_MAX + 512];
            int n = snprintf(reply, sizeof(reply),
                "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"result\":[%s"
                "{\"name\":\"%s\",\"kind\":12,\"detail\":\"module\",\"uri\":\"%s\","
                "\"selectionRange\":{\"start\":{\"line\":0,\"character\":4},"
                "\"end\":{\"line\":0,\"character\":7}}}%s]}",
                strtoll(id + 5, NULL, 10), prepare ? "" : incoming ? "{\"from\":" : "{\"to\":",
                prepare ? "Root" : "Edge", name, prepare ? "" :
                ",\"fromRanges\":[{\"start\":{\"line\":5,\"character\":11},"
                "\"end\":{\"line\":5,\"character\":14}}]}");
            assert(n > 0 && (size_t)n < sizeof(reply));
            printf("Content-Length: %d\r\n\r\n%s", n, reply);
            fflush(stdout);
        } else if (id && (strstr(body, "\"textDocument/hover\"") ||
                          strstr(body, "\"textDocument/inlayHint\"") ||
                          strstr(body, "\"textDocument/foldingRange\""))) {
            bool first = strstr(body, "feature-first.c") != NULL;
            char payload[256], reply[512];
            if (strstr(body, "\"textDocument/hover\"")) {
                /* Leave the second word pending while the first reply is being read. */
                if (strstr(body, "\"character\":4")) {
                    free(body);
                    continue;
                }
                snprintf(payload, sizeof(payload), "\"result\":{\"contents\":\"%s\"}", name);
            } else if (!strcmp(name, "unsupported")) {
                snprintf(payload, sizeof(payload), "\"error\":{\"code\":-32601,\"message\":\"missing\"}");
            } else if (strstr(body, "\"textDocument/inlayHint\"")) {
                const char *start = strstr(body, "\"start\":{\"line\":");
                unsigned line = 0;
                assert(start && sscanf(start, "\"start\":{\"line\":%u", &line) == 1);
                snprintf(payload, sizeof(payload), "\"result\":[{\"position\":{\"line\":%u,"
                         "\"character\":3},\"label\":\"%s\"}]", line, first ? "first" : "second");
            } else {
                snprintf(payload, sizeof(payload), "\"result\":[{\"startLine\":0,\"endLine\":%d}]",
                         first ? 2 : 3);
            }
            int n = snprintf(reply, sizeof(reply), "{\"jsonrpc\":\"2.0\",\"id\":%lld,%s}",
                             strtoll(id + 5, NULL, 10), payload);
            assert(n > 0 && (size_t)n < sizeof(reply));
            printf("Content-Length: %d\r\n\r\n%s", n, reply);
            fflush(stdout);
        } else if (id && strstr(body, "\"textDocument/rename\"") && !strncmp(name, "file://", 7)) {
            char reply[2 * PATH_MAX + 640], closed[PATH_MAX + 256] = "";
            if (!strstr(body, "\"newName\":\"single\"")) {
                const char *range = strstr(body, "\"newName\":\"invalid\"")
                    ? SPAN(AT(44,4), AT(44,5)) : SPAN(AT(0,4), AT(0,5));
                snprintf(closed, sizeof(closed),
                         ",\"%s/closed.c\":[{\"range\":%s,\"newText\":\"fruit\"}]", name, range);
            }
            int n = snprintf(reply, sizeof(reply),
                "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"result\":{\"changes\":{"
                "\"%s/actions.c\":[{\"range\":" SPAN(AT(0,12), AT(0,13))
                ",\"newText\":\"fruit\"}]%s}}}", strtoll(id + 5, NULL, 10), name, closed);
            assert(n > 0 && (size_t)n < sizeof(reply));
            printf("Content-Length: %d\r\n\r\n%s", n, reply);
            fflush(stdout);
        } else if (id && strstr(body, "\"textDocument/codeAction\"")) {
            char reply[2 * PATH_MAX + 512], action[2 * PATH_MAX + 384] = "";
            if (!strncmp(name, "file://", 7u)) {
                /* An action that inserts a line in two files of a folder. */
                static const char edit[] = "[{\"range\":{\"start\":{\"line\":0,\"character\":0},"
                    "\"end\":{\"line\":0,\"character\":0}},\"newText\":\"// new\\n\"}]";
                snprintf(action, sizeof(action), "{\"title\":\"both\",\"edit\":{\"changes\":{"
                         "\"%s/actions.c\":%s,\"%s/closed.c\":%s}}}", name, edit, name, edit);
            } else if (strcmp(name, "none") != 0) {
                snprintf(action, sizeof(action), "{\"title\":\"%s\",\"kind\":\"quickfix\"}", name);
            }
            int n = snprintf(reply, sizeof(reply), "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"result\":[%s]}",
                             strtoll(id + 5, NULL, 10), action);
            printf("Content-Length: %d\r\n\r\n%s", n, reply);
            fflush(stdout);
        }
        free(body);
    }
    return 0;
}

#undef SPAN
#undef AT

static int fake_lsp_server(const char *log_path)
{
    FILE *log = (log_path && log_path[0]) ? fopen(log_path, "wb") : NULL;
    char buffer[4096];
    ssize_t got = 0;
    while ((got = read(fileno(stdin), buffer, sizeof(buffer))) > 0) {
        if (log) {
            (void)fwrite(buffer, 1u, (size_t)got, log);
            (void)fflush(log);
        }
    }
    if (log) fclose(log);
    return 0;
}

static char *read_file_text(const char *path)
{
    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return NULL;
    }
    long len = ftell(fp);
    if (len < 0) {
        fclose(fp);
        return NULL;
    }
    rewind(fp);
    char *buf = calloc(1u, (size_t)len + 1u);
    assert(buf != NULL);
    if (len > 0) assert(fread(buf, 1u, (size_t)len, fp) == (size_t)len);
    fclose(fp);
    return buf;
}

static char *wait_log_contains(const char *path, const char *needle)
{
    for (int i = 0; i < 400; i++) {
        char *text = read_file_text(path);
        if (text && strstr(text, needle)) return text;
        free(text);
        struct timespec ts = { 0, 5000000L };
        nanosleep(&ts, NULL);
    }
    fprintf(stderr, "timed out waiting for '%s' in %s\n", needle, path);
    assert(!"log needle not found");
    return NULL;
}

static size_t find_payload_index(const wsap_ide *ide, const char *payload)
{
    for (size_t i = 0u; i < ide->picker_count; i++) {
        const char *item_payload = ide->picker_items[i].payload;
        if (item_payload && strcmp(item_payload, payload) == 0) return i;
    }
    return (size_t)-1;
}

static void select_payload(wsap_ide *ide, const char *payload)
{
    size_t target = find_payload_index(ide, payload);
    assert(target != (size_t)-1);
    size_t current = ide->picker_selected;
    wsap_modals_move_selection(ide, (int)target - (int)current, 0);
    assert(ide->picker_selected == target);
    assert(ide->picker_items[target].payload != NULL);
    assert(strcmp(ide->picker_items[target].payload, payload) == 0);
}

static void install_pool_client(wsap_ide *ide, wsap_lsp_client *client,
                                const char *root)
{
    wsap_lsp_pool_slot *slot = &ide->lsp_pool[0];
    assert(slot->primary == NULL && slot->lang == NULL);
    slot->primary = client;
    slot->lang = strdup("c");
    slot->name = strdup("fake-lsp");
    slot->root = strdup(root);
    assert(slot->lang && slot->name && slot->root);
    slot->initialized = false;
    slot->last_used_seq = ++ide->lsp_use_seq;
    ide->lsp_pool_active = 0u;
    ide->lsp = slot->primary;
    ide->lsp_lang = slot->lang;
    ide->lsp_name = slot->name;
    ide->lsp_root = slot->root;
    ide->lsp_initialized = false;
    ide->lsp_no_inlay = false;
    ide->lsp_no_folding = false;
    ide->lsp_aux = NULL;
    ide->lsp_aux_lang = NULL;
    ide->lsp_aux_name = NULL;
    ide->lsp_aux_initialized = false;
    ide->lsp_aux_no_inlay = false;
    ide->lsp_aux_no_folding = false;
}

static void test_highlighted_command_scale(void)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    wui_tk_font_session *fonts = NULL;
    assert(wui_tk_font_new_session(&fonts) == WUI_TK_OK);
    ide.fonts = fonts;
    ide.settings.buffer_font_size = 14.0f;
    wui_tk_css_sheet sheet = {0};
    assert(wsap_theme_build_css(ide.theme, "sans-serif", 16, &sheet));
    wsap_modals_build_overlays(&ide);
    wsap_modals_open(&ide, WSAP_MODAL_LSP_COMMANDS);
    snprintf(ide.modal_query, sizeof(ide.modal_query), "For");
    wsap_modals_refresh(&ide);

    wui_tk_surface surface;
    wui_tk_surface_init(&surface, NULL, NULL);
    wui_tk_surface_set_fonts(&surface, fonts);
    wui_tk_surface_set_sheet(&surface, &sheet);
    assert(wui_tk_surface_set_root(&surface, ide.modal_backdrop));
    wui_tk_surface_resize(&surface, wui_tk_vec2i_make(1600, 900));
    const float scales[] = {1.0f, 1.25f, 2.0f};
    for (size_t i = 0; i < sizeof(scales) / sizeof(scales[0]); i++) {
        float scale = scales[i];
        wui_tk_font_begin_frame(fonts, scale);
        wui_tk_surface_set_scale(&surface, (wui_tk_css_scale_ctx){ .dpi_scale = scale });
        wui_tk_scene scene = {0};
        assert(wui_tk_surface_build_scene(&surface, &scene) == WUI_TK_OK);
        /* The match sits behind the original, unbroken command label. */
        const wui_tk_scene_op *label = NULL, *match = NULL;
        wui_tk_color bg = wui_tk_color_opacity(wui_tk_color_lerp(
            ide.theme->tok[WSAP_TOK_KEYWORD], ide.theme->fg, 0.32f), 0.34f);
        for (uint32_t j = 0; j < scene.op_count; j++) {
            const wui_tk_scene_op *op = &scene.ops[j];
            if (op->kind == WUI_TK_OP_RECT &&
                wui_tk_color_to_argb32(op->color0) == wui_tk_color_to_argb32(bg)) match = op;
            if (op->kind == WUI_TK_OP_TEXT_RUN &&
                wui_tk_str_eq(wui_tk_scene_op_text(&scene, op), WUI_TK_LIT("Format"))) {
                label = op;
                break;
            }
        }
        assert(match && label && label->font_role == WUI_TK_FONT_MONO);
        wui_tk_font_text_style mono = {
            .family = ide.settings.buffer_font_family, .role = WUI_TK_FONT_MONO, .weight = 400u,
            .size_px = ide.settings.buffer_font_size * scale, .device_pixel_ratio = scale,
        };
        assert(label->param0 == mono.size_px);
        wui_tk_font_text_extent extent;
        assert(wui_tk_font_measure_text_px(fonts, &mono, WUI_TK_LIT("For"), 0, &extent) == WUI_TK_OK);
        assert(match->bounds_px.x == label->bounds_px.x);
        assert(match->bounds_px.width == (int)(extent.width_px + 0.5f));
        wui_tk_scene_destroy(&scene);
    }
    assert(wui_tk_surface_finish(&surface));
    wsap_ide_destroy(&ide);
    wui_tk_css_sheet_destroy(&sheet);
    wui_tk_font_done_session(fonts);
}

static void test_focus_state(void)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.lsp_enabled = false;

    assert(wsap_dispatch_action(&ide, WSAP_ACT_LSP_TOOL_TOGGLE_MENU, NULL));
    assert(ide.modal_kind == WSAP_MODAL_LSP_COMMANDS);
    assert(ide.picker_count >= 11u);
    assert(ide.picker_selected == 0u);
    assert(!ide.lsp_args_focused);
    assert(ide.lsp_args_query[0] == '\0');
    assert(ide.picker_items[0].payload != NULL);
    assert(strcmp(ide.picker_items[0].payload, "editor::Format") == 0);

    /* Format takes no arguments, so the toggle keeps focus on the filter. */
    assert(!wsap_modals_toggle_lsp_arguments_focus(&ide));
    assert(!ide.lsp_args_focused);

    select_payload(&ide, "editor::Rename");
    assert(!ide.lsp_args_focused);
    assert(ide.lsp_args_query[0] == '\0');

    assert(wsap_modals_toggle_lsp_arguments_focus(&ide));
    assert(ide.lsp_args_focused);
    snprintf(ide.lsp_args_query, sizeof(ide.lsp_args_query), "stale");
    assert(wsap_modals_toggle_lsp_arguments_focus(&ide));
    assert(!ide.lsp_args_focused);
    assert(strcmp(ide.lsp_args_query, "stale") == 0);

    assert(wsap_dispatch_action(
        &ide, WSAP_ACT_LSP_COMMAND_SELECTOR_TOGGLE_ARGUMENTS_FOCUS, NULL));
    assert(ide.lsp_args_focused);
    snprintf(ide.lsp_args_query, sizeof(ide.lsp_args_query), "rename_me");

    /* Switching between argument-taking commands clears the old argument. */
    select_payload(&ide, "project_symbols::Toggle");
    assert(ide.lsp_args_focused);
    assert(ide.lsp_args_query[0] == '\0');
    snprintf(ide.lsp_args_query, sizeof(ide.lsp_args_query), "find_me");

    /* Switching to a command without arguments clears arguments and focus. */
    select_payload(&ide, "editor::Format");
    assert(!ide.lsp_args_focused);
    assert(ide.lsp_args_query[0] == '\0');

    wsap_modals_close(&ide);
    assert(ide.modal_kind == WSAP_MODAL_NONE);
    assert(!ide.lsp_args_focused);
    assert(ide.lsp_args_query[0] == '\0');

    ide.lsp_args_focused = true;
    snprintf(ide.lsp_args_query, sizeof(ide.lsp_args_query), "dirty");
    wsap_modals_open(&ide, WSAP_MODAL_LSP_COMMANDS);
    assert(!ide.lsp_args_focused);
    assert(ide.lsp_args_query[0] == '\0');
    wsap_modals_close(&ide);

    /* The action is a safe no-op while the selector is closed. */
    assert(wsap_dispatch_action(
        &ide, WSAP_ACT_LSP_COMMAND_SELECTOR_TOGGLE_ARGUMENTS_FOCUS, NULL));
    assert(ide.modal_kind == WSAP_MODAL_NONE);
    assert(!ide.lsp_args_focused);
    wsap_ide_destroy(&ide);
}

static void test_workspace_symbols_uses_typed_args(const char *root)
{
    char sample_path[PATH_MAX];
    test_path_join(sample_path, sizeof(sample_path), root, "symbols.c");
    test_write_string(sample_path, SAMPLE_SOURCE);

    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.lsp_enabled = false;
    assert(wsap_ide_open_file(&ide, sample_path, 1u, 1u) != NULL);
    wsap_editor_view *ev = wsap_ide_active_editor(&ide);
    assert(ev != NULL && ev->syntax != NULL);
    wsap_editor_view_reparse(ev, true);

    wsap_modals_open(&ide, WSAP_MODAL_LSP_COMMANDS);
    select_payload(&ide, "project_symbols::Toggle");
    assert(wsap_modals_toggle_lsp_arguments_focus(&ide));
    snprintf(ide.lsp_args_query, sizeof(ide.lsp_args_query), "add");
    assert(wsap_modals_confirm(&ide, false));

    assert(ide.modal_kind == WSAP_MODAL_PROJECT_SYMBOLS);
    assert(strcmp(ide.modal_query, "add") == 0);
    bool found_add = false;
    bool found_main = false;
    for (size_t i = 0u; i < ide.picker_count; i++) {
        const char *label = ide.picker_items[i].label;
        if (label && strcmp(label, "add") == 0) found_add = true;
        if (label && strcmp(label, "main") == 0) found_main = true;
    }
    assert(found_add);
    assert(!found_main);
    wsap_modals_close(&ide);
    wsap_ide_destroy(&ide);
}

static void test_restart_clears_pool(const char *root, const char *self_exe)
{
    char log_path[PATH_MAX];
    test_path_join(log_path, sizeof(log_path), root, "restart-lsp.log");
    const char *args[] = { "--fake-lsp", log_path };
    wsap_lsp_client *client = NULL;
    assert(wsap_lsp_start(self_exe, args, 2u, root, NULL, &client));
    assert(client != NULL && wsap_lsp_is_alive(client));

    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.lsp_enabled = false;
    install_pool_client(&ide, client, root);

    wsap_modals_open(&ide, WSAP_MODAL_LSP_COMMANDS);
    select_payload(&ide, "editor::RestartLanguageServer");
    assert(wsap_modals_confirm(&ide, false));
    assert(ide.modal_kind == WSAP_MODAL_NONE);
    assert(ide.lsp == NULL);
    assert(ide.lsp_pool_active == WSAP_LSP_POOL_MAX);
    assert(ide.lsp_pool[0].primary == NULL);
    assert(ide.lsp_pool[0].aux == NULL);
    assert(ide.lsp_pool[0].lang == NULL);
    assert(ide.lsp_pool[0].name == NULL);
    assert(ide.lsp_pool[0].root == NULL);
    assert(strstr(ide.toast_text, "Language servers are off") != NULL);
    wsap_ide_destroy(&ide);
}

static void test_edit_notifications(const char *root, const char *self_exe)
{
    char path[PATH_MAX], log_path[PATH_MAX];
    test_path_join(path, sizeof(path), root, "edit.c");
    test_path_join(log_path, sizeof(log_path), root, "edit-lsp.log");
    test_write_string(path, "\n");
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.lsp_enabled = false;
    assert(wsap_ide_open_file(&ide, path, 1u, 1u));
    wsap_editor_view *ev = wsap_ide_active_editor(&ide);
    assert(ev);

    const char *args[] = { "--fake-lsp", log_path };
    wsap_lsp_client *client = NULL;
    assert(wsap_lsp_start(self_exe, args, 2u, root, NULL, &client));
    install_pool_client(&ide, client, root);
    ide.lsp_pool[0].initialized = ide.lsp_initialized = true;
    char *uri = wsap_lsp_path_to_uri(path);
    assert(uri && wsap_lsp_did_open(client, uri, "c", "\n"));

    wsap_editor_view_insert_text(ev, "eeee", 4u);
    wsap_editor_view_set_hover_popup(ev, NULL, "stale", 0u, 0u, 0u, 4u, true);
    editor_document_break_undo(ev->doc);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_BACKSPACE, NULL));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_UNDO, NULL));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_REDO, NULL));
    wsap_cursors_set(&ev->cursors, 0u, 3u);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_DELETE, NULL));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_BACKSPACE, NULL)); /* No change at start. */
    assert(wsap_lsp_did_save(client, uri, NULL));

    char *log = wait_log_contains(log_path, "textDocument/didSave");
    const char *expected[] = { "eeee\\n", "eee\\n", "eeee\\n", "eee\\n", "\\n" };
    const char *next = log;
    for (size_t i = 0u; i < sizeof(expected) / sizeof(*expected); i++) {
        next = strstr(next, "textDocument/didChange");
        assert(next);
        char payload[128];
        snprintf(payload, sizeof(payload),
                 "\"version\":%zu},\"contentChanges\":[{\"text\":\"%s\"}]", i + 2u, expected[i]);
        next = strstr(next, payload);
        assert(next);
    }
    assert(!strstr(next, "textDocument/didChange"));
    assert(!ev->popup_visible);
    free(log);
    test_path_join(path, sizeof(path), root, "saved-as.c");
    assert(wsap_ide_confirm_save_as(&ide, path));
    log = wait_log_contains(log_path, "saved-as.c");
    const char *closed = strstr(log, "textDocument/didClose");
    assert(closed && strstr(closed, uri));
    const char *opened = strstr(closed, "textDocument/didOpen");
    assert(opened && strstr(opened, "saved-as.c"));
    free(log);
    free(uri);
    wsap_ide_destroy(&ide);
}

static void test_rename_uses_typed_args(const char *root, const char *self_exe)
{
    char sample_path[PATH_MAX];
    test_path_join(sample_path, sizeof(sample_path), root, "rename.c");
    test_write_string(sample_path, SAMPLE_SOURCE);

    char log_path[PATH_MAX];
    test_path_join(log_path, sizeof(log_path), root, "rename-lsp.log");
    const char *args[] = { "--fake-lsp", log_path };
    wsap_lsp_client *client = NULL;
    assert(wsap_lsp_start(self_exe, args, 2u, root, NULL, &client));
    assert(client != NULL && wsap_lsp_is_alive(client));

    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.lsp_enabled = false;
    assert(wsap_ide_open_file(&ide, sample_path, 1u, 1u) != NULL);
    assert(wsap_ide_active_editor(&ide) != NULL);
    install_pool_client(&ide, client, root);

    wsap_modals_open(&ide, WSAP_MODAL_LSP_COMMANDS);
    select_payload(&ide, "editor::Rename");
    assert(wsap_modals_toggle_lsp_arguments_focus(&ide));
    snprintf(ide.lsp_args_query, sizeof(ide.lsp_args_query), "renamed_symbol");
    assert(wsap_modals_confirm(&ide, false));
    assert(ide.modal_kind == WSAP_MODAL_NONE);
    assert(ide.prompt_kind == WSAP_PROMPT_NONE);

    char *logged = wait_log_contains(log_path, "renamed_symbol");
    assert(strstr(logged, "textDocument/rename") != NULL);
    assert(strstr(logged, "\"newName\":\"renamed_symbol\"") != NULL);
    free(logged);

    /* Without typed arguments, Rename still opens the prompt. */
    wsap_modals_open(&ide, WSAP_MODAL_LSP_COMMANDS);
    select_payload(&ide, "editor::Rename");
    assert(!ide.lsp_args_focused);
    assert(ide.lsp_args_query[0] == '\0');
    assert(wsap_modals_confirm(&ide, false));
    assert(ide.modal_kind == WSAP_MODAL_PROMPT);
    assert(ide.prompt_kind == WSAP_PROMPT_RENAME_SYMBOL);
    wsap_modals_close(&ide);

    wsap_ide_restart_lsp(&ide);
    assert(ide.lsp == NULL);
    assert(ide.lsp_pool_active == WSAP_LSP_POOL_MAX);
    assert(ide.lsp_pool[0].primary == NULL);
    wsap_ide_destroy(&ide);
}

static void pump(wsap_lsp_client *client, int expected)
{
    for (int i = 0; i < 400; i++) {
        int count = wsap_lsp_poll(client);
        assert(count >= 0);
        expected -= count;
        if (expected <= 0) return;
        nanosleep(&(struct timespec){ 0, 5000000L }, NULL);
    }
    assert(0 && "Timed out waiting for mock language server responses");
}

static bool has_remote_symbol(const wsap_ide *ide)
{
    wui_tk_widget *row = ide->dock_left_list->first_child;
    for (wui_tk_widget *w = row ? row->first_child : NULL; w; w = w->next_sibling) {
        wui_tk_str text = wui_tk_widget_text(w);
        if (text.len >= 6 && !memcmp(text.data + text.len - 6, "remote", 6)) return true;
    }
    return false;
}

static void test_outline_delivery(const char *root, const char *self_exe)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.lsp_enabled = false;
    wsap_ide_build_ui(&ide);
    wui_tk_surface surface;
    wui_tk_surface_init(&surface, NULL, NULL);
    assert(wui_tk_surface_set_root(&surface, ide.ui_root));
    wui_tk_surface_resize(&surface, (wui_tk_vec2i){960, 540});
    wsap_ide_apply_theme(&ide, "One Dark");
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), root, "outline-wait.c");
    test_write_string(path, SAMPLE_SOURCE);
    assert(wsap_ide_open_file(&ide, path, 1, 1));
    test_path_join(path, sizeof(path), root, "outline-live.c");
    test_write_string(path, "//\n// é xyz\n");
    wsap_tab *second = wsap_ide_open_file(&ide, path, 1, 1);
    assert(second);
    wsap_lsp_client *client;
    const char *args[] = {"--fake-actions", "outline"};
    assert(wsap_lsp_start(self_exe, args, 2, root, NULL, &client));
    install_pool_client(&ide, client, ".");
    ide.lsp_pool[0].initialized = ide.lsp_initialized = true;
    ide.settings.lsp_enabled = true;

    /* A pending request for the first tab must not block the next tab. */
    wsap_ide_activate_tab(&ide, ide.active_pane, 0);
    wsap_ide_focus_dock_panel(&ide, WSAP_PANEL_OUTLINE);
    wsap_ide_activate_tab(&ide, ide.active_pane, 1);
    pump(client, 1);
    assert(has_remote_symbol(&ide));
    wsap_ide_focus_dock_panel(&ide, WSAP_PANEL_OUTLINE);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_OUTLINE_PANEL_OPEN_SELECTED_ENTRY, NULL));
    assert(wui_tk_widget_has_focus(&second->editor->widget));
    assert(wsap_cursors_primary_const(&second->editor->cursors)->head == strlen("//\n// é "));

    /* Discard a response that arrived after another edit. */
    assert(editor_document_insert(second->editor->doc, 0, " ", 1));
    assert(wsap_editor_view_notify_change(second->editor));
    wsap_panels_rebuild_for(&ide, WSAP_PANEL_OUTLINE);
    assert(!has_remote_symbol(&ide));
    assert(editor_document_insert(second->editor->doc, 0, " ", 1));
    assert(wsap_editor_view_notify_change(second->editor));
    pump(client, 1);
    assert(!has_remote_symbol(&ide));
    wui_tk_surface_tick(&surface, 100);
    wui_tk_surface_tick(&surface, 400);
    pump(client, 1);
    assert(has_remote_symbol(&ide));

    /* Variables of one declaration start at the same place, but are siblings. */
    test_path_join(path, sizeof(path), root, "outline-nested.c");
    test_write_string(path, "struct point { int x, y; } p;\n");
    assert(wsap_ide_open_file(&ide, path, 1, 1));
    wsap_panels_rebuild_for(&ide, WSAP_PANEL_OUTLINE);
    pump(client, 1);
    const char *names[] = {"point", "x", "y", "p"};
    const size_t depths[] = {0, 1, 1, 0};
    size_t rows = 0;
    for (wui_tk_widget *row = ide.dock_left_list->first_child; row; row = row->next_sibling, ++rows) {
        assert(rows < 4);
        size_t depth = 0;
        for (wui_tk_widget *w = row->first_child; w && !strcmp(w->impl.style_class, "ide-tree-guide");
             w = w->next_sibling) ++depth;
        wui_tk_str name = wui_tk_widget_text(row->last_child->prev_sibling);
        assert(depth == depths[rows] && name.len == strlen(names[rows]));
        assert(!memcmp(name.data, names[rows], name.len));
    }
    assert(rows == 4);
    wsap_ide_activate_tab(&ide, ide.active_pane, 1);
    pump(client, 1);
    assert(has_remote_symbol(&ide));

    wsap_ide_set_lsp_enabled(&ide, false);
    wui_tk_surface_tick(&surface, 500);
    wui_tk_surface_tick(&surface, 800);
    assert(!has_remote_symbol(&ide));
    assert(wui_tk_surface_finish(&surface));
    wsap_ide_destroy(&ide);
}

static void send_hover(wsap_editor_view *ev)
{
    ev->hover_has_sent = true;
    ev->hover_word_start = 0;
    ev->hover_word_end = 3;
    ev->on_hover_request(ev->cb_ud, ev, 0, 0, 0, 0, 3);
}

/* Returns the lines with a highlight of a four-letter word at column 0, as bits. */
static unsigned highlighted_lines(wui_tk_surface *surface, const wsap_editor_view *view, wui_tk_color accent)
{
    wui_tk_scene scene = {0};
    assert(wui_tk_surface_build_scene(surface, &scene) == WUI_TK_OK);
    wui_tk_rect2i body = wui_tk_widget_bounds(&view->widget);
    unsigned lines = 0;
    for (uint32_t i = 0; i < scene.op_count; i++) {
        const wui_tk_scene_op *op = &scene.ops[i];
        wui_tk_color c = op->color0;
        int line = (op->bounds_px.y - body.y - view->pad_y) / view->line_h;
        if (c.r == accent.r && c.g == accent.g && c.b == accent.b && c.a >= 20 && c.a <= 70 &&
            op->bounds_px.x + 1 >= body.x + view->gutter_w && op->bounds_px.height == view->line_h - 2 &&
            op->bounds_px.width >= 2 * view->cell_w && line >= 0 && line < 32) lines |= 1u << line;
    }
    wui_tk_scene_destroy(&scene);
    return lines;
}

static void on_highlight_init(const wsap_lsp_response *resp, void *data)
{
    assert(resp && !resp->has_error);
    ++*(int *)data;
}

/* Polls until the server answers. Until then, only the word at the caret is highlighted. */
static void await_highlights(wsap_ide *ide, wui_tk_surface *surface, wsap_editor_view *view,
                             uint64_t *now, unsigned caret_line)
{
    for (int i = 0; i < 400; i++) {
        wui_tk_surface_tick(surface, *now += 20);
        wsap_ide_poll_io(ide);
        if (view->doc_highlight_seen_valid && !view->doc_highlight_due_valid &&
            !view->doc_highlight_req_id) return;
        assert(highlighted_lines(surface, view, ide->theme->accent) == caret_line);
        nanosleep(&(struct timespec){ 0, 5000000L }, NULL);
    }
    assert(0 && "Timed out waiting for highlights");
}

/* The server always answers with the first word only. */
static void test_word_highlights(const char *root, const char *self_exe)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.lsp_enabled = false;
    wsap_ide_build_ui(&ide);
    wui_tk_surface surface;
    wui_tk_surface_init(&surface, NULL, NULL);
    wui_tk_css_sheet sheet = {0};
    assert(wsap_theme_build_css(ide.theme, "sans-serif", 14, &sheet));
    wui_tk_surface_set_sheet(&surface, &sheet);
    assert(wui_tk_surface_set_root(&surface, ide.ui_root));
    wui_tk_surface_resize(&surface, (wui_tk_vec2i){960, 540});
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), root, "words.c");
    test_write_string(path, "word\n\nword\n");
    wsap_tab *tab = wsap_ide_open_file(&ide, path, 1, 1);
    assert(tab && wsap_ide_active_editor(&ide) == tab->editor);
    wsap_editor_view *view = tab->editor;
    wui_tk_color accent = ide.theme->accent;
    assert(highlighted_lines(&surface, view, accent) == 5);

    wsap_lsp_client *client;
    const char *args[] = {"--fake-actions", "none"};
    assert(wsap_lsp_start(self_exe, args, 2, root, NULL, &client));
    int initialized = 0;
    assert(wsap_lsp_initialize(client, on_highlight_init, &initialized) > 0);
    pump(client, 1);
    assert(initialized == 1 && wsap_lsp_supports_document_highlight(client));
    install_pool_client(&ide, client, ".");
    ide.lsp_pool[0].initialized = ide.lsp_initialized = true;
    ide.settings.lsp_enabled = true;
    uint64_t now = 1000;
    /* The server knows the word at the caret, so the other word is another symbol. */
    await_highlights(&ide, &surface, view, &now, 1);
    assert(view->doc_highlight_count == 1);
    assert(highlighted_lines(&surface, view, accent) == 1);

    /* A move inside the word keeps the answer and sends no request. */
    uint64_t generation = view->doc_hl_gen;
    wsap_editor_view_set_caret(view, 0, 2);
    for (int i = 0; i < 10; i++) {
        assert(highlighted_lines(&surface, view, accent) == 1);
        wui_tk_surface_tick(&surface, now += 20);
        wsap_ide_poll_io(&ide);
    }
    assert(view->doc_hl_gen == generation && !view->doc_highlight_due_valid);

    /* The answer does not contain the word at the caret, so all equal words match. */
    wsap_editor_view_set_caret(view, 2, 0);
    await_highlights(&ide, &surface, view, &now, 4);
    assert(!view->doc_highlight_count && highlighted_lines(&surface, view, accent) == 5);
    wsap_editor_view_set_caret(view, 2, 3);
    for (int i = 0; i < 10; i++) {
        assert(highlighted_lines(&surface, view, accent) == 5);
        wui_tk_surface_tick(&surface, now += 20);
        wsap_ide_poll_io(&ide);
    }

    /* An error on the other word means that the server does not know it. */
    wsap_editor_view_set_caret(view, 0, 0);
    await_highlights(&ide, &surface, view, &now, 1);
    assert(highlighted_lines(&surface, view, accent) == 1);
    assert(editor_diagnostics_add(view->diagnostics, &(struct editor_diagnostic){
        .range = {6, 4}, .severity = EDITOR_SEVERITY_ERROR, .message = "unknown type name 'word'"}));
    assert(highlighted_lines(&surface, view, accent) == 5);

    /* Off the word, both highlights end. */
    wsap_editor_view_set_caret(view, 1, 0);
    wui_tk_surface_tick(&surface, now += 20);
    wsap_ide_poll_io(&ide);
    assert(!view->doc_highlight_count && !highlighted_lines(&surface, view, accent));
    wsap_ide_destroy(&ide);
    wui_tk_surface_destroy(&surface);
    wui_tk_css_sheet_destroy(&sheet);
}

static void test_doc_feature_delivery(const char *root, const char *self_exe)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.lsp_enabled = false;
    ide.settings.inlay_hints = false;
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), root, "feature-first.c");
    test_write_string(path, SAMPLE_SOURCE);
    wsap_tab *first = wsap_ide_open_file(&ide, path, 1, 1);
    test_path_join(path, sizeof(path), root, "feature-second.c");
    char long_source[32 * (sizeof(SAMPLE_SOURCE) - 1)];
    size_t length = 0;
    for (int i = 0; i < 32; ++i) {
        memcpy(long_source + length, SAMPLE_SOURCE, sizeof(SAMPLE_SOURCE) - 1);
        length += sizeof(SAMPLE_SOURCE) - 1;
    }
    test_write_file(path, long_source, length);
    wsap_tab *second = wsap_ide_open_file(&ide, path, 1, 1);
    assert(first && second && first != second);
    assert(editor_document_revision(first->editor->doc) == editor_document_revision(second->editor->doc));

    wsap_lsp_client *primary = NULL, *aux = NULL;
    const char *a[] = { "--fake-actions", "unsupported" };
    const char *b[] = { "--fake-actions", "auxiliary" };
    assert(wsap_lsp_start(self_exe, a, 2, root, NULL, &primary));
    assert(wsap_lsp_start(self_exe, b, 2, root, NULL, &aux));
    install_pool_client(&ide, primary, ".");
    wsap_lsp_pool_slot *slot = &ide.lsp_pool[0];
    slot->initialized = ide.lsp_initialized = true;
    slot->aux = ide.lsp_aux = aux;
    slot->aux_initialized = ide.lsp_aux_initialized = true;
    ide.settings.lsp_enabled = true;

    /* The two servers start with the same request number. Poll the old server first. */
    wsap_pane *pane = ide.active_pane;
    wsap_ide_activate_tab(&ide, pane, 0);
    send_hover(first->editor);
    wsap_ide_activate_tab(&ide, pane, 1);
    slot->initialized = ide.lsp_initialized = false;
    send_hover(second->editor);
    pump(primary, 1);
    assert(!first->editor->popup_visible && !second->editor->popup_visible);
    pump(aux, 1);
    assert(second->editor->popup_visible && !strcmp(second->editor->popup_text.text, "auxiliary"));
    wsap_editor_view_dismiss_hover(second->editor);
    send_hover(second->editor);
    wsap_editor_view_dismiss_hover(second->editor);
    pump(aux, 1);
    assert(!second->editor->popup_visible);

    send_hover(second->editor);
    second->editor->hover_word_start = 4;
    second->editor->hover_word_end = 7;
    second->editor->on_hover_request(second->editor->cb_ud, second->editor, 0, 4, 4, 4, 7);
    pump(aux, 1);
    assert(!second->editor->popup_visible);

    /* An old MethodNotFound response cannot disable the replacement server. */
    slot->initialized = ide.lsp_initialized = true;
    ide.settings.inlay_hints = true;
    wsap_ide_sync_settings(&ide);
    (void)wsap_ide_poll_io(&ide);
    assert(first->inlay_request.id > 0 && first->fold_request.id > 0);
    slot->initialized = ide.lsp_initialized = false;
    pump(primary, 4);
    assert(!slot->aux_no_inlay && !slot->aux_no_folding);
    ide.settings.inlay_hints = false;
    wsap_ide_sync_settings(&ide);
    ide.settings.inlay_hints = true;
    wsap_ide_sync_settings(&ide);
    (void)wsap_ide_poll_io(&ide);
    pump(aux, 4);
    assert(first->editor->inlay_hints.count == 1 && second->editor->inlay_hints.count == 1);
    assert(!strcmp(first->editor->inlay_hints.items[0].label, "first"));
    assert(!strcmp(second->editor->inlay_hints.items[0].label, "second"));
    assert(first->editor->fold_candidate_count == 1 && second->editor->fold_candidate_count == 1);
    assert(first->editor->fold_candidates[0].end_line == 2);
    assert(second->editor->fold_candidates[0].end_line == 3);

    /* Moving within the prefetched lines does not require a request. Crossing
     * the margin schedules a refresh only for the visible tab. */
    second->editor->scroll_y_lines = 3;
    (void)wsap_ide_poll_io(&ide);
    assert(!second->lsp_features_due_ms);
    second->editor->scroll_y_lines = 150;
    (void)wsap_ide_poll_io(&ide);
    assert(second->lsp_features_due_ms && !first->lsp_features_due_ms);
    ide.lsp_features_due_ms = second->lsp_features_due_ms = 1;
    (void)wsap_ide_poll_io(&ide);
    pump(aux, 1);
    assert(second->editor->inlay_hints.count == 1);
    assert(second->editor->inlay_hints.items[0].line > 0);
    assert(first->editor->inlay_hints.items[0].line == 0);
    second->editor->scroll_y_lines = 0;
    (void)wsap_ide_poll_io(&ide);
    assert(second->lsp_features_due_ms);
    ide.lsp_features_due_ms = second->lsp_features_due_ms = 1;
    (void)wsap_ide_poll_io(&ide);
    pump(aux, 1);
    assert(second->editor->inlay_hints.count == 1);
    assert(second->editor->inlay_hints.items[0].line == 0);

    /* Typing moves the hints. They stay until the server answers for the new text. */
    for (uint32_t typed = 0; typed < 3; typed++) {
        assert(editor_document_insert(second->editor->doc, 3 + typed, "s", 1));
        assert(wsap_editor_view_notify_change(second->editor));
        assert(second->editor->inlay_hints.count == 1);
        assert(second->editor->inlay_hints.items[0].byte_col == 4 + typed);
        assert(second->lsp_features_due_ms && !second->inlay_request.id);
    }
    assert(editor_document_replace(second->editor->doc, 3, 3, NULL, 0));
    wsap_editor_view_notify_change(second->editor);
    ide.lsp_features_due_ms = second->lsp_features_due_ms = 1;
    (void)wsap_ide_poll_io(&ide);
    pump(aux, 2);
    assert(second->editor->inlay_hints.count == 1);
    assert(second->editor->inlay_hints.items[0].byte_col == 3);

    send_hover(second->editor);
    assert(editor_document_replace(second->editor->doc, 0, 3, "let", 3));
    pump(aux, 1);
    assert(!second->editor->popup_visible);

    send_hover(second->editor);
    test_path_join(path, sizeof(path), root, "feature-renamed.c");
    assert(wsap_ide_confirm_save_as(&ide, path));
    pump(aux, 1);
    assert(!second->editor->popup_visible && !second->editor->inlay_hints.count);
    assert(!second->editor->fold_candidate_count);

    /* A reply must not revive a hidden feature or refer to a closed tab. */
    ide.settings.inlay_hints = false;
    wsap_ide_sync_settings(&ide);
    ide.settings.inlay_hints = true;
    wsap_ide_sync_settings(&ide);
    (void)wsap_ide_poll_io(&ide);
    wsap_ide_close_tab(&ide, pane, 0, true);
    ide.settings.inlay_hints = false;
    wsap_ide_sync_settings(&ide);
    pump(aux, 3);
    assert(!second->editor->inlay_hints.count);
    assert(second->editor->fold_candidate_count == 1);
    wsap_ide_set_lsp_enabled(&ide, false);
    assert(!second->editor->fold_candidate_count);
    wsap_ide_destroy(&ide);
}

static bool diagnostic_title_contains(const wui_tk_widget *view, const char *needle)
{
    wui_tk_str title = wui_tk_widget_text(view->first_child->first_child);
    size_t n = strlen(needle);
    for (size_t i = 0; i + n <= title.len; ++i) {
        if (!memcmp(title.data + i, needle, n)) return true;
    }
    return false;
}

static const char *problems_tooltip(wsap_ide *ide)
{
    int dock = wsap_ide_dock_of_panel(ide, WSAP_PANEL_PROBLEMS);
    assert(dock >= 0);
    wui_tk_widget *body = wsap_dock_body_for(ide, dock);
    assert(body && body->first_child);
    wui_tk_widget *tab = body->first_child->first_child;
    for (size_t i = 0; i < ide->dock_panel_count[dock]; ++i, tab = tab->next_sibling) {
        assert(tab);
        if (ide->dock_panels[dock][i] == WSAP_PANEL_PROBLEMS) return wui_tk_widget_tooltip(tab);
    }
    return NULL;
}

static void wait_for_checker(wsap_ide *ide)
{
    assert(ide->checker);
    for (int i = 0; i < 2000 && ide->checker; ++i) {
        (void)wsap_ide_poll_io(ide);
        nanosleep(&(struct timespec){0, 2000000L}, NULL);
    }
    assert(!ide->checker);
}

static void test_checker_task(const char *root, const char *self_exe)
{
    char project[PATH_MAX], source[PATH_MAX], path[PATH_MAX], json[PATH_MAX + 256];
    test_path_join(project, sizeof(project), root, "check-tasks");
    test_path_join(path, sizeof(path), project, ".zed");
    test_mkdir_p(path);
    test_path_join(source, sizeof(source), project, "open.c");
    test_write_string(source, "int x;\n");
    test_path_join(path, sizeof(path), project, "not open.h");
    test_write_string(path, "int y;\n");
    test_path_join(path, sizeof(path), root, "external.h");
    test_write_string(path, "int z;\n");
    test_path_join(path, sizeof(path), project, ".zed/tasks.json");
    int n = snprintf(json, sizeof(json), "[{\"command\":\"%s\",\"label\":\"Check code\","
        "\"args\":[\"--check-task\"],\"problem_matcher\":\"file:line\"}]", self_exe);
    assert(n > 0 && (size_t)n < sizeof(json));
    test_write_string(path, json);
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.lsp_enabled = false;
    ide.settings.trust_all_worktrees = false;
    wsap_ide_build_ui(&ide);
    wsap_ide_open_folder(&ide, project);
    assert(!ide.tasks.count && !ide.checker);
    assert(wsap_settings_add_trusted_path(&ide.settings, project));
    wsap_ide_reload_project_configs(&ide);
    assert(ide.tasks.count == 1 && ide.tasks.items[0].report_problems && !ide.checker);
    wsap_tab *tab = wsap_ide_open_file(&ide, source, 1, 1);
    assert(tab && tab->editor);
    struct editor_diagnostics *d = tab->editor->diagnostics;
    assert(editor_diagnostics_add(d, &(struct editor_diagnostic){.message = "local"}));
    assert(wsap_ide_run_task(&ide, 0));
    wait_for_checker(&ide);
    assert(wsap_tasks_last_index(&ide.tasks) == 0 && wsap_ide_active_tab(&ide) == tab);
    assert(!strcmp(problems_tooltip(&ide), "Problems (3)"));
    assert(ide.problems.counts[EDITOR_SEVERITY_WARNING] == 1 && editor_diagnostics_count(d) == 2);
    struct editor_diagnostic result;
    assert(editor_diagnostics_get(d, 1, &result) && !strcmp(result.source, "Check code"));
    assert(result.range.start == 4 && result.range.length == 1);
    test_path_join(path, sizeof(path), project, "failed");
    test_write_string(path, "");
    assert(wsap_dispatch_action(&ide, WSAP_ACT_TASK_RERUN, NULL));
    wait_for_checker(&ide);
    assert(strstr(ide.toast_text, "exited with 2") && editor_diagnostics_count(d) == 2);
    assert(unlink(path) == 0);
    test_path_join(path, sizeof(path), project, "fixed");
    test_write_string(path, "");
    assert(wsap_dispatch_action(&ide, WSAP_ACT_DIAGNOSTICS_TOGGLE_DIAGNOSTICS_REFRESH, NULL));
    assert(wsap_ide_run_task(&ide, 0));
    wait_for_checker(&ide);
    assert(!strcmp(problems_tooltip(&ide), "Problems (3)"));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_DIAGNOSTICS_TOGGLE_DIAGNOSTICS_REFRESH, NULL));
    assert(!strcmp(problems_tooltip(&ide), "Problems (1)") && editor_diagnostics_count(d) == 1);
    assert(unlink(path) == 0);
    assert(wsap_ide_run_task(&ide, 0));
    wait_for_checker(&ide);
    assert(wsap_ide_run_task(&ide, 0));
    wsap_ide_stop_workspace_checks(&ide);
    assert(!ide.checker && !ide.checker_batch && !ide.problems.size);
    assert(editor_diagnostics_count(d) == 1);
    wsap_ide_destroy(&ide);
}

static void test_closed_diagnostics(const char *root, const char *self_exe)
{
    char project[PATH_MAX], path[PATH_MAX], other[PATH_MAX], moved[PATH_MAX];
    test_path_join(project, sizeof(project), root, "check-workspace");
    test_mkdir_p(project);
    test_path_join(path, sizeof(path), project, "not open.c");
    test_path_join(other, sizeof(other), root, "unrelated.c");
    test_path_join(moved, sizeof(moved), project, "moved.c");
    test_write_string(path, "/* \xF0\x9F\x8C\x90 */ y\n");
    test_write_string(other, "int y;\n");
    char *uri = wsap_lsp_path_to_uri(path);
    char *outside = wsap_lsp_path_to_uri(other);
    wsap_ide ide;
    assert(uri && outside && wsap_ide_init(&ide, true));
    ide.settings.lsp_enabled = false;
    wsap_ide_build_ui(&ide);
    wsap_ide_open_folder(&ide, project);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_DIAGNOSTICS_DEPLOY, NULL));
    wui_tk_widget *view = wsap_ide_active_tab(&ide)->custom_root;
    size_t tabs = ide.active_pane->tab_count;
    wsap_lsp_client *client = NULL;
    const char *args[] = {"--fake-actions", "none"};
    assert(wsap_lsp_start(self_exe, args, 2, project, NULL, &client));
    install_pool_client(&ide, client, project);
    ide.lsp_pool[0].initialized = ide.lsp_initialized = ide.settings.lsp_enabled = true;
    wsap_lsp_slot_cb_ctx *ctx = &ide.lsp_pool_cb_ctx[0][0];
    wsap_lsp_diagnostic d = {.range = {{0, 9}, {0, 10}}, .severity = 1, .message = "unresolved y"};
    wsap_ide_lsp_diagnostics_cb(outside, &d, 1, ctx);
    assert(!strcmp(problems_tooltip(&ide), "Problems"));
    wsap_ide_lsp_diagnostics_cb(uri, &d, 1, ctx);
    wsap_ide_lsp_diagnostics_cb(uri, &d, 1, ctx);
    assert(ide.active_pane->tab_count == tabs);
    assert(!strcmp(problems_tooltip(&ide), "Problems (1)"));
    assert(!strcmp(wui_tk_label_text(ide.status_errors), "1"));
    assert(diagnostic_title_contains(view, "1 error, 0 warnings"));
    wui_tk_widget *card = view->last_child->first_child;
    assert(card && card == view->last_child->last_child);
    card->bounds = wui_tk_rect2i_make(0, 0, 240, 100);
    wui_tk_ui_event press = wui_tk_ui_event_pointer((wui_tk_pointer_event){
        .kind = WUI_TK_POINTER_PRESS, .button = WUI_TK_POINTER_BUTTON_SECONDARY,
    }, 1);
    press.data.pointer.pos = wui_tk_vec2i_make(5, 5);
    assert(wui_tk_widget_event(card, &press));
    assert(wsap_panels_invoke_menu(&ide, WSAP_ACT_EDITOR_COPY_DIAGNOSTIC_LOCATION));
    assert(!strcmp(ide.toast_text, "not open.c:1:10"));
    assert(ide.active_pane->tab_count == tabs);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_DIAGNOSTICS_TOGGLE_DIAGNOSTICS_REFRESH, NULL));
    wsap_ide_lsp_diagnostics_cb(uri, NULL, 0, ctx);
    assert(!strcmp(problems_tooltip(&ide), "Problems (1)"));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_DIAGNOSTICS_TOGGLE_DIAGNOSTICS_REFRESH, NULL));
    assert(!strcmp(problems_tooltip(&ide), "Problems"));
    wsap_ide_lsp_diagnostics_cb(uri, &d, 1, ctx);
    card = view->last_child->first_child;
    card->bounds = wui_tk_rect2i_make(0, 0, 240, 100);
    press.data.pointer.button = WUI_TK_POINTER_BUTTON_PRIMARY;
    assert(wui_tk_widget_event(card, &press));
    press.data.pointer.kind = WUI_TK_POINTER_RELEASE;
    assert(wui_tk_widget_event(card, &press));
    wsap_editor_view *ev = wsap_ide_active_editor(&ide);
    assert(ev && editor_diagnostics_count(ev->diagnostics) == 1);
    struct editor_diagnostic shown;
    assert(editor_diagnostics_get(ev->diagnostics, 0, &shown));
    assert(shown.range.start == 11 && shown.range.length == 1);
    assert(wsap_cursors_primary(&ev->cursors)->head == 11);
    assert(!strcmp(problems_tooltip(&ide), "Problems (1)"));
    wsap_ide_close_tab(&ide, ide.active_pane, ide.active_pane->active_index, true);
    assert(!strcmp(problems_tooltip(&ide), "Problems (1)"));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_DIAGNOSTICS_TOGGLE_DIAGNOSTICS_REFRESH, NULL));
    d.severity = 2;
    wsap_ide_lsp_diagnostics_cb(uri, &d, 1, ctx);
    wsap_ide_open_lsp_location(&ide, path, d.range.start);
    assert(diagnostic_title_contains(view, "1 error, 0 warnings"));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_DIAGNOSTICS_TOGGLE_DIAGNOSTICS_REFRESH, NULL));
    assert(diagnostic_title_contains(view, "0 errors, 1 warning"));
    wsap_ide_close_tab(&ide, ide.active_pane, ide.active_pane->active_index, true);
    assert(wsap_project_rename(ide.project, path, moved));
    assert(!strcmp(problems_tooltip(&ide), "Problems"));
    wsap_ide_lsp_diagnostics_cb(uri, &d, 1, ctx);
    assert(!strcmp(problems_tooltip(&ide), "Problems"));
    free(uri);
    uri = wsap_lsp_path_to_uri(moved);
    assert(uri);
    wsap_ide_lsp_diagnostics_cb(uri, &d, 1, ctx);
    assert(!strcmp(problems_tooltip(&ide), "Problems (1)"));
    wsap_ide_set_lsp_enabled(&ide, false);
    assert(!strcmp(problems_tooltip(&ide), "Problems"));
    assert(!ide.problems.size);
    free(uri);
    free(outside);
    wsap_ide_destroy(&ide);
}

static void test_diagnostic_refresh(const char *root, const char *self_exe)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.lsp_enabled = false;
    wsap_ide_build_ui(&ide);
    wui_tk_css_sheet sheet = {0};
    assert(wsap_theme_build_css(ide.theme, "sans-serif", 14, &sheet));
    wui_tk_surface surface;
    wui_tk_surface_init(&surface, NULL, NULL);
    wui_tk_surface_set_sheet(&surface, &sheet);
    assert(wui_tk_surface_set_root(&surface, ide.ui_root));
    wui_tk_surface_resize(&surface, (wui_tk_vec2i){1280, 560});
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), root, "problems.c");
    test_write_string(path, SAMPLE_SOURCE);
    char *uri = wsap_lsp_path_to_uri(path);
    wsap_tab *file = wsap_ide_open_file(&ide, path, 1, 1);
    assert(uri && file && file->editor);
    wsap_pane *left = ide.active_pane;
    assert(wsap_dispatch_action(&ide, WSAP_ACT_DIAGNOSTICS_DEPLOY, NULL));
    wui_tk_widget *a = wsap_ide_active_tab(&ide)->custom_root;
    wsap_ide_split_pane(&ide, WSAP_SPLIT_HORIZONTAL, false);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_DIAGNOSTICS_DEPLOY, NULL));
    wsap_pane *right = ide.active_pane;
    wui_tk_widget *b = wsap_ide_active_tab(&ide)->custom_root;
    assert(a && b && a != b && left != right);
    wui_tk_widget *list = b->last_child;
    wui_tk_widget *focus = b->first_child->last_child;
    wui_tk_widget_focus(focus);
    assert(wui_tk_widget_has_focus(focus));

    wsap_lsp_client *clients[2];
    const char *args[] = { "--fake-actions", "none" };
    for (int i = 0; i < 2; ++i)
        assert(wsap_lsp_start(self_exe, args, 2, root, NULL, &clients[i]));
    install_pool_client(&ide, clients[0], ".");
    ide.lsp_pool[0].initialized = ide.lsp_initialized = true;
    ide.lsp_pool[0].aux = ide.lsp_aux = clients[1];
    ide.lsp_pool[0].aux_initialized = ide.lsp_aux_initialized = true;
    ide.settings.lsp_enabled = true;
    wsap_lsp_slot_cb_ctx *primary = &ide.lsp_pool_cb_ctx[0][0];
    wsap_lsp_slot_cb_ctx *aux = &ide.lsp_pool_cb_ctx[0][1];
    wsap_lsp_slot_cb_ctx *related = &ide.lsp_pool_cb_ctx[1][0];
    assert(wsap_lsp_start(self_exe, args, 2, root, NULL, &ide.lsp_pool[1].primary));
    wsap_lsp_diagnostic errors[20];
    for (int i = 0; i < 20; ++i) errors[i] = (wsap_lsp_diagnostic){
        .range = { .end = {0, 3} }, .severity = 1, .source = "shared", .message = "test error",
    };
    wsap_lsp_diagnostic warning = errors[0];
    warning.severity = 2;
    warning.message = "test warning";
    wsap_ide_lsp_diagnostics_cb(uri, errors, 20, primary);
    wui_tk_surface_prepare(&surface);
    assert(wui_tk_widget_set_scroll_offset(list, (wui_tk_vec2i){0, 96}) == WUI_TK_OK);
    wsap_ide_lsp_diagnostics_cb(uri, &warning, 1, aux);
    wui_tk_surface_prepare(&surface);
    assert(wui_tk_widget_has_focus(focus) && wui_tk_widget_scroll_offset(list).y == 96);
    assert(ide.active_pane == right && right->tabs[1]->custom_root == b);
    assert(diagnostic_title_contains(a, "20 errors, 1 warning"));
    assert(diagnostic_title_contains(b, "20 errors, 1 warning"));
    assert(!strcmp(problems_tooltip(&ide), "Problems (21)"));
    assert(!strcmp(wui_tk_label_text(ide.status_errors), "20"));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_DIAGNOSTICS_DEPLOY, NULL));
    assert(wsap_ide_active_tab(&ide)->custom_root == b && b->last_child == list);
    assert(wui_tk_widget_has_focus(focus) && wui_tk_widget_scroll_offset(list).y == 96);

    assert(wsap_dispatch_action(&ide, WSAP_ACT_DIAGNOSTICS_TOGGLE_DIAGNOSTICS_REFRESH, NULL));
    wsap_ide_lsp_diagnostics_cb(uri, errors, 4, primary);
    wsap_ide_lsp_diagnostics_cb(uri, errors, 2, primary);
    wsap_ide_lsp_diagnostics_cb(uri, &warning, 1, related);
    wsap_ide_lsp_diagnostics_cb(uri, NULL, 0, aux);
    assert(editor_diagnostics_count(file->editor->diagnostics) == 21);
    assert(diagnostic_title_contains(a, "Paused"));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_DIAGNOSTICS_TOGGLE_DIAGNOSTICS_REFRESH, NULL));
    assert(editor_diagnostics_count(file->editor->diagnostics) == 3);
    assert(diagnostic_title_contains(a, "2 errors, 1 warning"));
    wsap_ide_lsp_diagnostics_cb(uri, NULL, 0, related);
    assert(editor_diagnostics_count(file->editor->diagnostics) == 2);
    assert(diagnostic_title_contains(a, "2 errors, 0 warnings"));
    assert(!strcmp(problems_tooltip(&ide), "Problems (2)"));
    wsap_ide_activate_tab(&ide, left, 0);
    wsap_ide_activate_dock_panel(&ide, WSAP_PANEL_DIAGNOSTICS);
    wsap_ide_set_zoom(&ide, true);
    wsap_ide_lsp_diagnostics_cb(uri, &warning, 1, aux);
    wsap_ide_set_zoom(&ide, false);
    int dock = wsap_ide_dock_of_panel(&ide, WSAP_PANEL_DIAGNOSTICS);
    wui_tk_widget *cards = wsap_dock_body_for(&ide, dock)->last_child->first_child;
    assert(cards->first_child && cards->first_child->next_sibling &&
           cards->first_child->next_sibling->next_sibling == cards->last_child);
    wsap_ide_lsp_diagnostics_cb(uri, NULL, 0, aux);
    wsap_modals_open(&ide, WSAP_MODAL_DIAGNOSTICS);
    assert(ide.picker_count == 2);
    strcpy(ide.modal_query, "test");
    ide.picker_selected = 1;
    wsap_ide_lsp_diagnostics_cb(uri, &warning, 1, aux);
    assert(!strcmp(ide.modal_query, "test") && ide.picker_count == 3 && ide.picker_selected == 1);
    wsap_modals_close(&ide);

    /* A pending report cannot survive an edit or an LSP shutdown. */
    assert(wsap_dispatch_action(&ide, WSAP_ACT_DIAGNOSTICS_TOGGLE_DIAGNOSTICS_REFRESH, NULL));
    wsap_ide_lsp_diagnostics_cb(uri, errors, 12, primary);
    assert(editor_document_replace(file->editor->doc, 0, 3, "let", 3));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_DIAGNOSTICS_TOGGLE_DIAGNOSTICS_REFRESH, NULL));
    assert(editor_diagnostics_count(file->editor->diagnostics) == 3);

    test_path_join(path, sizeof(path), root, "problems-renamed.c");
    assert(wsap_ide_confirm_save_as(&ide, path));
    wsap_ide_lsp_diagnostics_cb(uri, errors, 4, primary);
    assert(!editor_diagnostics_count(file->editor->diagnostics));
    assert(!strcmp(problems_tooltip(&ide), "Problems"));
    free(uri);
    uri = wsap_lsp_path_to_uri(path);
    assert(uri);
    wsap_ide_lsp_diagnostics_cb(uri, errors, 3, primary);
    assert(!strcmp(problems_tooltip(&ide), "Problems (3)"));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_DIAGNOSTICS_TOGGLE_DIAGNOSTICS_REFRESH, NULL));
    wsap_ide_lsp_diagnostics_cb(uri, errors, 12, primary);
    wsap_ide_set_lsp_enabled(&ide, false);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_DIAGNOSTICS_TOGGLE_DIAGNOSTICS_REFRESH, NULL));
    assert(!editor_diagnostics_count(file->editor->diagnostics));
    assert(diagnostic_title_contains(a, "0 errors, 0 warnings"));
    assert(!strcmp(problems_tooltip(&ide), "Problems"));
    assert(wui_tk_widget_has_focus(&file->editor->widget));
    assert(editor_diagnostics_add(file->editor->diagnostics,
                                  &(struct editor_diagnostic){ .message = "local" }));
    wsap_ide_refresh_diagnostics(&ide);
    assert(!strcmp(problems_tooltip(&ide), "Problems (1)"));
    wsap_ide_close_tab(&ide, left, 0, true);
    assert(!strcmp(problems_tooltip(&ide), "Problems"));
    assert(diagnostic_title_contains(b, "0 errors, 0 warnings"));
    free(uri);
    assert(wui_tk_surface_finish(&surface));
    wsap_ide_destroy(&ide);
    wui_tk_css_sheet_destroy(&sheet);
}

static wui_tk_widget *hierarchy_row(wui_tk_widget *widget, const char *name)
{
    const char *tip = wui_tk_widget_tooltip(widget);
    if (tip && !strncmp(tip, name, strlen(name))) return widget;
    for (wui_tk_widget *child = widget->first_child; child; child = child->next_sibling) {
        wui_tk_widget *row = hierarchy_row(child, name);
        if (row) return row;
    }
    return NULL;
}

static void test_call_preview(const char *root, const char *self_exe, bool incoming)
{
    char path[PATH_MAX], source[PATH_MAX];
    test_path_join(path, sizeof(path), root, "call target.c");
    test_write_string(path, SAMPLE_SOURCE);
    test_path_join(source, sizeof(source), root, "caller.c");
    test_write_string(source, "int caller(void);\n");
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.lsp_enabled = false;
    if (incoming) {
        wsap_tab *tab = wsap_ide_open_file(&ide, path, 1, 1);
        const char *call = strstr(SAMPLE_SOURCE, "add(1");
        assert(tab && editor_document_replace(tab->editor->doc,
               (size_t)(call - SAMPLE_SOURCE), 3, "live", 4));
    }
    assert(wsap_ide_open_file(&ide, source, 1, 1));
    char *uri = wsap_lsp_path_to_uri(path);
    const char *args[] = { "--fake-actions", uri };
    wsap_lsp_client *client = NULL;
    assert(wsap_lsp_start(self_exe, args, 2, root, NULL, &client));
    free(uri);
    install_pool_client(&ide, client, root);
    ide.lsp_pool[0].initialized = ide.lsp_initialized = true;
    ide.dock_right_body = wui_tk_column_new(NULL);
    ide.settings.right_dock_open = true;
    ide.dock_active_panel[WSAP_DOCK_RIGHT] = WSAP_PANEL_CALL_HIERARCHY;
    ide.call_hier_open = true;
    ide.call_hier_incoming = incoming;
    wsap_panels_rebuild_right(&ide);
    pump(client, 2);
    wui_tk_widget *row = hierarchy_row(ide.dock_right_body, "Edge");
    assert(row && hierarchy_row(ide.dock_right_body, "Root"));
    row->bounds = wui_tk_rect2i_make(0, 0, 340, 28);
    const char *tip = wui_tk_widget_tooltip(row);
    assert(strstr(tip, path) && strstr(tip, incoming ? ":6:12" : ":1:5"));
    wui_tk_ui_event hover = wui_tk_ui_event_pointer((wui_tk_pointer_event){
        .kind = WUI_TK_POINTER_MOTION, .pos = {4, 4} }, 10);
    wui_tk_widget_event(row, &hover);
    assert(ide.call_preview && !wsap_call_preview_poll(&ide, 10));
    for (int i = 0; i < 1000 && ide.call_preview; ++i) {
        wsap_call_preview_poll(&ide, 200);
        nanosleep(&(struct timespec){0, 1000000L}, NULL);
    }
    assert(!ide.call_preview);
    tip = wui_tk_widget_tooltip(row);
    assert(strstr(tip, incoming ? "› 6" : "› 1"));
    assert(strstr(tip, incoming ? "return live(1, 2)" : "int add(int a, int b)"));
    assert(!strcmp(editor_document_path(wsap_ide_active_editor(&ide)->doc), source));
    hover.data.pointer.kind = WUI_TK_POINTER_LEAVE;
    wui_tk_widget_event(row, &hover);
    hover.data.pointer.kind = WUI_TK_POINTER_MOTION;
    wui_tk_widget_event(row, &hover);
    assert(ide.call_preview);
    hover.data.pointer.kind = WUI_TK_POINTER_PRESS;
    hover.data.pointer.button = WUI_TK_POINTER_BUTTON_PRIMARY;
    assert(wui_tk_widget_event(row, &hover));
    assert(!ide.call_preview);
    hover.data.pointer.kind = WUI_TK_POINTER_RELEASE;
    assert(wui_tk_widget_event(row, &hover));
    wsap_editor_view *ev = wsap_ide_active_editor(&ide);
    assert(!strcmp(editor_document_path(ev->doc), path));
    assert(wsap_cursors_primary_const(&ev->cursors)->head ==
           (incoming ? (size_t)(strstr(SAMPLE_SOURCE, "add(1") - SAMPLE_SOURCE) : 4u));
    wui_tk_widget_destroy(ide.dock_right_body);
    ide.dock_right_body = NULL;
    wsap_ide_destroy(&ide);
}

static void test_vim_definition(const char *root, const char *self_exe)
{
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), root, "jump.c");
    const char *source = "/*é*/ add();\n    add();";
    test_write_string(path, source);
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.lsp_enabled = false;
    ide.settings.vim_mode = true;
    assert(wsap_ide_open_file(&ide, path, 2, 1));
    wsap_editor_view *ev = wsap_ide_active_editor(&ide);
    const uint64_t origin = (uint64_t)(strrchr(source, 'a') - source);
    wsap_cursors_set(&ev->cursors, origin, origin);
    char *uri = wsap_lsp_path_to_uri(path);
    const char *args[] = { "--fake-actions", uri };
    wsap_lsp_client *client = NULL;
    assert(wsap_lsp_start(self_exe, args, 2, root, NULL, &client));
    free(uri);
    install_pool_client(&ide, client, root);
    ide.lsp_pool[0].initialized = ide.lsp_initialized = true;
    wui_tk_ui_event text = wui_tk_ui_event_text("gd", 2, 0);
    assert(wui_tk_widget_event(&ev->widget, &text));
    pump(client, 1);
    /* UTF-16 column 6 follows seven bytes of UTF-8. */
    assert(wsap_cursors_primary_const(&ev->cursors)->head == 7);
    wui_tk_key_event control = { .key = WUI_TK_UI_KEY_CHAR, .text = 15,
                                 .mods = WUI_TK_UI_MOD_CTRL, .pressed = true };
    assert(wsap_ide_handle_key(&ide, &control));
    assert(wsap_cursors_primary_const(&ev->cursors)->head == origin);
    control.text = 9;
    assert(wsap_ide_handle_key(&ide, &control));
    assert(wsap_cursors_primary_const(&ev->cursors)->head == 7);
    assert(ide.nav_count == 2 && !editor_document_modified(ev->doc));
    wsap_ide_destroy(&ide);
}

static void test_edit_group(void)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    wsap_tab *tab = wsap_ide_open_new_file(&ide);
    wsap_editor_view *ev = tab->editor;
    const char *source = "😀x abc y";
    assert(editor_document_insert(ev->doc, 0, source, strlen(source)));
    uint64_t revision = editor_document_revision(ev->doc);
    wsap_cursors_set(&ev->cursors, 9, 6);
    const wsap_lsp_text_edit edits[] = {
        { .range = {{0, 8}, {0, 9}}, .new_text = "z" },
        { .range = {{0, 2}, {0, 3}}, .new_text = "first" },
        { .range = {{0, 0}, {0, 0}}, .new_text = "prefix " },
    };
    assert(wsap_dispatch_apply_lsp_edits(&ide, ev, edits, 3));
    assert(editor_document_revision(ev->doc) == revision + 1);
    char *text = editor_text_dup(editor_document_text(ev->doc), NULL);
    assert(!strcmp(text, "prefix 😀first abc z"));
    free(text);
    const struct wsap_cursor *cursor = wsap_cursors_primary_const(&ev->cursors);
    assert(cursor->anchor == 20 && cursor->head == 17);
    assert(editor_document_undo(ev->doc, NULL));
    text = editor_text_dup(editor_document_text(ev->doc), NULL);
    assert(!strcmp(text, source));
    free(text);
    const wsap_lsp_text_edit invalid[] = {
        { .range = {{0, 0}, {0, 1}}, .new_text = "invalid surrogate" },
        { .range = {{0, 2}, {0, 3}}, .new_text = "valid" },
    };
    revision = editor_document_revision(ev->doc);
    assert(!wsap_dispatch_apply_lsp_edits(&ide, ev, invalid, 2));
    assert(editor_document_revision(ev->doc) == revision && editor_document_can_redo(ev->doc));
    wsap_ide_destroy(&ide);
}

static void test_language_and_root(const char *root, const char *self_exe)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.lsp_enabled = false;
    char paths[2][PATH_MAX], dirs[2][PATH_MAX], logs[2][PATH_MAX];
    wsap_tab *tabs[2];
    wsap_lsp_client *clients[2];
    for (size_t i = 0; i < 2; ++i) {
        test_path_join(dirs[i], sizeof(dirs[i]), root, i ? "root-b" : "root-a");
        test_mkdir_p(dirs[i]);
        test_path_join(paths[i], sizeof(paths[i]), dirs[i], "example.c");
        test_path_join(logs[i], sizeof(logs[i]), dirs[i], "server.log");
        test_write_string(paths[i], "int n;");
        wsap_ide_open_folder(&ide, dirs[i]);
        tabs[i] = wsap_ide_open_file(&ide, paths[i], 1, 1);
        assert(tabs[i]);
        const char *args[] = { "--fake-lsp", logs[i] };
        assert(wsap_lsp_start(self_exe, args, 2, dirs[i], NULL, &clients[i]));
        wsap_lsp_pool_slot *slot = &ide.lsp_pool[i];
        slot->primary = clients[i];
        slot->initialized = true;
        slot->lang = strdup("c");
        slot->name = strdup("fake");
        slot->root = strdup(wsap_project_root_path(ide.project, i));
    }
    ide.settings.lsp_enabled = true;
    for (size_t i = 0; i < 2; ++i) {
        wsap_ide_activate_tab(&ide, ide.active_pane, i);
        assert(ide.lsp == clients[i]);
    }
    wsap_editor_view_insert_text(tabs[0]->editor, "A", 1);
    wsap_editor_view_insert_text(tabs[1]->editor, "B", 1);
    for (size_t i = 0; i < 2; ++i) {
        char *log = wait_log_contains(logs[i], "textDocument/didChange");
        assert(strstr(log, i ? "Bint n;" : "Aint n;"));
        assert(!strstr(log, i ? "root-a" : "root-b"));
        free(log);
    }
    char *uri = wsap_lsp_path_to_uri(paths[1]);
    wsap_lsp_diagnostic error = { .range = {{0, 0}, {0, 1}}, .severity = 1, .message = "example" };
    wsap_ide_lsp_diagnostics_cb(uri, &error, 1, &ide.lsp_pool_cb_ctx[0][0]);
    assert(!editor_diagnostics_count(tabs[1]->editor->diagnostics));
    wsap_ide_lsp_diagnostics_cb(uri, &error, 1, &ide.lsp_pool_cb_ctx[1][0]);
    assert(editor_diagnostics_count(tabs[1]->editor->diagnostics) == 1);
    wsap_ide_set_active_language(&ide, WSAP_LANG_PLAIN);
    assert(!ide.lsp && !editor_diagnostics_count(tabs[1]->editor->diagnostics));
    wsap_ide_lsp_diagnostics_cb(uri, &error, 1, &ide.lsp_pool_cb_ctx[1][0]);
    assert(!editor_diagnostics_count(tabs[1]->editor->diagnostics));
    char *closed = wait_log_contains(logs[1], "textDocument/didClose");
    free(closed);
    wsap_ide_set_active_language(&ide, WSAP_LANG_C);
    assert(ide.lsp == clients[1] && editor_document_modified(tabs[1]->editor->doc));
    free(uri);
    wsap_ide_destroy(&ide);
}

static void test_import_completion(const char *root, const char *self_exe)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.lsp_enabled = false;
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), root, "imports.c");
    const char *source = "# start\r\n😀 PatOld\r\n";
    test_write_string(path, source);
    wsap_tab *tab = wsap_ide_open_file(&ide, path, 1, 1);
    assert(tab);
    wsap_editor_view *ev = tab->editor;
    const char *args[] = {"--fake-actions", "imports"};
    wsap_lsp_client *client = NULL;
    assert(wsap_lsp_start(self_exe, args, 2, root, NULL, &client));
    install_pool_client(&ide, client, root);
    ide.lsp_pool[0].initialized = ide.lsp_initialized = true;
    size_t head = (size_t)(strstr(source, "Old") - source);
    for (int i = 0; i < 7; ++i) {
        wsap_cursors_set(&ev->cursors, head, head);
        wsap_dispatch_trigger_completion(&ide, 0, true);
        pump(client, 1);
        assert(ev->popup_visible && ev->popup_filtered_count == 6);
        assert(strstr(ev->popup_items[0].detail, "pathlib"));
        ev->popup_selected = i ? (size_t)i - 1 : 0;
        if (i == 5) assert(editor_document_insert(ev->doc, 0, "!", 1));
        uint64_t before = editor_document_revision(ev->doc);
        wui_tk_ui_event enter = wui_tk_ui_event_key((wui_tk_key_event){
            .key = WUI_TK_UI_KEY_ENTER, .pressed = true, .mods = i == 1 ? WUI_TK_UI_MOD_SHIFT : 0,
        }, 0);
        assert(wui_tk_widget_event(&ev->widget, &enter));
        char *text = editor_text_dup(editor_document_text(ev->doc), NULL);
        if (i <= 1) {
            const char *prefix = "from pathlib import Path\r\n# start\r\n😀 Path";
            assert(strncmp(text, prefix, strlen(prefix)) == 0);
            assert(!strcmp(text + strlen(prefix), i ? "\r\n# end\r\n" : "Old\r\n# end\r\n"));
            assert(wsap_cursors_primary_const(&ev->cursors)->head == strlen(prefix));
            assert(editor_document_revision(ev->doc) == before + 1);
        } else if (i == 6) {
            assert(strspn(text + head - 3, ".") == 300);
            assert(!strcmp(text + head - 3 + 300, "Old\r\n"));
        } else {
            assert(editor_document_revision(ev->doc) == before);
            assert(!strcmp(text + (i == 5), source));
        }
        free(text);
        if (i <= 1 || i == 5 || i == 6) assert(editor_document_undo(ev->doc, NULL));
        text = editor_text_dup(editor_document_text(ev->doc), NULL);
        assert(!strcmp(text, source));
        free(text);
    }
    wsap_cursors_set(&ev->cursors, head, head);
    wsap_dispatch_trigger_completion(&ide, 0, true);
    pump(client, 1);
    assert(wsap_editor_view_type(ev, "h", 1));
    assert(wsap_editor_view_popup_accept(ev, true));
    char *completed = editor_text_dup(editor_document_text(ev->doc), NULL);
    assert(!strcmp(completed, "from pathlib import Path\r\n# start\r\n😀 Path\r\n# end\r\n"));
    free(completed);
    wsap_ide_destroy(&ide);
}

static void test_completion_frames(const char *root, const char *self_exe)
{
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.lsp_enabled = false;
    wsap_ide_build_ui(&ide);
    wui_tk_surface surface;
    wui_tk_surface_init(&surface, NULL, NULL);
    assert(wui_tk_surface_set_root(&surface, ide.ui_root));
    wui_tk_surface_resize(&surface, (wui_tk_vec2i){960, 540});
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), root, "completion.c");
    test_write_string(path, "int x;");
    wsap_tab *tab = wsap_ide_open_file(&ide, path, 1, 1);
    assert(tab);
    const char *args[] = { "--fake-actions", "completion" };
    wsap_lsp_client *client = NULL;
    assert(wsap_lsp_start(self_exe, args, 2, root, NULL, &client));
    install_pool_client(&ide, client, root);
    ide.lsp_pool[0].initialized = ide.lsp_initialized = true;
    struct pollfd fd = { .fd = wsap_lsp_poll_fd(client), .events = POLLIN };
    /* Empty, open, dismiss, and cancel before the reply arrives. */
    for (int i = 0; i < 4; ++i) {
        int offset = i & 1;
        wsap_cursors_set(&tab->editor->cursors, offset, offset);
        wsap_dispatch_trigger_completion(&ide, 'i', false);
        if (i == 3) wsap_dispatch_cancel_lookups(&ide);
        (void)wui_tk_surface_take_frame_request(&surface);
        assert(poll(&fd, 1, 5000) == 1 && (fd.revents & POLLIN));
        bool changed = wsap_ide_poll_io(&ide);
        assert(tab->editor->popup_visible == (i == 1));
        assert(wui_tk_surface_frame_pending(&surface) == (i == 1 || i == 2));
        assert(changed == wui_tk_surface_frame_pending(&surface));
    }
    assert(wui_tk_surface_finish(&surface));
    wsap_ide_destroy(&ide);
}

static void test_command_origin(const char *root, const char *self_exe)
{
    char path[PATH_MAX], other[PATH_MAX];
    test_path_join(path, sizeof(path), root, "lookup.c");
    test_path_join(other, sizeof(other), root, "elsewhere.c");
    test_write_string(path, "int first;");
    test_write_string(other, "int second;");
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.lsp_enabled = false;
    wsap_tab *first = wsap_ide_open_file(&ide, path, 1, 1);
    wsap_tab *second = wsap_ide_open_file(&ide, other, 1, 1);
    assert(first && second);
    wsap_pane *pane = ide.active_pane;
    wsap_ide_activate_tab(&ide, pane, 0);
    char *uri = wsap_lsp_path_to_uri(other);
    const char *args[] = { "--fake-actions", uri };
    wsap_lsp_client *client = NULL;
    assert(wsap_lsp_start(self_exe, args, 2, root, NULL, &client));
    free(uri);
    install_pool_client(&ide, client, root);
    ide.lsp_pool[0].initialized = ide.lsp_initialized = true;

    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_HOVER, NULL));
    wsap_ide_activate_tab(&ide, pane, 1);
    pump(client, 1);
    assert(!second->editor->popup_visible && !first->editor->popup_visible);
    wsap_ide_activate_tab(&ide, pane, 0);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_SHOW_SIGNATURE_HELP, NULL));
    wsap_cursors_set(&first->editor->cursors, 1, 1);
    pump(client, 1);
    assert(!first->editor->popup_visible);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_GO_TO_DEFINITION_SPLIT, NULL));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_CANCEL, NULL));
    pump(client, 1);
    assert(ide.active_pane == pane && !wsap_ide_pane_at(&ide, 1));
    wsap_dispatch_trigger_completion(&ide, 0, true);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_CANCEL, NULL));
    pump(client, 1);
    assert(!first->editor->popup_visible);

    /* Requests in one window must survive commands in other windows. */
    wsap_dispatch_trigger_completion(&ide, 0, true);
    wsap_ide *windows = calloc(5, sizeof(*windows));
    assert(windows);
    for (size_t i = 0; i < 5; ++i) {
        assert(wsap_ide_init(&windows[i], true));
        assert(wsap_ide_open_new_file(&windows[i]));
        assert(wsap_dispatch_action(&windows[i], WSAP_ACT_EDITOR_SHOW_SIGNATURE_HELP, NULL));
    }
    pump(client, 1);
    assert(first->editor->popup_visible && first->editor->popup_item_count == 1);
    for (size_t i = 0; i < 5; ++i) wsap_ide_destroy(&windows[i]);
    free(windows);
    wsap_editor_view_popup_dismiss(first->editor);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_SHOW_SIGNATURE_HELP, NULL));
    pump(client, 1);
    assert(first->editor->popup_visible && strstr(first->editor->popup_title, "(1/2)"));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_SIGNATURE_HELP_NEXT, NULL));
    assert(strstr(first->editor->popup_title, "(2/2)"));
    wsap_editor_view_popup_dismiss(first->editor);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_GO_TO_DEFINITION_SPLIT, NULL));
    pump(client, 1);
    assert(ide.active_pane != pane && ide.active_pane->tab_count == 1);
    assert(!strcmp(wsap_ide_active_tab(&ide)->path, other));
    assert(wsap_cursors_primary_const(&wsap_ide_active_editor(&ide)->cursors)->head == 6);
    wsap_ide_destroy(&ide);
}

/* Runs the code action command against two servers, and delivers the primary's
 * response last. */
static void test_code_actions_of_both_servers(const char *root, const char *self_exe,
                                              const char *primary, const char *aux)
{
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), root, "actions.c");
    test_write_string(path, SAMPLE_SOURCE);
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.lsp_enabled = false;
    assert(wsap_ide_open_file(&ide, path, 1u, 1u));
    wsap_editor_view *ev = wsap_ide_active_editor(&ide);

    wsap_lsp_client *clients[2] = { NULL, NULL };
    const char *names[2] = { primary, aux };
    for (size_t i = 0u; i < 2u; i++) {
        const char *args[] = { "--fake-actions", names[i] };
        assert(wsap_lsp_start(self_exe, args, 2u, root, NULL, &clients[i]));
    }
    install_pool_client(&ide, clients[0], root);
    ide.lsp_pool[0].aux = ide.lsp_aux = clients[1];
    ide.lsp_pool[0].aux_initialized = ide.lsp_aux_initialized = true;
    ide.lsp_pool[0].initialized = ide.lsp_initialized = true;

    bool has_primary = strcmp(primary, "none") != 0, has_aux = strcmp(aux, "none") != 0;
    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_TOGGLE_CODE_ACTIONS, NULL));
    pump(clients[1], 1);
    assert(ev->popup_visible == has_aux && !ide.toast_text[0]);
    pump(clients[0], 1);
    assert(ev->popup_visible == (has_primary || has_aux));
    assert((strstr(ide.toast_text, "No code actions") != NULL) == !ev->popup_visible);
    assert(ev->popup_item_count == (size_t)has_primary + (size_t)has_aux || !ev->popup_visible);
    if (has_primary && has_aux) {
        assert(ev->popup_mode == WSAP_POPUP_CODE_ACTIONS && ev->popup_selected == 0u);
        assert(strcmp(ev->popup_items[0].label, aux) == 0);
        assert(strcmp(ev->popup_items[1].label, primary) == 0);

        /* A response that arrives after the menu closed does not reopen it. */
        assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_TOGGLE_CODE_ACTIONS, NULL));
        pump(clients[1], 1);
        assert(ev->popup_visible);
        wsap_editor_view_popup_dismiss(ev);
        pump(clients[0], 1);
        assert(!ev->popup_visible);
    }
    wsap_ide_destroy(&ide);
}

/* The preview shows what an action would do to open and closed files, without
 * changing them. Accepting the action then makes the same change. */
static void expect_buffer(const wsap_editor_view *ev, const char *expected)
{
    char *text = editor_text_dup(editor_document_text(ev->doc), NULL);
    assert(text && !strcmp(text, expected));
    free(text);
}

static void request_rename(wsap_ide *ide, const char *args, bool prompt)
{
    assert(wsap_dispatch_action(ide, WSAP_ACT_EDITOR_RENAME, args));
    pump(ide->lsp, 1);
    assert(ide->modal_kind == (prompt ? WSAP_MODAL_PROMPT : WSAP_MODAL_NONE));
}

static void test_rename_review(wsap_ide *ide, const char *open_path, const char *closed_path)
{
    wsap_editor_view *ev = wsap_ide_active_editor(ide);
    struct editor_document *doc = ev->doc;
    const char *both = "{\"name\":\"fruit\"}";
    const char *original = "/* x */ int a;\n";
    wsap_cursors_set(&ev->cursors, 12, 12);
    uint64_t rev = editor_document_revision(doc);
    size_t tabs = ide->active_pane->tab_count;
    request_rename(ide, "{\"name\":\"invalid\"}", false);
    request_rename(ide, both, true);
    wsap_modals_move_selection(ide, 1, 0);
    wsap_modals_close(ide);
    assert(!wsap_ide_find_editor_tab(ide, closed_path, NULL));
    assert(ide->active_pane->tab_count == tabs && rev == editor_document_revision(doc));
    expect_buffer(ev, original);

    request_rename(ide, both, true);
    test_write_string(closed_path, "int different;\n");
    assert(wsap_modals_confirm(ide, false));
    assert(ide->active_pane->tab_count == tabs && rev == editor_document_revision(doc));
    char *text = read_file_text(closed_path);
    assert(!strcmp(text, "int different;\n"));
    free(text);
    test_write_string(closed_path, "int b;\n");

    request_rename(ide, both, true);
    assert(editor_document_insert(doc, 0, "!", 1));
    assert(wsap_modals_confirm(ide, false));
    expect_buffer(ev, "!/* x */ int a;\n");
    assert(ide->active_pane->tab_count == tabs);
    assert(editor_document_undo(doc, NULL));

    request_rename(ide, both, true);
    editor_document_set_read_only(doc, true);
    assert(wsap_modals_confirm(ide, false));
    assert(ide->active_pane->tab_count == tabs);
    expect_buffer(ev, original);
    editor_document_set_read_only(doc, false);

    request_rename(ide, "{\"name\":\"single\"}", false);
    expect_buffer(ev, "/* x */ int fruit;\n");
    assert(editor_document_undo(doc, NULL));
    wsap_cursors_set(&ev->cursors, 13, 13);
    request_rename(ide, both, true);
    wsap_modals_move_selection(ide, 1, 0);
    assert(wsap_modals_confirm(ide, false));
    assert(ide->active_pane->tab_count == tabs + 1 && wsap_ide_active_editor(ide) == ev);
    wsap_tab *other = wsap_ide_find_editor_tab(ide, closed_path, NULL);
    assert(other && editor_document_modified(other->editor->doc));
    assert(wsap_cursors_primary_const(&ev->cursors)->head == 17);
    expect_buffer(ev, "/* x */ int fruit;\n");
    expect_buffer(other->editor, "int fruit;\n");
    text = read_file_text(open_path);
    assert(!strcmp(text, "int a;\n"));
    free(text);
    text = read_file_text(closed_path);
    assert(!strcmp(text, "int b;\n"));
    free(text);
    assert(editor_document_undo(doc, NULL) && editor_document_undo(other->editor->doc, NULL));
    expect_buffer(ev, original);
    expect_buffer(other->editor, "int b;\n");
    assert(!editor_document_modified(other->editor->doc));
    wsap_cursors_set(&ev->cursors, 12, 12);

    request_rename(ide, both, true);
    assert(editor_document_insert(other->editor->doc, 0, "!", 1));
    assert(wsap_modals_confirm(ide, false));
    expect_buffer(ev, original);
    expect_buffer(other->editor, "!int b;\n");
    assert(editor_document_undo(other->editor->doc, NULL));
}

static void test_workspace_edits(const char *root, const char *self_exe)
{
    char open_path[PATH_MAX], closed_path[PATH_MAX];
    test_path_join(open_path, sizeof(open_path), root, "actions.c");
    test_path_join(closed_path, sizeof(closed_path), root, "closed.c");
    test_write_string(open_path, "int a;\n");
    test_write_string(closed_path, "int b;\n");
    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    ide.settings.lsp_enabled = false;
    assert(wsap_project_add_root(ide.project, root));
    wsap_ide_build_ui(&ide);
    wui_tk_surface surface;
    wui_tk_surface_init(&surface, NULL, NULL);
    assert(wui_tk_surface_set_root(&surface, ide.ui_root));
    wui_tk_css_sheet sheet = { 0 };
    assert(wsap_theme_build_css(ide.theme, "sans-serif", 14, &sheet));
    wui_tk_surface_set_sheet(&surface, &sheet);
    wui_tk_surface_resize(&surface, wui_tk_vec2i_make(1280, 720));
    assert(wsap_ide_open_file(&ide, open_path, 1u, 1u));
    wsap_editor_view *ev = wsap_ide_active_editor(&ide);
    /* Unsaved text counts, because the action applies to it. */
    wsap_editor_view_insert_text(ev, "/* x */ ", 8u);

    char *folder = wsap_lsp_path_to_uri(root);
    const char *args[] = { "--fake-actions", folder };
    wsap_lsp_client *client = NULL;
    assert(folder && wsap_lsp_start(self_exe, args, 2u, root, NULL, &client));
    install_pool_client(&ide, client, root);
    ide.lsp_pool[0].initialized = ide.lsp_initialized = true;
    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_TOGGLE_CODE_ACTIONS, NULL));
    pump(client, 1);
    assert(ev->popup_visible);
    wui_tk_scene scene = { 0 };
    assert(wui_tk_surface_build_scene(&surface, &scene) == WUI_TK_OK);

    static const struct { enum wsap_row_kind kind; const char *text; } expected[] = {
        { WSAP_ROW_HEADER, "actions.c" }, { WSAP_ROW_ADDED, "// new" }, { WSAP_ROW_CONTEXT, "/* x */ int a;" },
        { WSAP_ROW_HEADER, "closed.c" }, { WSAP_ROW_ADDED, "// new" }, { WSAP_ROW_CONTEXT, "int b;" },
    };
    const struct wsap_change_preview *changes = &ev->item_preview.changes;
    assert(ev->item_preview.rect.width && changes->count == sizeof(expected) / sizeof(expected[0]));
    for (size_t i = 0u; i < changes->count; i++)
        assert(changes->rows[i].kind == expected[i].kind && !strcmp(changes->rows[i].text, expected[i].text));
    char *text = editor_text_dup(editor_document_text(ev->doc), NULL);
    char *closed = read_file_text(closed_path);
    assert(!strcmp(text, "/* x */ int a;\n") && !strcmp(closed, "int b;\n"));
    free(text);
    free(closed);

    assert(wsap_editor_view_popup_accept(ev, false));
    text = editor_text_dup(editor_document_text(ev->doc), NULL);
    closed = read_file_text(closed_path);
    assert(!strcmp(text, "// new\n/* x */ int a;\n") && !strcmp(closed, "// new\nint b;\n"));
    free(text);
    free(closed);
    assert(editor_document_undo(ev->doc, NULL));
    test_write_string(closed_path, "int b;\n");
    test_rename_review(&ide, open_path, closed_path);

    assert(wsap_dispatch_action(&ide, WSAP_ACT_EDITOR_ORGANIZE_IMPORTS, NULL));
    pump(client, 1);
    expect_buffer(ev, "// new\n/* x */ int a;\n");
    free(folder);
    wui_tk_scene_destroy(&scene);
    assert(wui_tk_surface_finish(&surface));
    wui_tk_css_sheet_destroy(&sheet);
    wsap_ide_destroy(&ide);
}

static void test_edit_edges(void)
{
    struct editor_document *doc = editor_document_create();
    assert(doc && editor_document_insert(doc, 0, "abc", 3));
    wsap_lsp_text_edit edit = { .new_text = "x" };
    assert(!wsap_lsp_plan_edits(editor_document_text(doc), &edit, 1, NULL, NULL));

    wsap_ide ide;
    assert(wsap_ide_init(&ide, true));
    wsap_editor_view *ev = wsap_ide_open_new_file(&ide)->editor;
    wsap_lsp_workspace_edit bad = {
        .entries = &(wsap_lsp_workspace_edit_entry){
            .uri = "http://invalid-scheme/file.c", .edits = &edit, .edit_count = 1,
        },
        .entry_count = 1,
    };
    struct wsap_change_preview preview = {0};
    wsap_preview_code_action(&ide, ev, &bad, &preview);
    assert(preview.count == 1 && strstr(preview.rows[0].text, "Cannot preview"));
    wsap_change_preview_clear(&preview);
    wsap_review_rename(&ide, ev, NULL);
    wsap_ide_destroy(&ide);
    editor_document_destroy(doc);
}

int main(int argc, char **argv)
{
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    if (argc >= 2 && !strcmp(argv[1], "--check-task")) {
        if (access("failed", F_OK) == 0) return 2;
        if (access("fixed", F_OK) == 0) return 0;
        puts("open.c:1:5: error: unused variable");
        puts("not open.h:1:5: warning: unused variable");
        puts("not open.h:1:5: warning: unused variable");
        puts("../external.h:1:5: error: outside");
        return 1;
    }
    if (argc >= 3 && strcmp(argv[1], "--fake-actions") == 0) {
        return fake_action_server(argv[2]);
    }
    if (argc >= 2 && strcmp(argv[1], "--fake-lsp") == 0) {
        return fake_lsp_server(argc >= 3 ? argv[2] : NULL);
    }
    char root[PATH_MAX];
    test_temp_dir_create(root, sizeof(root), "lsp-commands");
    test_env_isolate(root);

    char self_exe[PATH_MAX];
    assert(realpath(argv[0], self_exe) != NULL);

    test_workspace_edits(root, self_exe);
    test_call_preview(root, self_exe, true);
    test_call_preview(root, self_exe, false);
    test_highlighted_command_scale();
    test_focus_state();
    test_workspace_symbols_uses_typed_args(root);
    test_vim_definition(root, self_exe);
    test_edit_group();
    test_edit_edges();
    test_language_and_root(root, self_exe);
    test_command_origin(root, self_exe);
    test_completion_frames(root, self_exe);
    test_import_completion(root, self_exe);
    test_restart_clears_pool(root, self_exe);
    test_edit_notifications(root, self_exe);
    test_outline_delivery(root, self_exe);
    test_word_highlights(root, self_exe);
    test_doc_feature_delivery(root, self_exe);
    test_diagnostic_refresh(root, self_exe);
    test_closed_diagnostics(root, self_exe);
    test_checker_task(root, self_exe);
    test_rename_uses_typed_args(root, self_exe);
    test_code_actions_of_both_servers(root, self_exe, "Organize", "Fix");
    test_code_actions_of_both_servers(root, self_exe, "none", "Fix");
    test_code_actions_of_both_servers(root, self_exe, "none", "none");

    test_temp_dir_remove(root);
    printf("ui_lsp_commands_test: PASS\n");
    return 0;
}
