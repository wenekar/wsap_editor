#define _POSIX_C_SOURCE 200809L

#include "ui/recording/controls.h"
#include "ui/modals.h"

#include <inttypes.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

struct wsap_recording_export {
    pthread_t thread;
    atomic_bool done;
    const wui_tk_session *session;
    char *path;
    wui_tk_status result;
};

bool wsap_recording_pending(const wsap_ide *ide)
{
    /* A recording stopped before the first frame still owns its buffer. */
    return ide && wui_tk_session_get_stats(ide->timing_session).capacity != 0;
}

int wsap_recording_fit_status(wsap_ide *ide, int width)
{
    if (!ide->status_recording || wui_tk_widget_is_hidden(wui_tk_button_widget(ide->status_recording)))
        return 0;
    /* Leave room for the terminal button and line number on narrow windows. */
    float em = ide->settings.ui_font_size;
    bool compact = width > 0 && (float)width < 14.0f * em;
    bool recording = wui_tk_session_get_stats(ide->timing_session).recording;
    bool saving = ide->recording_export != NULL;
    const char *label = recording ? "REC" : "Save trace";
    if (saving) label = compact ? "..." : "Saving...";
    wui_tk_svg_icon_id icon = WUI_TK_SVG_NONE;
    if (compact && !saving) icon = recording ? WUI_TK_SVG_STOP : WUI_TK_SVG_SAVE;
    wui_tk_button_set_text(ide->status_recording, label);
    wui_tk_button_set_icon(ide->status_recording, icon);
    enum { padding = 5, gap = 4 };
    return (int)((recording || compact ? 2.0f : 5.5f) * em) + 2 * padding + gap;
}

static void update_button(wsap_ide *ide)
{
    if (!ide->status_recording) return;
    wui_tk_widget *widget = wui_tk_button_widget(ide->status_recording);
    wui_tk_session_stats stats = wui_tk_session_get_stats(ide->timing_session);
    wui_tk_widget_set_hidden(widget, !stats.capacity);
    if (!stats.capacity) return;
    bool saving = ide->recording_export != NULL;
    const char *name = saving ? "Saving performance recording" :
                       stats.recording ? "Stop and save performance recording" :
                                         "Save performance recording";
    wui_tk_widget_set_class(widget, stats.recording ? "ide-status-item recording" :
                                                     "ide-status-item active");
    wui_tk_widget_set_accessible_name(widget, name);
    wui_tk_widget_set_tooltip(widget, name);
    wui_tk_widget_set_disabled(widget, saving);
}

static void update_status(wsap_ide *ide, const char *message)
{
    update_button(ide);
    /* A toast already updates the full status bar, including its width. */
    if (message) wsap_ide_show_toast(ide, message, NULL);
    else wsap_ide_sync_statusbar_width(ide, ide->chrome_width);
}

void wsap_recording_build_status(wsap_ide *ide)
{
    ide->status_recording = wui_tk_button_new(ide->statusbar, "");
    if (!ide->status_recording) return;
    wui_tk_button_set_action_id(ide->status_recording, WSAP_ACT_DEV_STOP_AND_SAVE_PERFORMANCE_RECORDING);
    update_status(ide, NULL);
}

void wsap_recording_start(wsap_ide *ide)
{
    if (wsap_recording_pending(ide)) return;
    if (wui_tk_session_start(ide->timing_session, 0) != WUI_TK_OK) {
        wsap_ide_show_toast(ide, "Could not start performance recording", NULL);
        return;
    }
    update_status(ide, "Recording timings. Use the status bar to stop and save.");
}

static const char *recording_directory(void)
{
    const char *home = getenv("HOME");
#ifdef _WIN32
    if (!home || !*home) home = getenv("USERPROFILE");
#endif
    return home;
}

void wsap_recording_request_save(wsap_ide *ide, bool quit_after_save)
{
    if (ide->recording_export || ide->prompt_kind == WSAP_PROMPT_SAVE_RECORDING ||
        !wsap_recording_pending(ide)) return;
    wui_tk_session_stop(ide->timing_session);
    wui_tk_session_stats stats = wui_tk_session_get_stats(ide->timing_session);
    char summary[128];
    if (stats.dropped) {
        snprintf(summary, sizeof(summary), "Recording stopped. Dropped %" PRIu64 " older %s.",
                 stats.dropped, stats.dropped == 1 ? "event" : "events");
    } else {
        snprintf(summary, sizeof(summary), "Recording stopped. %zu %s ready to save.",
                 stats.count, stats.count == 1 ? "event" : "events");
    }
    update_status(ide, summary);
    char name[64] = "session.wui.json";
    time_t now = time(NULL);
    struct tm local;
#ifdef _WIN32
    if (!localtime_s(&local, &now))
#else
    if (localtime_r(&now, &local))
#endif
        strftime(name, sizeof(name), "session-%Y%m%d-%H%M%S.wui.json", &local);
    char *suggestion = wsap_project_resolve_path(recording_directory(), name);
    ide->quit_after_recording_save = quit_after_save;
    wsap_modals_open_prompt(ide, WSAP_PROMPT_SAVE_RECORDING, "Save Performance Recording",
                            suggestion ? suggestion : name);
    free(suggestion);
}

static void *save_worker(void *arg)
{
    struct wsap_recording_export *job = arg;
    job->result = wui_tk_session_save(job->session, job->path);
    atomic_store_explicit(&job->done, true, memory_order_release);
    return NULL;
}

bool wsap_recording_save(wsap_ide *ide, const char *path)
{
    wui_tk_session_stats stats = wui_tk_session_get_stats(ide->timing_session);
    if (!stats.capacity || stats.recording || ide->recording_export) return false;
    if (!path || !*path) {
        ide->quit_after_recording_save = false;
        wsap_ide_show_toast(ide, "Enter a new file path to save the recording", NULL);
        return false;
    }
    struct wsap_recording_export *job = calloc(1, sizeof(*job));
    if (job) {
        job->path = wsap_project_resolve_path(recording_directory(), path);
        job->session = ide->timing_session;
        atomic_init(&job->done, false);
        if (job->path && pthread_create(&job->thread, NULL, save_worker, job) == 0) {
            ide->recording_export = job;
            update_status(ide, NULL);
            return true;
        }
        free(job->path);
        free(job);
    }
    ide->quit_after_recording_save = false;
    wsap_ide_show_toast(ide, "Could not start the save. Click the status button to retry.", NULL);
    return false;
}

void wsap_recording_join(wsap_ide *ide)
{
    struct wsap_recording_export *job = ide->recording_export;
    if (!job) return;
    pthread_join(job->thread, NULL);
    ide->recording_export = NULL;
    free(job->path);
    free(job);
}

bool wsap_recording_poll(wsap_ide *ide)
{
    struct wsap_recording_export *job = ide->recording_export;
    if (!job || !atomic_load_explicit(&job->done, memory_order_acquire)) return false;
    bool saved = job->result == WUI_TK_OK;
    bool quit = saved && ide->quit_after_recording_save;
    ide->quit_after_recording_save = false;
    char message[sizeof(ide->toast_text)];
    if (saved) {
        snprintf(message, sizeof(message), "Saved performance recording to %s", job->path);
    } else {
        snprintf(message, sizeof(message), "Could not create %s. Choose a new writable file.", job->path);
    }
    wsap_recording_join(ide);
    if (saved) wui_tk_session_clear(ide->timing_session);
    update_status(ide, message);
    if (quit) wsap_ide_request_quit(ide);
    return true;
}

static void discard(void *ud)
{
    wsap_ide *ide = ud;
    if (ide->recording_export) return;
    wui_tk_session_clear(ide->timing_session);
    update_status(ide, "Discarded performance recording");
}

void wsap_recording_request_discard(wsap_ide *ide)
{
    if (ide->recording_export || !wsap_recording_pending(ide)) return;
    wsap_modals_confirm_action(ide, "Discard Performance Recording",
                               "Discard the unsaved recording and all its samples?",
                               "Discard", discard, ide);
}
