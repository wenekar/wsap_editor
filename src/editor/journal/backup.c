#define _POSIX_C_SOURCE 200809L
#include "editor/journal/backup.h"

#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "editor/file.h"
#include "editor/text.h"
#include "platform/bytes.h"
#include "platform/fd_io.h"

struct editor_backup {
    char *path;
    int fd;
    struct editor_text_storage *storage;
    const char *bytes;
    size_t length;
    pthread_mutex_t lock;
    pthread_cond_t finished;
    bool done;
    atomic_bool cancel;
    atomic_bool failed;
};

static char *backup_path(const char *journal)
{
    size_t n = strlen(journal);
    if (n > SIZE_MAX - sizeof(".base")) return NULL;
    char *path = malloc(n + sizeof(".base"));
    if (path) {
        memcpy(path, journal, n);
        memcpy(path + n, ".base", sizeof(".base"));
    }
    return path;
}

static bool write_original(struct editor_backup *backup)
{
    uint64_t hash = editor_file_hash("", 0);
    size_t pos = 0;
    while (pos < backup->length) {
        if (atomic_load_explicit(&backup->cancel, memory_order_relaxed)) return false;
        size_t n = backup->length - pos;
        if (n > 65536) n = 65536;
        const char *bytes = backup->bytes + pos;
        hash = wsap_fnv1a_extend(hash, bytes, n);
        if (!wsap_fd_write_all(backup->fd, bytes, n)) return false;
        pos += n;
    }
    /* Only a complete copy has the final checksum. */
    uint8_t footer[8];
    for (unsigned i = 0; i < sizeof(footer); ++i) footer[i] = (uint8_t)(hash >> (8 * i));
    return wsap_fd_write_all(backup->fd, footer, sizeof(footer));
}

static void *copy_original(void *arg)
{
    struct editor_backup *backup = arg;
    bool ok = write_original(backup);
    if (close(backup->fd)) ok = false;
    editor_text_release_original(backup->storage);
    atomic_store_explicit(&backup->failed, !ok, memory_order_release);
    pthread_mutex_lock(&backup->lock);
    backup->done = true;
    pthread_cond_signal(&backup->finished);
    pthread_mutex_unlock(&backup->lock);
    return NULL;
}

struct editor_backup *editor_backup_start(const char *journal, struct editor_text *text)
{
    struct editor_backup *backup = calloc(1, sizeof(*backup));
    if (!backup) return NULL;
    atomic_init(&backup->cancel, false);
    atomic_init(&backup->failed, false);
    backup->bytes = editor_text_original(text, &backup->length);
    backup->storage = editor_text_retain_original(text);
    backup->path = backup_path(journal);
    if (!backup->path || !backup->storage || pthread_mutex_init(&backup->lock, NULL))
        goto fail;
    if (pthread_cond_init(&backup->finished, NULL)) goto destroy_lock;
    backup->fd = open(backup->path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (backup->fd >= 0) {
        pthread_t worker;
        if (pthread_create(&worker, NULL, copy_original, backup) == 0) {
            /* Dirty tabs can stay open for days after a brief copy. */
            if (pthread_detach(worker) != 0) pthread_join(worker, NULL);
            return backup;
        }
        close(backup->fd);
        unlink(backup->path);
    }
    pthread_cond_destroy(&backup->finished);
destroy_lock:
    pthread_mutex_destroy(&backup->lock);
fail:
    editor_text_release_original(backup->storage);
    free(backup->path);
    free(backup);
    return NULL;
}

bool editor_backup_failed(const struct editor_backup *backup)
{
    return backup && atomic_load_explicit(&backup->failed, memory_order_acquire);
}

void editor_backup_finish(struct editor_backup *backup, bool cancel)
{
    if (!backup) return;
    if (cancel) atomic_store_explicit(&backup->cancel, true, memory_order_relaxed);
    pthread_mutex_lock(&backup->lock);
    while (!backup->done) pthread_cond_wait(&backup->finished, &backup->lock);
    pthread_mutex_unlock(&backup->lock);
    pthread_cond_destroy(&backup->finished);
    pthread_mutex_destroy(&backup->lock);
    if (cancel) unlink(backup->path);
    free(backup->path);
    free(backup);
}

void editor_backup_remove(const char *journal)
{
    char *path = backup_path(journal);
    if (path) unlink(path);
    free(path);
}

char *editor_backup_read(const char *journal, size_t length, uint64_t *hash)
{
    if (length > SIZE_MAX - 8) return NULL;
    char *path = backup_path(journal);
    if (!path) return NULL;
    size_t size;
    struct editor_file_state state;
    char *bytes = editor_file_read_limited(path, length + 8, &size, &state);
    free(path);
    if (!bytes) return NULL;
    if (size == length + 8) {
        uint64_t stored = 0;
        for (unsigned i = 0; i < 8; ++i)
            stored |= (uint64_t)(uint8_t)bytes[length + i] << (8 * i);
        if (stored == editor_file_hash(bytes, length)) {
            *hash = stored;
            bytes[length] = '\0';
            return bytes;
        }
    }
    free(bytes);
    return NULL;
}
