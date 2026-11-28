#include "file_utils.h"

#include <assert.h>
#include <stdio.h>

int main(void)
{
    assert(rook_is_c_source_path("main.c"));
    assert(rook_is_c_source_path("include/ROOK.H"));
    assert(!rook_is_c_source_path("notes.txt"));
    assert(!rook_is_c_source_path("main"));
    assert(!rook_is_c_source_path(NULL));

    assert(rook_should_skip_entry(".git"));
    assert(rook_should_skip_entry("build"));
    assert(rook_should_skip_entry("node_modules"));
    assert(rook_should_skip_entry(".env"));
    assert(rook_should_skip_entry(".rook-build"));
    assert(!rook_should_skip_entry("src"));
    assert(!rook_should_skip_entry("main.c"));
    assert(!rook_should_skip_entry(".gitignore"));

    puts("file utility tests passed");
    return 0;
}
