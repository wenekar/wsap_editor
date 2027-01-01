#ifndef WSAP_PLATFORM_FILE_TIME_H
#define WSAP_PLATFORM_FILE_TIME_H

#include <stdbool.h>
#include <stdint.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* Converts a filesystem timestamp to nanoseconds, including pre-epoch values. */
static inline int64_t wsap_file_time_ns(struct timespec ts)
{
    return (int64_t)((uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec);
}

/* Returns the last write time reported for the entry. */
static inline int64_t wsap_stat_mtime_ns(const struct stat *st)
{
#ifdef __APPLE__
    return wsap_file_time_ns(st->st_mtimespec);
#else
    return wsap_file_time_ns(st->st_mtim);
#endif
}

/* Returns the file status change time at the filesystem's clock resolution. */
static inline int64_t wsap_stat_ctime_ns(const struct stat *st)
{
#ifdef __APPLE__
    return wsap_file_time_ns(st->st_ctimespec);
#else
    return wsap_file_time_ns(st->st_ctim);
#endif
}

#ifdef _WIN32
/* Extends the status change time with a file revision or content fingerprint.
 * Returns false if the entry cannot be verified. Never follows a symlink. */
bool wsap_win_file_revision(const char *path, const struct stat *st, uint64_t *stamp);
#endif

/* Captures the version of an entry for a pending destructive operation.
 * A false result means the caller cannot rely on this review. */
static inline bool wsap_file_review_stamp(const char *path, const struct stat *st, uint64_t *stamp)
{
    *stamp = (uint64_t)wsap_stat_ctime_ns(st);
#ifdef _WIN32
    if (S_ISREG(st->st_mode)) return wsap_win_file_revision(path, st, stamp);
#else
    (void)path;
#endif
    return true;
}

#endif
