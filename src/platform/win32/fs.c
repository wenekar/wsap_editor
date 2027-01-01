#include "platform/win32/utf.h"
#include "platform/bytes.h"
#include "platform/file_time.h"

#include <windows.h>
#include <winioctl.h>
#include <stdbool.h>
#include <dirent.h>
#include <unistd.h>

#define SHARE_ALL (FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE)

static HANDLE file_handle(const char *path, DWORD access_flags, DWORD create, DWORD attrs)
{
    wchar_t *wide = wsap_native_path(path);
    if (!wide) return INVALID_HANDLE_VALUE;
    HANDLE file = CreateFileW(wide, access_flags, SHARE_ALL, NULL, create, attrs, NULL);
    DWORD error = GetLastError();
    free(wide);
    if (file == INVALID_HANDLE_VALUE) wsap_file_error(error);
    return file;
}

int wsap_mkdir(const char *path)
{
    wchar_t *wide = wsap_native_path(path);
    if (!wide) return -1;
    int rc = _wmkdir(wide);
    free(wide);
    return rc;
}

int wsap_remove(const char *path, int directory)
{
    wchar_t *wide = wsap_native_path(path);
    if (!wide) return -1;
    int rc = directory ? _wrmdir(wide) : _wunlink(wide);
    free(wide);
    return rc;
}

int wsap_access(const char *path, int mode)
{
    wchar_t *wide = wsap_native_path(path);
    if (!wide) return -1;
    int rc = _waccess(wide, mode);
    free(wide);
    return rc;
}

FILE *wsap_fopen(const char *path, const char *mode)
{
    wchar_t *wide = wsap_native_path(path), flags[32];
    FILE *file = NULL;
    if (wide && MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, mode, -1, flags, ARRAYSIZE(flags)))
        file = _wfopen(wide, flags);
    free(wide);
    return file;
}

int wsap_open(const char *path, int flags, ...)
{
    int mode = flags & (_O_RDWR | _O_WRONLY);
    DWORD rights = mode == _O_RDWR ? GENERIC_READ | GENERIC_WRITE :
                   mode == _O_WRONLY ? GENERIC_WRITE : GENERIC_READ;
    DWORD create = flags & _O_CREAT ? (flags & _O_EXCL ? CREATE_NEW :
                   flags & _O_TRUNC ? CREATE_ALWAYS : OPEN_ALWAYS) :
                   flags & _O_TRUNC ? TRUNCATE_EXISTING : OPEN_EXISTING;
    HANDLE file = file_handle(path, rights, create, FILE_ATTRIBUTE_NORMAL);
    if (file == INVALID_HANDLE_VALUE && errno == EACCES) {
        int orig_errno = errno;
        wchar_t *wide = wsap_native_path(path);
        DWORD attrs = wide ? GetFileAttributesW(wide) : INVALID_FILE_ATTRIBUTES;
        free(wide);
        if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY)) {
            if (mode == 0 && !(flags & (_O_TRUNC | _O_EXCL))) {
                /* Match POSIX read-only directory opens so callers can inspect fstat(). */
                file = file_handle(path, rights, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
                if (file == INVALID_HANDLE_VALUE) errno = orig_errno;
            } else if (!(flags & _O_EXCL)) {
                errno = EISDIR;
            } else {
                errno = EEXIST;
            }
        } else {
            errno = orig_errno;
        }
    }
    if (file == INVALID_HANDLE_VALUE) return -1;
    int fd = _open_osfhandle((intptr_t)file, mode | _O_BINARY | _O_NOINHERIT);
    if (fd < 0) CloseHandle(file);
    return fd;
}

static struct timespec timestamp(int64_t ticks)
{
    /* Windows counts 100 ns units from 1601-01-01. */
    int64_t secs = ticks / INT64_C(10000000) - INT64_C(11644473600);
    return (struct timespec){(time_t)secs, (long)((ticks % 10000000) * 100)};
}

static int stat_handle(HANDLE file, struct wsap_stat *st, bool link)
{
    BY_HANDLE_FILE_INFORMATION info;
    if (!GetFileInformationByHandle(file, &info)) return wsap_file_error(GetLastError());
    DWORD attrs = info.dwFileAttributes;
    int type = attrs & FILE_ATTRIBUTE_DIRECTORY ? _S_IFDIR : _S_IFREG;
    if (link && (attrs & FILE_ATTRIBUTE_REPARSE_POINT)) {
        FILE_ATTRIBUTE_TAG_INFO tag;
        if (!GetFileInformationByHandleEx(file, FileAttributeTagInfo, &tag, sizeof(tag)))
            return wsap_file_error(GetLastError());
        if (IsReparseTagNameSurrogate(tag.ReparseTag)) type = 0120000;
    }
    FILE_BASIC_INFO times;
    if (!GetFileInformationByHandleEx(file, FileBasicInfo, &times, sizeof(times)))
        return wsap_file_error(GetLastError());
    *st = (struct wsap_stat){
        .st_dev = info.dwVolumeSerialNumber,
        .st_ino = ((uint64_t)info.nFileIndexHigh << 32) | info.nFileIndexLow,
        .st_size = (int64_t)(((uint64_t)info.nFileSizeHigh << 32) | info.nFileSizeLow),
        .st_nlink = info.nNumberOfLinks,
        .st_mode = type | ((attrs & FILE_ATTRIBUTE_READONLY) ? 0444 : 0666) |
                   (type == _S_IFDIR ? 0111 : 0),
        .st_mtim = timestamp(times.LastWriteTime.QuadPart),
        .st_ctim = timestamp(times.ChangeTime.QuadPart),
    };
    return 0;
}

static bool same_entry(HANDLE file, const struct wsap_stat *expected)
{
    struct wsap_stat st;
    if (stat_handle(file, &st, true)) return false;
    if (st.st_dev == expected->st_dev && st.st_ino == expected->st_ino &&
        st.st_mode == expected->st_mode && st.st_size == expected->st_size &&
        wsap_stat_mtime_ns(&st) == wsap_stat_mtime_ns(expected) &&
        wsap_stat_ctime_ns(&st) == wsap_stat_ctime_ns(expected)) return true;
    errno = ESTALE;
    return false;
}

static bool read_revision(HANDLE file, const struct wsap_stat *st, uint64_t *stamp)
{
    if (!same_entry(file, st)) return false;
    /* Several writes can share a single Windows clock tick. Some NTFS volumes
     * return a valid record with a zero USN when the journal is inactive. */
    union {
        USN_RECORD_V2 v2;
        USN_RECORD_V3 v3;
        unsigned char bytes[1024];
    } record;
    DWORD length;
    if (DeviceIoControl(file, FSCTL_READ_FILE_USN_DATA, NULL, 0, &record, sizeof(record),
                        &length, NULL) && length >= sizeof(USN_RECORD_V2)) {
        USN usn = record.v2.MajorVersion == 2 ? record.v2.Usn :
                  record.v2.MajorVersion == 3 && length >= sizeof(USN_RECORD_V3) ? record.v3.Usn : 0;
        if (usn > 0) {
            *stamp = wsap_fnv1a_extend(*stamp, (const char *)&usn, sizeof(usn));
            return true;
        }
    }

    char bytes[32768];
    int64_t left = st->st_size;
    while (left > 0) {
        DWORD count = left > (int64_t)sizeof(bytes) ? (DWORD)sizeof(bytes) : (DWORD)left;
        if (!ReadFile(file, bytes, count, &length, NULL)) {
            wsap_file_error(GetLastError());
            return false;
        }
        if (!length) {
            errno = ESTALE;
            return false;
        }
        *stamp = wsap_fnv1a_extend(*stamp, bytes, length);
        left -= length;
    }
    return same_entry(file, st);
}

bool wsap_win_file_revision(const char *path, const struct wsap_stat *st, uint64_t *stamp)
{
    HANDLE file = file_handle(path, GENERIC_READ, OPEN_EXISTING,
                              FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN);
    if (file == INVALID_HANDLE_VALUE) return false;
    bool ok = read_revision(file, st, stamp);
    CloseHandle(file);
    return ok;
}

static int stat_path(const char *path, struct wsap_stat *st, bool link)
{
    HANDLE file = file_handle(path, FILE_READ_ATTRIBUTES, OPEN_EXISTING,
                              FILE_FLAG_BACKUP_SEMANTICS | (link ? FILE_FLAG_OPEN_REPARSE_POINT : 0));
    if (file == INVALID_HANDLE_VALUE) return -1;
    int result = stat_handle(file, st, link);
    CloseHandle(file);
    return result;
}

int wsap_stat(const char *path, struct wsap_stat *st)
{
    return stat_path(path, st, false);
}

int lstat(const char *path, struct wsap_stat *st)
{
    return stat_path(path, st, true);
}

int wsap_fstat(int fd, struct wsap_stat *st)
{
    return stat_handle((HANDLE)_get_osfhandle(fd), st, false);
}

int wsap_rename(const char *from, const char *to)
{
    wchar_t *src = wsap_native_path(from), *dst = wsap_native_path(to);
    int rc = -1;
    if (src && dst)
        rc = MoveFileExW(src, dst, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)
                 ? 0 : wsap_file_error(GetLastError());
    free(src);
    free(dst);
    return rc;
}

char *realpath(const char *path, char *out)
{
    HANDLE file = file_handle(path, FILE_READ_ATTRIBUTES, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
    if (file == INVALID_HANDLE_VALUE) return NULL;
    wchar_t buf[PATH_MAX + 8];
    DWORD count = GetFinalPathNameByHandleW(file, buf, ARRAYSIZE(buf), FILE_NAME_NORMALIZED);
    DWORD error = GetLastError();
    CloseHandle(file);
    if (!count || count >= ARRAYSIZE(buf)) {
        wsap_file_error(count ? ERROR_FILENAME_EXCED_RANGE : error);
        return NULL;
    }
    wchar_t *p = buf;
    if (!wcsncmp(p, L"\\\\?\\UNC\\", 8)) {
        p += 6;
        *p = L'\\';
    } else if (!wcsncmp(p, L"\\\\?\\", 4)) {
        p += 4;
    }
    if (!out) return wsap_forward_slashes(wsap_utf8(p));
    if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, p, -1, out, PATH_MAX, NULL, NULL)) {
        errno = GetLastError() == ERROR_INSUFFICIENT_BUFFER ? ENAMETOOLONG : EILSEQ;
        return NULL;
    }
    return wsap_forward_slashes(out);
}

int mkstemp(char *path)
{
    size_t len = strlen(path);
    if (len < 6 || strcmp(path + len - 6, "XXXXXX")) {
        errno = EINVAL;
        return -1;
    }
    static volatile LONG serial;
    for (int i = 0; i < 128; ++i) {
        unsigned id = (unsigned)InterlockedIncrement(&serial) + GetCurrentProcessId() * 257u;
        snprintf(path + len - 6, 7, "%06x", id & 0xffffffu);
        int fd = wsap_open(path, _O_RDWR | _O_CREAT | _O_EXCL);
        if (fd >= 0 || errno != EEXIST) return fd;
    }
    return -1;
}

ssize_t pread(int fd, void *buf, size_t len, int64_t offset)
{
    if (offset < 0) {
        errno = EINVAL;
        return -1;
    }
    OVERLAPPED at = {.Offset = (DWORD)offset, .OffsetHigh = (DWORD)((uint64_t)offset >> 32)};
    DWORD count;
    if (ReadFile((HANDLE)_get_osfhandle(fd), buf, wsap_io_size(len), &count, &at)) return count;
    DWORD error = GetLastError();
    return error == ERROR_HANDLE_EOF ? 0 : wsap_file_error(error);
}

ssize_t pwrite(int fd, const void *buf, size_t len, int64_t offset)
{
    if (offset < 0) {
        errno = EINVAL;
        return -1;
    }
    OVERLAPPED at = {.Offset = (DWORD)offset, .OffsetHigh = (DWORD)((uint64_t)offset >> 32)};
    DWORD count;
    if (WriteFile((HANDLE)_get_osfhandle(fd), buf, wsap_io_size(len), &count, &at)) return count;
    return wsap_file_error(GetLastError());
}

struct wsap_dir {
    HANDLE search;
    WIN32_FIND_DATAW data;
    struct dirent entry;
    bool first;
};

DIR *opendir(const char *path)
{
    if (!path) {
        errno = EINVAL;
        return NULL;
    }
    size_t n = strlen(path);
    if (!n || n >= PATH_MAX) {
        errno = n ? ENAMETOOLONG : ENOENT;
        return NULL;
    }
    char pattern[PATH_MAX + 3];
    memcpy(pattern, path, n);
    if (pattern[n - 1] != '/' && pattern[n - 1] != '\\') pattern[n++] = '/';
    pattern[n++] = '*';
    pattern[n] = '\0';
    wchar_t *wide = wsap_native_path(pattern);
    if (!wide) return NULL;
    DIR *dir = malloc(sizeof(*dir));
    if (dir) {
        dir->search = FindFirstFileExW(wide, FindExInfoBasic, &dir->data, FindExSearchNameMatch, NULL, 0);
        dir->first = true;
        if (dir->search == INVALID_HANDLE_VALUE) {
            DWORD error = GetLastError();
            if (error != ERROR_FILE_NOT_FOUND) {
                free(dir);
                dir = NULL;
                wsap_file_error(error);
            }
        }
    }
    free(wide);
    return dir;
}

struct dirent *readdir(DIR *dir)
{
    if (!dir || dir->search == INVALID_HANDLE_VALUE) return NULL;
    for (;;) {
        if (!dir->first && !FindNextFileW(dir->search, &dir->data)) {
            DWORD error = GetLastError();
            if (error != ERROR_NO_MORE_FILES) wsap_file_error(error);
            return NULL;
        }
        dir->first = false;
        if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, dir->data.cFileName, -1,
                                dir->entry.d_name, sizeof(dir->entry.d_name), NULL, NULL))
            return &dir->entry;
    }
}

int closedir(DIR *dir)
{
    if (dir->search != INVALID_HANDLE_VALUE) FindClose(dir->search);
    free(dir);
    return 0;
}

ssize_t readlink(const char *path, char *out, size_t cap)
{
    if (!path || !out) {
        errno = EINVAL;
        return -1;
    }
    HANDLE file = file_handle(path, 0, OPEN_EXISTING,
                              FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT);
    if (file == INVALID_HANDLE_VALUE) return -1;
    /* Preserve relative targets when copying a tree. Junctions are not
     * symbolic links and must never turn into recursive directory copies. */
    struct link_data {
        DWORD tag;
        WORD bytes, reserved;
        WORD substitute_offset, substitute_len, print_offset, print_len;
        DWORD flags;
        WCHAR name[MAXIMUM_REPARSE_DATA_BUFFER_SIZE / sizeof(WCHAR)];
    } link;
    DWORD size;
    BOOL ok = DeviceIoControl(file, FSCTL_GET_REPARSE_POINT, NULL, 0, &link,
                              sizeof(link), &size, NULL);
    DWORD error = GetLastError();
    CloseHandle(file);
    if (!ok) return wsap_file_error(error);
    size_t header = offsetof(struct link_data, name);
    if (size < header || link.tag != IO_REPARSE_TAG_SYMLINK ||
        !link.print_len || (link.print_len | link.print_offset) % sizeof(WCHAR) ||
        link.print_offset > size - header || link.print_len > size - header - link.print_offset ||
        link.print_len > sizeof(link.name) || link.print_offset > sizeof(link.name) - link.print_len) {
        errno = EINVAL;
        return -1;
    }
    const wchar_t *target = link.name + link.print_offset / sizeof(WCHAR);
    int units = (int)(link.print_len / sizeof(WCHAR));
    int needed = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, target, units, NULL, 0, NULL, NULL);
    if (needed <= 0) {
        errno = EILSEQ;
        return -1;
    }
    char *text = malloc((size_t)needed + 1u);
    if (!text) return -1;
    int converted = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, target, units, text, needed, NULL, NULL);
    if (converted <= 0) {
        free(text);
        errno = EILSEQ;
        return -1;
    }
    text[converted] = '\0';
    wsap_forward_slashes(text);
    size_t n = (size_t)converted;
    if (n > cap) n = cap;
    memcpy(out, text, n);
    free(text);
    return (ssize_t)n;
}

int symlink(const char *target, const char *path)
{
    wchar_t *name = wsap_native_path(path), *value = wsap_wide(target);
    int rc = -1;
    if (name && value) {
        /* NTFS stores the literal relative target, including separators. */
        for (wchar_t *p = value; *p; ++p)
            if (*p == L'/') *p = L'\\';
        DWORD flags = SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE;
        DWORD attrs = GetFileAttributesW(value);
        if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY))
            flags |= SYMBOLIC_LINK_FLAG_DIRECTORY;
        rc = CreateSymbolicLinkW(name, value, flags) ? 0 : wsap_file_error(GetLastError());
    }
    free(name);
    free(value);
    return rc;
}
