#ifndef WSAP_MACOS_TRASH_H
#define WSAP_MACOS_TRASH_H

#include <stdbool.h>

/* Moves the absolute path to Finder's Trash. A refused or unsupported
 * operation returns false and leaves the item in place. */
bool wsap_macos_trash(const char *path);

#endif
