#ifndef WSAP_PLATFORM_FILE_TIME_H
#define WSAP_PLATFORM_FILE_TIME_H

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

/* Returns the file status change time. Restoring mtime also changes ctime. */
static inline int64_t wsap_stat_ctime_ns(const struct stat *st)
{
#ifdef __APPLE__
    return wsap_file_time_ns(st->st_ctimespec);
#else
    return wsap_file_time_ns(st->st_ctim);
#endif
}

#endif
