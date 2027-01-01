#ifdef NDEBUG
#undef NDEBUG
#endif
#import <Foundation/Foundation.h>

#include "editor/file.h"
#include "ide/project.h"
#include "../test_support.h"

static void round_trip(wsap_project *project, const char *root, bool directory)
{
    char source[PATH_MAX], file[PATH_MAX];
    NSString *name = [NSString stringWithFormat:@"wsap-draft-%@", NSUUID.UUID.UUIDString];
    test_path_join(source, sizeof(source), root, name.fileSystemRepresentation);
    if (directory) {
        test_mkdir_p(source);
        test_path_join(file, sizeof(file), source, "draft.txt");
    }
    const char *path = directory ? file : source;
    test_write_string(path, "unsaved text\n");
    NSFileManager *manager = NSFileManager.defaultManager;
    NSURL *url = [NSURL fileURLWithFileSystemRepresentation:source
                                                isDirectory:directory
                                              relativeToURL:nil];
    NSURL *trash = [manager URLForDirectory:NSTrashDirectory
                                   inDomain:NSUserDomainMask
                          appropriateForURL:url
                                     create:YES
                                      error:NULL];
    assert(trash);
    NSURL *item = [trash URLByAppendingPathComponent:name isDirectory:directory];
    assert(access(item.fileSystemRepresentation, F_OK) != 0);
    assert(wsap_project_refresh(project));
    assert(wsap_project_find_entry(project, source) >= 0);
    struct wsap_removal *review = wsap_removal_prepare(source, false);
    assert(review && wsap_removal_apply(project, review));
    assert(access(source, F_OK) != 0);
    assert([manager moveItemAtURL:item toURL:url error:NULL]);
    char *text = editor_file_read(path, NULL);
    assert(text && !strcmp(text, "unsaved text\n"));
    free(text);
    wsap_removal_destroy(review);
}

int main(void)
{
    @autoreleasepool {
        char root[PATH_MAX];
        test_temp_dir_create(root, sizeof(root), "trash");
        assert(unsetenv("XDG_DATA_HOME") == 0);
        wsap_project *project = wsap_project_create();
        assert(project && wsap_project_add_root(project, root));
        round_trip(project, root, false);
        round_trip(project, root, true);
        wsap_project_destroy(project);
        test_temp_dir_remove(root);
    }
    puts("ide_trash_macos_test: PASS");
    return 0;
}
