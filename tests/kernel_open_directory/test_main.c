#include "kernel.h"
#include "../kernel_test_host.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void *recomp_lookup(ULONG a) { (void)a; abort(); }
void *recomp_lookup_manual(ULONG a) { (void)a; abort(); }

/* Opens `xbox_path` through xbox_NtCreateFile and returns the NTSTATUS. */
static NTSTATUS open_path(const char *xbox_path, ULONG options)
{
    XBOX_ANSI_STRING name;
    XBOX_OBJECT_ATTRIBUTES attrs;
    XBOX_IO_STATUS_BLOCK ios;
    HANDLE h = NULL;
    NTSTATUS st;
    name.Length = name.MaximumLength = (USHORT)strlen(xbox_path);
    name.Buffer = (PCHAR)xbox_path;
    attrs.RootDirectory = NULL;
    attrs.ObjectName = &name;
    attrs.Attributes = 0;
    st = xbox_NtCreateFile(&h, GENERIC_READ, &attrs, &ios, NULL, 0,
                           1, XBOX_FILE_OPEN, options);
    if (NT_SUCCESS(st)) xbox_NtClose(h);
    return st;
}

int main(void)
{
    char dir[MAX_PATH], sub[MAX_PATH], save[MAX_PATH];
    int ok = 1;
    if (!xt_make_temp_dir(dir, sizeof dir) || !xt_make_temp_dir(save, sizeof save)) return 10;
    xt_join(sub, sizeof sub, dir, "SaveSlot");
    if (!xt_make_dir(sub)) return 10;
    xbox_path_init(dir, save);

    /* A title may open an existing directory without FILE_DIRECTORY_FILE. */
    if (open_path("D:\\SaveSlot", 0) != 0) { puts("FAIL open directory without FILE_DIRECTORY_FILE"); ok = 0; }
    /* FILE_NON_DIRECTORY_FILE must still refuse a directory. */
    if (open_path("D:\\SaveSlot", XBOX_FILE_NON_DIRECTORY_FILE) == 0) { puts("FAIL non-directory open of a directory succeeded"); ok = 0; }

    xt_remove_tree(dir); xt_remove_tree(save);
    if (!ok) return 1;
    puts("PASS: existing directory opens without FILE_DIRECTORY_FILE");
    return 0;
}
