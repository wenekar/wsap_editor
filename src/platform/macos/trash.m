#import <Foundation/Foundation.h>
#include <sys/stat.h>

#include "platform/macos/trash.h"

bool wsap_macos_trash(const char *path)
{
    struct stat st;
    if (!path || *path != '/' || lstat(path, &st)) return false;
    @autoreleasepool {
        NSURL *url = [NSURL fileURLWithFileSystemRepresentation:path
                                                    isDirectory:S_ISDIR(st.st_mode)
                                                  relativeToURL:nil];
        return url && [[NSFileManager defaultManager] trashItemAtURL:url
                                                   resultingItemURL:NULL
                                                              error:NULL];
    }
}
