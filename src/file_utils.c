#include "file_utils.h"

#include <string.h>
#include <strings.h>

int rook_is_c_source_path(const char *path)
{
    if (path == NULL)
        return 0;

    const char *dot = strrchr(path, '.');
    if (dot == NULL)
        return 0;

    return strcasecmp(dot, ".c") == 0 || strcasecmp(dot, ".h") == 0;
}

int rook_should_skip_entry(const char *name)
{
    if (name == NULL || name[0] == '\0')
        return 1;

    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
        return 1;

    static const char *const ignored[] = {
        ".git", ".svn", ".hg", "build", "cmake-build-debug",
        "cmake-build-release", "out", "dist", "node_modules",
        ".cache", ".rook-build", "test", "tests", "examples", NULL
    };

    for (size_t i = 0; ignored[i] != NULL; ++i) {
        if (strcmp(name, ignored[i]) == 0)
            return 1;
    }

    if (name[0] == '.' && strcmp(name, ".gitignore") != 0 &&
        strcmp(name, ".editorconfig") != 0)
        return 1;

    return 0;
}
