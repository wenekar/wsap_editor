#ifndef WSAP_IDE_PROJECT_H
#define WSAP_IDE_PROJECT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* One flattened row in the multi-root project tree for virtual list rendering. */
typedef struct wsap_project_entry {
    char *path;
    char *name;
    uint32_t depth;
    bool is_dir;
    bool is_expanded;
    bool is_marked;
    size_t root_index;
} wsap_project_entry;

/* Opaque multi-root project tree with marking, clipboard, and undo/redo state. */
typedef struct wsap_project wsap_project;

/* Reports a completed move after refreshing the tree. Both paths are
 * borrowed for this call. roots_changed includes roots under a moved folder. */
typedef void (*wsap_project_move_cb)(void *user, const char *old_path,
                                     const char *new_path, bool directory, bool roots_changed);

/* Registers one observer for renames, cut and paste, undo, and redo. A NULL
 * callback removes the observer. The caller owns user. */
void wsap_project_set_move_callback(wsap_project *proj, wsap_project_move_cb cb, void *user);

/* Keeps a borrowed row index on the same path through tree rebuilds. When
 * that path disappears, selects its nearest visible ancestor. Pass NULL to
 * stop tracking before the index leaves scope. */
void wsap_project_track_selection(wsap_project *proj, size_t *index);

/* Returns a new path for path itself or a file under a moved directory.
 * The caller frees the result. Unaffected paths and allocation failures
 * return NULL. */
char *wsap_project_moved_path(const char *path, const char *old_path,
                              const char *new_path, bool directory);

/* Returns a caller-owned copy of path, joining relative paths to root when
 * provided. An empty path selects root. Performs no file system access and
 * returns NULL if both arguments are NULL or allocation fails. */
char *wsap_project_resolve_path(const char *root, const char *path);

/* Returns an owned absolute path after resolving the entry's parent.
 * Preserves the final name, including symlinks and new files. Returns NULL
 * if the parent cannot be resolved or the path names a root, "." or "..". */
char *wsap_project_absolute_entry_path(const char *path);

/* Creates an empty multi-root project state. Returns NULL on allocation failure. */
wsap_project *wsap_project_create(void);

/* Releases proj and all owned entries, marks, and undo history. Accepts NULL. */
void wsap_project_destroy(wsap_project *proj);

/* Adds a directory root to proj, normalizing via realpath and ignoring
 * duplicate roots. Returns false if path is not an existing directory. */
bool wsap_project_add_root(wsap_project *proj, const char *path);

/* Removes the root at root_index and drops its project state for paths outside
 * all remaining roots. Returns false for an invalid index or a refresh failure. */
bool wsap_project_remove_root(wsap_project *proj, size_t root_index);

/* Rescans all expanded directories across all roots while preserving expanded
 * and marked states for surviving paths. Returns false on allocation failure. */
bool wsap_project_refresh(wsap_project *proj);

/* Returns the number of configured workspace roots. */
size_t wsap_project_root_count(const wsap_project *proj);

/* Returns the normalized path of root_index, or NULL out of range. */
const char *wsap_project_root_path(const wsap_project *proj, size_t root_index);

/* Returns the deepest project root that contains or equals path, or NULL
 * for a path outside the project. The project owns the returned string. */
const char *wsap_project_root_for_path(const wsap_project *proj, const char *path);

/* Returns a suffix of path relative to its deepest project root, "." for
 * a root itself, or fallback for a path outside the project. */
const char *wsap_project_relative_path(const wsap_project *proj, const char *path,
                                       const char *fallback);

/* Returns the number of currently visible flattened tree rows. */
size_t wsap_project_entry_count(const wsap_project *proj);

/* Returns a borrowed pointer to row index, or NULL out of range. */
const wsap_project_entry *wsap_project_entry_get(const wsap_project *proj,
                                                 size_t index);

/* Returns the row index matching path, or -1 if path is not currently visible. */
ptrdiff_t wsap_project_find_entry(const wsap_project *proj, const char *path);

/* Expands or collapses the directory row at entry_index and rebuilds visible
 * rows. Returns false when entry_index is out of range or not a directory. */
bool wsap_project_set_expanded(wsap_project *proj,
                               size_t entry_index,
                               bool expanded);

/* Toggles expansion state for the directory row at entry_index. Returns false
 * when entry_index is out of range or not a directory. */
bool wsap_project_toggle_expanded(wsap_project *proj, size_t entry_index);

/* Recursively expands every non-.git directory across all roots. */
bool wsap_project_expand_all(wsap_project *proj);

/* Collapses every subdirectory while keeping root rows visible. */
bool wsap_project_collapse_all(wsap_project *proj);

/* Toggles the marked flag for entry_index. Returns false out of range. */
bool wsap_project_toggle_mark(wsap_project *proj, size_t entry_index);

/* Clears all marked paths across the workspace. */
void wsap_project_clear_marks(wsap_project *proj);

/* Returns the number of currently marked paths. */
size_t wsap_project_marked_count(const wsap_project *proj);

/* Writes the two marked paths to *out_first and *out_second when exactly two
 * paths are marked. Returns false otherwise. Returned pointers are borrowed. */
bool wsap_project_get_compare_pair(const wsap_project *proj,
                                   const char **out_first,
                                   const char **out_second);

/* Creates an empty file at path and the missing folders above it, records an
 * undo entry for the file, and refreshes proj. Fails if path already exists. */
bool wsap_project_new_file(wsap_project *proj, const char *path);

/* Creates a directory at path, records an undo entry, and refreshes proj.
 * Fails if path already exists. */
bool wsap_project_new_dir(wsap_project *proj, const char *path);

/* Renames or moves old_path to new_path, records an undo entry, and refreshes
 * proj. Fails if new_path already exists. */
bool wsap_project_rename(wsap_project *proj,
                         const char *old_path,
                         const char *new_path);

/* Copies src_path to a sibling copy name, records an undo entry, and optionally
 * writes the allocated destination path to *out_dst_path (caller must free()). */
bool wsap_project_duplicate(wsap_project *proj,
                            const char *src_path,
                            char **out_dst_path);

/* Permanently removes a file, a symbolic link, or a directory tree. Does not follow links.
 * Returns false if something remains. */
bool wsap_project_remove_tree(const char *path);

struct wsap_removal;

/* Captures a project entry and its children without following symlinks.
 * Returns NULL on failure. Free the result with wsap_removal_destroy. */
struct wsap_removal *wsap_removal_prepare(const char *path, bool permanent);

/* Rechecks the original entry and all descendants before moving to Trash or
 * deleting. Refuses a changed tree or a target absent from the project.
 * The caller retains the snapshot even after a failed operation. */
bool wsap_removal_apply(wsap_project *proj, const struct wsap_removal *removal);

/* Releases the pending removal without touching the file system. Accepts NULL. */
void wsap_removal_destroy(struct wsap_removal *removal);

/* Permanently removes a file, a symbolic link, or a directory tree, then
 * refreshes proj. Returns false on a removal or refresh failure. */
bool wsap_project_delete_permanent(wsap_project *proj, const char *path);

/* Moves the entry itself to the Windows Recycle Bin, Finder Trash, or XDG
 * Trash. An explicit XDG_DATA_HOME selects XDG Trash on macOS too.
 * Returns false on cancellation, move, or refresh failure. */
bool wsap_project_trash(wsap_project *proj, const char *path);

/* Moves the supplied repository-relative file names to Trash, stopping at
 * the first error or directory. Returns the number moved and refreshes the
 * tree once. The caller supplies validated relative paths. */
size_t wsap_project_trash_files(wsap_project *proj, const char *root, char *const *paths, size_t count);

/* Records the identity and path of an existing item for a move on paste.
 * Returns false on a lookup or allocation failure. */
bool wsap_project_clipboard_cut(wsap_project *proj, const char *path);

/* Records the identity and path of an existing item for a copy on paste.
 * Returns false on a lookup or allocation failure. */
bool wsap_project_clipboard_copy(wsap_project *proj, const char *path);

/* Moves or copies the clipboard path into dest_dir, recording an undo entry.
 * Optionally writes the allocated destination path to *out_dst_path (caller
 * must free()). Returns false if the clipboard is empty, the source has been
 * replaced, or the operation fails. */
bool wsap_project_clipboard_paste(wsap_project *proj,
                                  const char *dest_dir,
                                  char **out_dst_path);

/* Returns true when an undoable file operation is available. */
bool wsap_project_can_undo(const wsap_project *proj);

/* Returns true when a previously undone file operation can be reapplied. */
bool wsap_project_can_redo(const wsap_project *proj);

/* Reverts the most recent file operation. Refuses to delete a populated new
 * directory, a nonempty new file, or a copy with changed entries. A rename
 * follows the original item through in-place saves. Returns false on a stale
 * target, an empty history, or an operation or refresh failure. */
bool wsap_project_undo(wsap_project *proj);

/* Reapplies the most recently undone file operation. Returns false if the
 * source was replaced, the destination exists, the redo history is empty,
 * or the operation or refresh fails. */
bool wsap_project_redo(wsap_project *proj);

/* Recursively collects file paths under all roots while skipping .git and basic
 * .gitignore matches unless include_ignored is true. Passing max_files == 0
 * caps results at 100000. Release with wsap_project_free_file_list. */
bool wsap_project_list_files(const wsap_project *proj,
                             bool include_ignored,
                             size_t max_files,
                             char ***out_paths,
                             size_t *out_count);

/* Releases a file list returned by wsap_project_list_files. Accepts NULL. */
void wsap_project_free_file_list(char **paths, size_t count);

/* Launches the platform default handler for path using fork and execvp without
 * invoking a shell. Returns false if path does not exist or exec fails. */
bool wsap_project_open_with_system(const char *path);

/* Opens an HTTP or HTTPS URL, or a file URL on Linux, in the platform
 * default application without invoking a shell. Returns false for any other URL
 * or if exec fails. */
bool wsap_project_open_url(const char *url);

/* Opens the file manager at path's parent directory (or reveals path on macOS)
 * using fork and execvp without invoking a shell. Returns false on failure. */
bool wsap_project_reveal_in_file_manager(const char *path);

#endif /* WSAP_IDE_PROJECT_H */
