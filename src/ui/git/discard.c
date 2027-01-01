#define _POSIX_C_SOURCE 200809L
#include "ui/git/discard.h"
#include "ui/panels.h"
#include "ui/review.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct discard_review {
    wsap_ide *ide;
    struct wsap_git_changes changes;
    bool trash;
};

static void release_review(void *data)
{
    struct discard_review *review = data;
    wsap_git_changes_clear(&review->changes);
    free(review);
}

static void describe(void *data, size_t index, char *label, size_t capacity)
{
    const struct discard_review *review = data;
    snprintf(label, capacity, "%s", review->changes.paths[index]);
}

static bool preview(void *data, size_t index, struct wsap_diff_file *file)
{
    const struct discard_review *review = data;
    struct wsap_diff diff = {0};
    const char *path = review->changes.paths[index];
    bool ok = wsap_git_load_file_diff(review->ide->git, path, false, &diff) == WSAP_GIT_OK &&
              diff.file_count == 1;
    if (ok) {
        *file = diff.files[0];
        diff.files[0] = (struct wsap_diff_file){0};
    }
    wsap_diff_clear(&diff);
    return ok;
}

static bool still_current(const struct discard_review *review)
{
    struct wsap_git_changes current;
    const struct wsap_git_changes *expected = &review->changes;
    if (wsap_git_list_changes(review->ide->git, review->trash, &current) != WSAP_GIT_OK) return false;
    bool ok = expected->count == current.count && expected->version == current.version;
    for (size_t i = 0; ok && i < current.count; ++i)
        ok = !strcmp(current.paths[i], expected->paths[i]);
    wsap_git_changes_clear(&current);
    return ok;
}

static void apply(void *data, size_t index)
{
    (void)index;
    struct discard_review *review = data;
    wsap_ide *ide = review->ide;
    const struct wsap_git_changes *set = &review->changes;
    if (!still_current(review)) {
        wsap_ide_show_toast(ide, "The working tree or index changed. Review the files again.", NULL);
    } else if (review->trash) {
        size_t moved = wsap_project_trash_files(ide->project, wsap_git_workdir(ide->git),
                                                set->paths, set->count);
        char message[180];
        if (moved == set->count)
            snprintf(message, sizeof(message), "Moved %zu untracked %s to Trash", moved,
                     moved == 1 ? "file" : "files");
        else
            snprintf(message, sizeof(message), "Trash failed. Moved %zu of %zu files.", moved, set->count);
        wsap_ide_show_toast(ide, message, NULL);
    } else {
        wsap_git_err err = wsap_git_restore_files(ide->git, set->paths, set->count);
        wsap_ide_show_toast(ide, err == WSAP_GIT_OK ? "Restored tracked files"
                                                   : wsap_git_last_error(ide->git), NULL);
    }
    ide->watch_check_due_ms = 0;
    wsap_panels_git_refresh(ide, WSAP_ACT_NONE);
}

void wsap_git_review_discard(wsap_ide *ide, bool untracked)
{
    if (!ide->git) {
        wsap_ide_show_toast(ide, "No Git repository open", NULL);
        return;
    }
    struct discard_review *review = calloc(1, sizeof(*review));
    if (!review || wsap_git_list_changes(ide->git, untracked, &review->changes) != WSAP_GIT_OK) {
        free(review);
        wsap_ide_show_toast(ide, "Could not list the working tree changes", NULL);
        return;
    }
    review->ide = ide;
    review->trash = untracked;
    size_t count = review->changes.count;
    if (!count) {
        wsap_ide_show_toast(ide, untracked ? "No untracked files" : "No unstaged changes", NULL);
        release_review(review);
        return;
    }
    char message[192];
    snprintf(message, sizeof(message),
             untracked ? "Move %zu untracked %s to Trash?"
                       : "Discard unstaged changes in %zu %s? This cannot be undone.",
             count, count == 1 ? "file" : "files");
    if (!wsap_review_open(ide, untracked ? "Trash Untracked Files" : "Restore Tracked Files",
                          message, untracked ? "Move to Trash" : "Restore", (struct wsap_review_source){
        .data = review, .count = count, .icon = untracked ? WSAP_ICON_TRASH : WSAP_ICON_DISCARD,
        .describe = describe, .preview = preview, .apply = apply, .destroy = release_review,
    })) wsap_ide_show_toast(ide, "Could not preview the working tree changes", NULL);
}
