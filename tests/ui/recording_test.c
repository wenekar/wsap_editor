#define _POSIX_C_SOURCE 200809L
#ifdef NDEBUG
#undef NDEBUG
#endif

#include <assert.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <wui_tk/session_spi.h>
#include <yyjson.h>

#include "editor/document.h"
#include "ui/dispatch.h"
#include "ui/modals.h"
#include "ui/panels.h"
#include "ui/recording/controls.h"
#include "../test_support.h"

static void init(wsap_ide *ide)
{
    assert(wsap_ide_init(ide, false));
    ide->settings.lsp_enabled = false;
    ide->timing_session = wui_tk_session_create();
    assert(ide->timing_session);
    wsap_ide_build_ui(ide);
    assert(ide->status_recording);
}

static void destroy(wsap_ide *ide)
{
    wui_tk_session *session = ide->timing_session;
    wsap_ide_destroy(ide);
    wui_tk_session_destroy(session);
}

struct feedback {
    const wui_tk_host_observer *observer;
    uint64_t token;
};

static struct feedback begin_frame(wsap_ide *ide)
{
    const wui_tk_host_observer *observer = wui_tk_session_observer(ide->timing_session);
    wui_tk_session_track track;
    wui_tk_session_attach(&track, observer);
    assert(wui_tk_session_track_begin(&track) == ide->timing_session);
    uint64_t token = observer->begin_present(observer->userdata);
    assert(token);
    wui_tk_session_frame_end(ide->timing_session, true);
    return (struct feedback){ observer, token };
}

static void *deliver_feedback(void *arg)
{
    const struct feedback *frame = arg;
    uint64_t now = wui_tk_time_now_ns();
    frame->observer->on_presented(frame->observer->userdata, &(wui_tk_host_presentation){
        .token = frame->token, .presented_ns = now, .received_ns = now, .refresh_ns = 16666667
    });
    return NULL;
}

static size_t record_frame(wsap_ide *ide)
{
    struct feedback frame = begin_frame(ide);
    deliver_feedback(&frame);
    wui_tk_session_stats stats = wui_tk_session_get_stats(ide->timing_session);
    assert(stats.recording && stats.count > 0);
    return stats.count;
}

static void check_controls(wsap_ide *ide, bool pending)
{
    bool saving = ide->recording_export != NULL;
    assert(wsap_recording_pending(ide) == pending);
    wui_tk_widget *button = wui_tk_button_widget(ide->status_recording);
    assert(wui_tk_widget_is_hidden(button) == !pending);
    wsap_app_menu menu;
    wsap_panels_build_app_menu(ide, WSAP_APP_MENU_COUNT - 1, &menu);
    unsigned found = 0;
    for (int i = 0; i < menu.count; ++i) {
        wui_tk_menu_item *item = &menu.items[i];
        bool disabled = (item->flags & WUI_TK_LIST_ITEM_DISABLED) != 0;
        switch (item->action) {
        case WSAP_ACT_DEV_START_PERFORMANCE_RECORDING:
            assert(disabled == pending);
            found |= 1u;
            break;
        case WSAP_ACT_DEV_STOP_AND_SAVE_PERFORMANCE_RECORDING:
        case WSAP_ACT_DEV_DISCARD_PERFORMANCE_RECORDING:
            assert(disabled == (!pending || saving));
            found |= item->action == WSAP_ACT_DEV_STOP_AND_SAVE_PERFORMANCE_RECORDING ? 2u : 4u;
            break;
        }
    }
    assert(found == 7u);
}

static void palette(wsap_ide *ide, const char *name)
{
    wsap_modals_open(ide, WSAP_MODAL_COMMAND_PALETTE);
    for (size_t i = 0; i < ide->picker_count; ++i) {
        if (strcmp(ide->picker_items[i].payload, name)) continue;
        ide->picker_selected = i;
        assert(wsap_modals_confirm(ide, false));
        return;
    }
    assert(!"Command missing from the palette");
}

static void submit(wsap_ide *ide, const char *path)
{
    assert(ide->prompt_kind == WSAP_PROMPT_SAVE_RECORDING);
    assert(strstr(wui_tk_input_text(ide->modal_input), ".wui.json"));
    wui_tk_input_set_text(ide->modal_input, path);
    assert(wsap_modals_confirm(ide, false));
    assert(ide->recording_export && !ide->quit_requested);
    assert(wsap_ide_poll_delay_ms(ide, 1) == WSAP_IDE_POLL_MS);
    check_controls(ide, true);
}

static void finish(wsap_ide *ide)
{
    for (int i = 0; i < 2000 && ide->recording_export; ++i) {
        wsap_ide_poll_io(ide);
        if (ide->recording_export) nanosleep(&(struct timespec){0, 1000000}, NULL);
    }
    assert(!ide->recording_export);
}

static size_t check_trace(const char *path)
{
    yyjson_doc *doc = yyjson_read_file(path, 0, NULL, NULL);
    assert(doc);
    yyjson_val *events = yyjson_obj_get(yyjson_doc_get_root(doc), "traceEvents");
    size_t count = yyjson_arr_size(events);
    assert(count > 0);
    yyjson_doc_free(doc);
    return count;
}

static void test_save_retry(const char *root)
{
    wsap_ide ide;
    init(&ide);
    check_controls(&ide, false);
    /* At this width the language label fits only when the recording button is hidden. */
    assert(wsap_ide_open_new_file(&ide));
    ide.chrome_width = 530;
    wsap_ide_sync_statusbar_width(&ide, ide.chrome_width);
    assert(ide.status_lang_btn && !wui_tk_widget_is_hidden(ide.status_lang_btn));
    bool overlay = ide.show_fps;
    palette(&ide, "dev::StartPerformanceRecording");
    check_controls(&ide, true);
    assert(wui_tk_widget_is_hidden(ide.status_lang_btn));
    size_t count = record_frame(&ide);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_DEV_START_PERFORMANCE_RECORDING, NULL));
    assert(wui_tk_session_get_stats(ide.timing_session).count == count);
    palette(&ide, "dev::StopAndSavePerformanceRecording");
    assert(ide.prompt_kind == WSAP_PROMPT_SAVE_RECORDING);
    assert(!wui_tk_session_get_stats(ide.timing_session).recording);
    wui_tk_input_set_text(ide.modal_input, "chosen.wui.json");
    assert(wsap_dispatch_action(&ide, WSAP_ACT_DEV_STOP_AND_SAVE_PERFORMANCE_RECORDING, NULL));
    assert(!strcmp(wui_tk_input_text(ide.modal_input), "chosen.wui.json"));
    wsap_modals_close(&ide);
    check_controls(&ide, true);
    assert(strstr(ide.last_status_msg, "Recording stopped"));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_DEV_START_PERFORMANCE_RECORDING, NULL));
    assert(!wui_tk_session_get_stats(ide.timing_session).recording);
    assert(wui_tk_session_get_stats(ide.timing_session).count == count);

    char path[PATH_MAX];
    test_path_join(path, sizeof(path), root, "existing.wui.json");
    test_write_string(path, "retain me");
    assert(wsap_panels_invoke_menu(&ide, WSAP_ACT_DEV_STOP_AND_SAVE_PERFORMANCE_RECORDING));
    submit(&ide, path);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_DEV_DISCARD_PERFORMANCE_RECORDING, NULL));
    assert(wsap_dispatch_action(&ide, WSAP_ACT_DEV_START_PERFORMANCE_RECORDING, NULL));
    assert(ide.modal_kind == WSAP_MODAL_NONE);
    wsap_ide_request_quit(&ide);
    assert(ide.quit_after_recording_save && !ide.quit_requested);
    finish(&ide);
    check_controls(&ide, true);
    assert(!ide.quit_after_recording_save && !ide.quit_requested);
    assert(wui_tk_session_get_stats(ide.timing_session).count == count);
    FILE *fp = fopen(path, "rb");
    char data[16] = {0};
    assert(fp && fread(data, 1, sizeof(data), fp) == strlen("retain me"));
    assert(!strcmp(data, "retain me"));
    fclose(fp);

    const char *home = getenv("HOME");
    const char *relative = "timing \xc3\xa9 1.wui.json";
    test_path_join(path, sizeof(path), home, relative);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_DEV_STOP_AND_SAVE_PERFORMANCE_RECORDING, NULL));
    assert(!strncmp(wui_tk_input_text(ide.modal_input), home, strlen(home)));
    submit(&ide, relative);
    assert(wui_tk_widget_is_hidden(ide.status_lang_btn));
    finish(&ide);
    assert(!wui_tk_widget_is_hidden(ide.status_lang_btn));
    assert(check_trace(path) == count);
    check_controls(&ide, false);
    assert(ide.show_fps == overlay && !ide.quit_requested);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_DEV_START_PERFORMANCE_RECORDING, NULL));
    count = record_frame(&ide);
    palette(&ide, "dev::DiscardPerformanceRecording");
    wsap_modals_close(&ide);
    assert(wui_tk_session_get_stats(ide.timing_session).recording);
    assert(wui_tk_session_get_stats(ide.timing_session).count == count);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_DEV_DISCARD_PERFORMANCE_RECORDING, NULL));
    assert(wui_tk_widget_is_hidden(ide.status_lang_btn));
    assert(wsap_modals_confirm(&ide, false));
    assert(!wui_tk_widget_is_hidden(ide.status_lang_btn));
    check_controls(&ide, false);
    check_trace(path);

    /* A tiny ring forces eviction without relying on frame rate or input timing. */
    assert(wui_tk_session_start(ide.timing_session, 1) == WUI_TK_OK);
    assert(record_frame(&ide) == 1);
    assert(wui_tk_session_get_stats(ide.timing_session).dropped > 0);
    assert(wsap_dispatch_action(&ide, WSAP_ACT_DEV_STOP_AND_SAVE_PERFORMANCE_RECORDING, NULL));
    wsap_modals_close(&ide);
    assert(strstr(ide.last_status_msg, "Dropped"));
    destroy(&ide);
}

static void test_quit(const char *root)
{
    wsap_ide ide;
    init(&ide);
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), root, "unsaved.txt");
    test_write_string(path, "keep this");
    wsap_tab *tab = wsap_ide_open_file(&ide, path, 0, 0);
    assert(tab && editor_document_insert(tab->editor->doc, 0, "draft", 5));
    assert(wsap_panels_invoke_menu(&ide, WSAP_ACT_DEV_START_PERFORMANCE_RECORDING));
    record_frame(&ide);
    wsap_ide_request_quit(&ide);
    assert(!ide.quit_requested && !ide.pending_close_tab);
    assert(wsap_modals_confirm(&ide, true));
    assert(ide.pending_close_tab == tab);
    wsap_modals_close(&ide);
    assert(!ide.quit_requested && wui_tk_session_get_stats(ide.timing_session).recording);
    wsap_ide_request_quit(&ide);
    assert(wsap_modals_confirm(&ide, false));
    assert(ide.prompt_kind == WSAP_PROMPT_SAVE_RECORDING);
    wsap_modals_close(&ide);
    assert(!ide.quit_requested && !ide.quit_after_recording_save);
    check_controls(&ide, true);

    wsap_ide_request_quit(&ide);
    assert(wsap_modals_confirm(&ide, false));
    submit(&ide, path);
    finish(&ide);
    assert(!ide.quit_requested && !ide.pending_close_tab && wsap_ide_has_dirty_tabs(&ide));
    check_controls(&ide, true);
    test_path_join(path, sizeof(path), root, "quit.wui.json");
    wsap_ide_request_quit(&ide);
    assert(wsap_modals_confirm(&ide, false));
    submit(&ide, path);
    finish(&ide);
    check_trace(path);
    check_controls(&ide, false);
    assert(!ide.quit_requested && ide.pending_close_tab == tab);
    assert(wsap_modals_confirm(&ide, true));
    assert(ide.quit_requested);
    destroy(&ide);
}

static void test_shutdown_during_save(const char *root)
{
    wsap_ide ide;
    init(&ide);
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), root, "shutdown.wui.json");
    assert(wsap_dispatch_action(&ide, WSAP_ACT_DEV_START_PERFORMANCE_RECORDING, NULL));
    for (int i = 0; i < 512; ++i) record_frame(&ide);
    wui_tk_session_set_live(ide.timing_session, true);
    struct feedback late = begin_frame(&ide);
    size_t count = wui_tk_session_get_stats(ide.timing_session).count;
    assert(wsap_dispatch_action(&ide, WSAP_ACT_DEV_STOP_AND_SAVE_PERFORMANCE_RECORDING, NULL));
    submit(&ide, path);
    /* Display feedback may still update live timings after the export freezes. */
    pthread_t presenter;
    assert(pthread_create(&presenter, NULL, deliver_feedback, &late) == 0);
    wsap_ide_request_quit(&ide);
    assert(!ide.quit_requested && ide.quit_after_recording_save);
    assert(pthread_join(presenter, NULL) == 0);
    assert(wui_tk_session_get_timing(ide.timing_session).has_present_screen);
    assert(wui_tk_session_get_stats(ide.timing_session).count == count);
    destroy(&ide);
    assert(check_trace(path) == count);
}

int main(void)
{
    char root[PATH_MAX];
    test_temp_dir_create(root, sizeof(root), "recording");
    test_env_isolate(root);
    test_save_retry(root);
    test_quit(root);
    test_shutdown_during_save(root);
    test_temp_dir_remove(root);
    return 0;
}
