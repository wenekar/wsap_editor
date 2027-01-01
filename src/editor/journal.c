#define _GNU_SOURCE

#include "platform/fd_io.h"
#include "editor/journal.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/file.h>
#endif

#include "editor/encoding.h"
#include "editor/journal/backup.h"
#include "editor/text.h"

#define EDITOR_JOURNAL_MAGIC "WSAPEDJ1"
#define EDITOR_DRAFT_MAGIC "WSAPEDJ2"
#define EDITOR_DELTA_MAGIC "WSAPEDJ3"
#define EDITOR_JOURNAL_MAGIC_SIZE 8
/* The record header holds the kind, the payload length, and the checksum. */
#define EDITOR_JOURNAL_RECORD_HEADER 9

enum editor_journal_kind {
    EDITOR_JOURNAL_SESSION = 1,
    EDITOR_JOURNAL_EDIT = 2,
    EDITOR_JOURNAL_CURSOR = 3,
    EDITOR_JOURNAL_CHECKPOINT = 4,
    EDITOR_JOURNAL_ENCODING = 5,
    EDITOR_JOURNAL_ORIGINAL = 6,
};

struct editor_journal {
    int fd;
    char *path;
    struct editor_backup *backup;
    bool claimed_delta;
};

static uint64_t read_u64(const uint8_t *bytes)
{
    uint64_t value = 0;
    for (int i = 7; i >= 0; i--)
        value = (value << 8) | bytes[i];
    return value;
}

static uint32_t read_u32(const uint8_t *bytes)
{
    return (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8) |
           ((uint32_t)bytes[2] << 16) | ((uint32_t)bytes[3] << 24);
}

static void write_u32(uint8_t *bytes, uint32_t value)
{
    bytes[0] = (uint8_t)value;
    bytes[1] = (uint8_t)(value >> 8);
    bytes[2] = (uint8_t)(value >> 16);
    bytes[3] = (uint8_t)(value >> 24);
}

static void write_u64(uint8_t *bytes, uint64_t value)
{
    write_u32(bytes, (uint32_t)value);
    write_u32(bytes + 4, (uint32_t)(value >> 32));
}

/* CRC-32, reflected polynomial 0xEDB88320. A torn record ends replay. */
static uint32_t update_crc(uint32_t crc, const uint8_t *bytes, size_t length)
{
    static const uint32_t table[16] = {
        0x00000000, 0x1db71064, 0x3b6e20c8, 0x26d930ac,
        0x76dc4190, 0x6b6b51f4, 0x4db26158, 0x5005713c,
        0xedb88320, 0xf00f9344, 0xd6d6a3e8, 0xcb61b38c,
        0x9b64c2b0, 0x86d3d2d4, 0xa00ae278, 0xbdbdf21c,
    };
    for (size_t i = 0; i < length; i++) {
        crc ^= bytes[i];
        crc = table[crc & 15u] ^ (crc >> 4);
        crc = table[crc & 15u] ^ (crc >> 4);
    }
    return crc;
}

/* Most edits fit in one stack buffer and one write. A large paste or a
 * checkpoint writes the borrowed bytes directly after the fixed fields. */
static bool journal_write(struct editor_journal *journal, uint8_t kind,
                          const uint8_t *fields, size_t fixed,
                          const char *bytes, size_t length)
{
    uint8_t frame[256];
    if (!journal || fixed > sizeof(frame) - EDITOR_JOURNAL_RECORD_HEADER ||
        length > UINT32_MAX - fixed || (!bytes && length)) return false;
    uint32_t crc = update_crc(UINT32_MAX, fields, fixed);
    frame[0] = kind;
    write_u32(frame + 1, (uint32_t)(fixed + length));
    write_u32(frame + 5, ~update_crc(crc, (const uint8_t *)bytes, length));
    memcpy(frame + EDITOR_JOURNAL_RECORD_HEADER, fields, fixed);
    size_t used = EDITOR_JOURNAL_RECORD_HEADER + fixed;
    if (length > sizeof(frame) - used)
        return wsap_fd_write_all(journal->fd, frame, used) &&
               wsap_fd_write_all(journal->fd, bytes, length);
    if (length) memcpy(frame + used, bytes, length);
    return wsap_fd_write_all(journal->fd, frame, used + length);
}

static bool journal_session_record(struct editor_journal *journal,
                                   const struct editor_session *session, const char *magic)
{
    size_t length = session->path ? strlen(session->path) : 0;
    if (length > UINT32_MAX) return false;
    uint8_t fields[45];
    fields[0] = session->base.present ? 1 : 0;
    write_u32(fields + 1, (uint32_t)length);
    write_u64(fields + 5, session->base_hash);
    write_u64(fields + 13, session->base.device);
    write_u64(fields + 21, session->base.inode);
    write_u64(fields + 29, session->base.size);
    write_u64(fields + 37, (uint64_t)session->base.mtime_ns);
    return wsap_fd_write_all(journal->fd, magic, EDITOR_JOURNAL_MAGIC_SIZE) &&
           journal_write(journal, EDITOR_JOURNAL_SESSION, fields, sizeof(fields),
                         session->path, length);
}

static bool lock_draft(int fd)
{
#ifdef _WIN32
    /* Windows byte locks also deny reads. Reserve a byte beyond the data so
     * the owner can open a second descriptor for replay. */
    OVERLAPPED pos = { .OffsetHigh = 0x40000000 };
    return LockFileEx((HANDLE)_get_osfhandle(fd), LOCKFILE_EXCLUSIVE_LOCK |
                      LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &pos) != 0;
#else
    return fcntl(fd, F_SETFD, FD_CLOEXEC) == 0 && flock(fd, LOCK_EX | LOCK_NB) == 0;
#endif
}

static struct editor_journal *own_journal(int fd, const char *path, bool created)
{
    if (fd < 0) return NULL;
    struct editor_journal *journal = calloc(1, sizeof(*journal));
    if (!journal || !(journal->path = strdup(path))) {
        if (created) unlink(path);
        close(fd);
        free(journal);
        return NULL;
    }
    journal->fd = fd;
    return journal;
}

struct editor_journal *editor_journal_create(const char *path,
                                             const struct editor_session *session)
{
    if (!path || !session) return NULL;
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    struct editor_journal *journal = own_journal(fd, path, true);
    if (!journal) return NULL;
    if (!journal_session_record(journal, session, EDITOR_JOURNAL_MAGIC) ||
        !editor_journal_sync(journal)) {
        editor_journal_destroy(journal, true);
        return NULL;
    }
    return journal;
}

static struct editor_journal *start_draft(char *pattern, const struct editor_session *session,
                                         const char *magic)
{
    int fd = mkstemp(pattern);
    struct editor_journal *journal = own_journal(fd, pattern, true);
    if (!journal) return NULL;
    if (!lock_draft(fd) || !journal_session_record(journal, session, magic)) {
        editor_journal_destroy(journal, true);
        return NULL;
    }
    return journal;
}

struct editor_journal *editor_journal_draft(char *pattern, const struct editor_session *session,
                                            const char *text, size_t length,
                                            struct editor_encoding_info encoding)
{
    if (!pattern || !session || (!text && length)) return NULL;
    struct editor_journal *journal = start_draft(pattern, session, EDITOR_DRAFT_MAGIC);
    if (!journal) return NULL;
    uint8_t fields[] = { (uint8_t)encoding.encoding, encoding.bom };
    if (!journal_write(journal, EDITOR_JOURNAL_CHECKPOINT, fields, sizeof(fields), text, length)) {
        editor_journal_destroy(journal, true);
        return NULL;
    }
    return journal;
}

struct editor_journal *editor_journal_delta_draft(char *pattern, const struct editor_session *session,
                                                  struct editor_text *text,
                                                  struct editor_encoding_info encoding, bool plain)
{
    size_t original;
    uint64_t prefix, suffix;
    if (!pattern || !session || !session->base.present || !session->path ||
        !editor_text_original(text, &original) || (plain && session->base.size != original) ||
        !editor_text_unchanged_ends(text, &prefix, &suffix)) return NULL;
    size_t remove = original - (size_t)prefix - (size_t)suffix;
    uint64_t length = editor_text_length(text) - prefix - suffix;
    if (length > UINT32_MAX - 24) return NULL;
    struct editor_journal *journal = start_draft(pattern, session, EDITOR_DELTA_MAGIC);
    if (!journal) return NULL;
    char *heap = NULL;
    const char *bytes = editor_text_read(text, prefix, length, NULL, 0, &heap);
    uint8_t fields[11] = { (uint8_t)encoding.encoding, encoding.bom, plain };
    write_u64(fields + 3, original);
    bool ok = bytes && journal_write(journal, EDITOR_JOURNAL_ORIGINAL, fields, sizeof(fields), NULL, 0) &&
              editor_journal_edit(journal, prefix, remove, bytes, (size_t)length);
    free(heap);
    if (ok) journal->backup = editor_backup_start(pattern, text);
    if (!journal->backup) {
        editor_journal_destroy(journal, true);
        return NULL;
    }
    return journal;
}

bool editor_journal_backup_failed(const struct editor_journal *journal)
{
    return journal && editor_backup_failed(journal->backup);
}

struct editor_journal *editor_journal_claim(const char *path)
{
    if (!path) return NULL;
    int flags = O_RDWR | O_CLOEXEC;
#ifndef _WIN32
    flags |= O_NONBLOCK | O_NOFOLLOW;
#endif
    int fd = open(path, flags);
    if (fd < 0) return NULL;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || !lock_draft(fd)) {
        close(fd);
        return NULL;
    }
    struct editor_journal *claim = own_journal(fd, path, false);
    char magic[EDITOR_JOURNAL_MAGIC_SIZE];
    if (claim && pread(fd, magic, sizeof(magic), 0) == (ssize_t)sizeof(magic))
        claim->claimed_delta = memcmp(magic, EDITOR_DELTA_MAGIC, sizeof(magic)) == 0;
    return claim;
}

bool editor_journal_edit(struct editor_journal *journal, uint64_t offset,
                         uint64_t remove, const char *insert,
                         size_t insert_length)
{
    uint8_t fields[24];
    write_u64(fields, offset);
    write_u64(fields + 8, remove);
    write_u64(fields + 16, insert_length);
    return journal_write(journal, EDITOR_JOURNAL_EDIT, fields, sizeof(fields),
                         insert, insert_length);
}

bool editor_journal_cursor(struct editor_journal *journal, uint64_t caret,
                           uint64_t anchor)
{
    uint8_t fields[16];
    write_u64(fields, caret);
    write_u64(fields + 8, anchor);
    return journal_write(journal, EDITOR_JOURNAL_CURSOR, fields, sizeof(fields), NULL, 0);
}

bool editor_journal_encoding(struct editor_journal *journal, struct editor_encoding_info encoding)
{
    uint8_t fields[] = { (uint8_t)encoding.encoding, encoding.bom };
    return journal_write(journal, EDITOR_JOURNAL_ENCODING, fields, sizeof(fields), NULL, 0);
}

bool editor_journal_sync(struct editor_journal *journal)
{
    if (!journal || journal->fd < 0)
        return false;
    while (fsync(journal->fd) < 0) {
        if (errno != EINTR)
            return false;
    }
    return true;
}

void editor_journal_destroy(struct editor_journal *journal, bool remove)
{
    if (!journal)
        return;
    editor_backup_finish(journal->backup, remove);
    if (remove && journal->claimed_delta) editor_backup_remove(journal->path);
    if (remove && journal->path)
        unlink(journal->path);
    if (journal->fd >= 0)
        close(journal->fd);
    free(journal->path);
    free(journal);
}

struct record {
    uint8_t kind;
    const uint8_t *payload;
    size_t length;
};

/* Reads the record at `offset`. Returns false at the end of the file, or when
 * the record is incomplete. `truncated` reports the incomplete record. */
static bool next_record(const uint8_t *bytes, size_t length, size_t *offset,
                        struct record *record, bool *truncated)
{
    if (*offset == length)
        return false;
    if (length - *offset < EDITOR_JOURNAL_RECORD_HEADER) {
        *truncated = true;
        *offset = length;
        return false;
    }
    const uint8_t *header = bytes + *offset;
    uint32_t payload_length = read_u32(header + 1);
    if (payload_length > length - *offset - EDITOR_JOURNAL_RECORD_HEADER) {
        *truncated = true;
        *offset = length;
        return false;
    }
    const uint8_t *payload = header + EDITOR_JOURNAL_RECORD_HEADER;
    if (read_u32(header + 5) != ~update_crc(UINT32_MAX, payload, payload_length)) {
        *truncated = true;
        *offset = length;
        return false;
    }
    record->kind = header[0];
    record->payload = payload;
    record->length = payload_length;
    *offset += (size_t)EDITOR_JOURNAL_RECORD_HEADER + payload_length;
    return true;
}

static bool read_session(const struct record *record, struct editor_recovery *recovery)
{
    const uint8_t *fields = record->payload;
    if (record->kind != EDITOR_JOURNAL_SESSION || record->length < 45 || fields[0] > 1)
        return false;
    size_t length = read_u32(fields + 1);
    if (length != record->length - 45 || memchr(fields + 45, 0, length))
        return false;
    recovery->base.present = fields[0] != 0;
    recovery->base_hash = read_u64(fields + 5);
    recovery->base.device = read_u64(fields + 13);
    recovery->base.inode = read_u64(fields + 21);
    recovery->base.size = read_u64(fields + 29);
    recovery->base.mtime_ns = (int64_t)read_u64(fields + 37);
    if (!length) return !recovery->base.present;
    recovery->path = malloc(length + 1);
    if (!recovery->path) return false;
    memcpy(recovery->path, fields + 45, length);
    recovery->path[length] = '\0';
    return true;
}

static bool read_encoding(const struct record *record, struct editor_encoding_info *encoding)
{
    if (record->length < 2 || record->payload[0] > EDITOR_ENCODING_WINDOWS_1252 ||
        record->payload[1] > 1) return false;
    encoding->encoding = (enum editor_encoding)record->payload[0];
    encoding->bom = record->payload[1] != 0;
    return true;
}

static enum editor_journal_result load_base(struct editor_recovery *recovery, char **text,
                                            bool pending)
{
    struct editor_file_state state = {0};
    recovery->base_text_hash = editor_file_hash("", 0);
    if (!recovery->base.present) {
        if (recovery->checkpoint && recovery->path &&
            (editor_file_state_get(recovery->path, &state) || errno != ENOENT))
            return EDITOR_JOURNAL_BASE_CHANGED;
        return EDITOR_JOURNAL_OK;
    }
    if (!editor_file_state_get(recovery->path, &state)) return EDITOR_JOURNAL_BASE_MISSING;
    if (state.size != recovery->base.size || state.size > SIZE_MAX)
        return EDITOR_JOURNAL_BASE_CHANGED;
    size_t length;
    char *raw = editor_file_read_limited(recovery->path, (size_t)state.size, &length, &state);
    if (!raw) return errno == ENOMEM ? EDITOR_JOURNAL_ERROR : EDITOR_JOURNAL_BASE_MISSING;
    uint64_t hash = editor_file_hash(raw, length);
    if (pending ? !editor_file_state_equal(&state, &recovery->base) : hash != recovery->base_hash) {
        free(raw);
        return EDITOR_JOURNAL_BASE_CHANGED;
    }
    /* Use the identity of the verified read for the next checked save. */
    recovery->base = state;
    recovery->base_hash = hash;
    recovery->saved_encoding = editor_encoding_detect(raw, length);
    recovery->mark_ignored = length >= 3 && memcmp(raw, "\xEF\xBB\xBF", 3) == 0 &&
                             recovery->saved_encoding.encoding != EDITOR_ENCODING_UTF8;
    if (recovery->saved_encoding.encoding == EDITOR_ENCODING_UTF8 &&
        !recovery->saved_encoding.bom) {
        recovery->base_text_hash = recovery->base_hash;
        recovery->base_length = length;
        *text = raw;
    } else {
        *text = editor_encoding_decode(raw, length, recovery->saved_encoding,
                                       &recovery->base_length, &recovery->lossy);
        free(raw);
        if (!*text) return EDITOR_JOURNAL_ERROR;
        recovery->base_text_hash = editor_file_hash(*text, recovery->base_length);
    }
    return EDITOR_JOURNAL_OK;
}

static bool apply_record(struct editor_text *text, struct editor_recovery *recovery,
                         const struct record *record)
{
    const uint8_t *fields = record->payload;
    switch (record->kind) {
    case EDITOR_JOURNAL_CURSOR:
        if (record->length != 16) return false;
        recovery->caret = read_u64(fields);
        recovery->anchor = read_u64(fields + 8);
        return true;
    case EDITOR_JOURNAL_ENCODING:
        return record->length == 2 && read_encoding(record, &recovery->encoding);
    case EDITOR_JOURNAL_EDIT:
        if (record->length < 24 || read_u64(fields + 16) != record->length - 24)
            return false;
        if (!text) return true;
        if (!editor_text_replace(text, read_u64(fields), read_u64(fields + 8),
                                 (const char *)fields + 24, record->length - 24))
            return false;
        recovery->edits++;
        return true;
    default:
        return false;
    }
}

static enum editor_journal_result load_delta_base(const char *path, const struct record *record,
                                                  struct editor_recovery *r, char **text)
{
    if (!r->base.present || !r->path || record->length != 11 || record->payload[2] > 1)
        return EDITOR_JOURNAL_NONE;
    bool plain = record->payload[2] != 0;
    uint64_t length = read_u64(record->payload + 3);
    if (length > SIZE_MAX || (plain && r->base.size != length)) return EDITOR_JOURNAL_NONE;
    uint64_t hash = 0;
    char *original = editor_backup_read(path, (size_t)length, &hash);
    if (plain && original) r->base_hash = hash;
    /* An interrupted backup can still replay against an unchanged file. */
    enum editor_journal_result result = load_base(r, text, plain && !original);
    if (result == EDITOR_JOURNAL_OK && r->base_length == length &&
        (!original || r->base_text_hash == hash)) {
        free(original);
        return EDITOR_JOURNAL_OK;
    }
    free(*text);
    *text = NULL;
    if (!original) return result == EDITOR_JOURNAL_OK ? EDITOR_JOURNAL_BASE_CHANGED : result;
    r->detached = true;
    *text = original;
    r->base_length = (size_t)length;
    r->base_text_hash = hash;
    return EDITOR_JOURNAL_OK;
}

static enum editor_journal_result replay_records(const char *path, const uint8_t *bytes,
                                                  size_t length, struct editor_recovery *recovery)
{
    size_t offset = EDITOR_JOURNAL_MAGIC_SIZE;
    if (length < offset) return EDITOR_JOURNAL_NONE;
    bool draft = memcmp(bytes, EDITOR_DRAFT_MAGIC, offset) == 0;
    bool delta = memcmp(bytes, EDITOR_DELTA_MAGIC, offset) == 0;
    if (!draft && !delta && memcmp(bytes, EDITOR_JOURNAL_MAGIC, offset)) return EDITOR_JOURNAL_NONE;
    struct record record;
    if (!next_record(bytes, length, &offset, &record, &recovery->truncated) ||
        !read_session(&record, recovery))
        return EDITOR_JOURNAL_NONE;
    if (draft || delta) {
        if (!next_record(bytes, length, &offset, &record, &recovery->truncated) ||
            record.kind != (draft ? EDITOR_JOURNAL_CHECKPOINT : EDITOR_JOURNAL_ORIGINAL) ||
            !read_encoding(&record, &recovery->encoding))
            return EDITOR_JOURNAL_NONE;
        recovery->checkpoint = true;
    }
    char *base = NULL;
    enum editor_journal_result result = delta ? load_delta_base(path, &record, recovery, &base)
                                              : load_base(recovery, &base, false);
    if (result == EDITOR_JOURNAL_ERROR || (delta && result != EDITOR_JOURNAL_OK)) return result;
    if (result != EDITOR_JOURNAL_OK && draft) recovery->detached = true;
    if (recovery->detached) {
        recovery->base = (struct editor_file_state){0};
        recovery->base_hash = editor_file_hash("", 0);
    }
    if (!recovery->checkpoint) recovery->encoding = recovery->saved_encoding;
    /* A legacy journal with a changed base can still report its cursor. */
    struct editor_text *text = NULL;
    if (draft || result == EDITOR_JOURNAL_OK) {
        text = editor_text_create();
        bool ok = text && (draft ? editor_text_set(text, (const char *)record.payload + 2,
                                                    record.length - 2)
                                 : editor_text_take(text, base, recovery->base_length));
        if (draft || !ok) free(base);
        if (!ok) {
            editor_text_destroy(text);
            return EDITOR_JOURNAL_ERROR;
        }
    }
    while (next_record(bytes, length, &offset, &record, &recovery->truncated)) {
        if (!apply_record(text, recovery, &record)) {
            recovery->truncated = true;
            break;
        }
    }
    if (!text) return result;
    if (delta && !recovery->edits) {
        editor_text_destroy(text);
        return EDITOR_JOURNAL_NONE;
    }
    recovery->text = editor_text_dup(text, &recovery->length);
    editor_text_destroy(text);
    return recovery->text ? EDITOR_JOURNAL_OK : EDITOR_JOURNAL_ERROR;
}

enum editor_journal_result editor_journal_replay(const char *path,
                                                 struct editor_recovery *recovery)
{
    if (!recovery) return EDITOR_JOURNAL_ERROR;
    *recovery = (struct editor_recovery){0};
    if (!path) return EDITOR_JOURNAL_ERROR;
    size_t length;
    char *bytes = editor_file_read(path, &length);
    if (!bytes)
        return errno == ENOENT ? EDITOR_JOURNAL_NONE : EDITOR_JOURNAL_ERROR;
    enum editor_journal_result result = replay_records(path, (const uint8_t *)bytes, length, recovery);
    free(bytes);
    return result;
}

void editor_recovery_destroy(struct editor_recovery *recovery)
{
    if (!recovery)
        return;
    free(recovery->path);
    free(recovery->text);
    *recovery = (struct editor_recovery){0};
}
