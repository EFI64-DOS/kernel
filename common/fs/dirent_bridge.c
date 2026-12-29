#include <dirent.h>
#include <stdlib.h>
#include <string.h>
#include "fs.h"

struct _DIR {
    FsDirEntry *entries;
    uint32_t count;
    uint32_t index;
    struct dirent current;
};

DIR *opendir(const char *name) {
    if (!name) return NULL;
    FsDirEntry dirEntry;
    if (!FsFindPath((const CHAR8 *)name, &dirEntry) || !dirEntry.IsDirectory) return NULL;

    DIR *d = (DIR *)calloc(1, sizeof(DIR));
    if (!d) return NULL;
    // FsListDir stops when its output buffer fills. Retry until we have
    // the complete directory, including entries in later FAT clusters.
    for (uint32_t capacity = 64; ; capacity *= 2) {
        FsDirEntry *entries = realloc(d->entries, capacity * sizeof(*entries));
        if (!entries) {
            free(d->entries);
            free(d);
            return NULL;
        }
        d->entries = entries;
        d->count = FsListDir(&dirEntry, entries, capacity);
        if (d->count < capacity) break;
        if (capacity > UINT32_MAX / 2) {
            free(entries);
            free(d);
            return NULL;
        }
    }
    return d;
}

struct dirent *readdir(DIR *d) {
    if (!d || d->index >= d->count) return NULL;
    FsDirEntry *e = &d->entries[d->index++];
    d->current.d_type = e->IsDirectory ? DT_DIR : DT_REG;
    const char *n = (e->LongName[0] != '\0') ? (const char *)e->LongName : (const char *)e->Name;
    strncpy(d->current.d_name, n, sizeof(d->current.d_name) - 1);
    d->current.d_name[sizeof(d->current.d_name) - 1] = '\0';
    return &d->current;
}

int closedir(DIR *d) {
    if (d) free(d->entries);
    free(d);
    return 0;
}

int alphasort(const struct dirent **a, const struct dirent **b) {
    return strcmp((*a)->d_name, (*b)->d_name);
}

int scandir(
    const char *dirp,
    struct dirent ***namelist,
    int (*filter)(const struct dirent *),
    int (*compar)(const struct dirent **, const struct dirent **)
) {
    DIR *d = opendir(dirp);
    if (!d) return -1;

    struct dirent **list = calloc(d->count ? d->count : 1, sizeof(*list));
    if (!list) { closedir(d); return -1; }

    int count = 0;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (filter && !filter(ent)) continue;
        struct dirent *copy = (struct dirent *)malloc(sizeof(struct dirent));
        if (!copy) {
            while (count) free(list[--count]);
            free(list);
            closedir(d);
            return -1;
        }
        *copy = *ent;
        list[count++] = copy;
    }
    closedir(d);

    if (compar && count > 1) {
        for (int i = 0; i < count - 1; i++) {
            for (int j = i + 1; j < count; j++) {
                if (compar((const struct dirent **)&list[i], (const struct dirent **)&list[j]) > 0) {
                    struct dirent *tmp = list[i];
                    list[i] = list[j];
                    list[j] = tmp;
                }
            }
        }
    }

    *namelist = list;
    return count;
}

void *kernel_opendir(const char *name) {
    return (void *)opendir(name);
}

const char *kernel_readdir_name(void *dirp) {
    if (!dirp) return NULL;
    struct dirent *ent = readdir((DIR *)dirp);
    return ent ? ent->d_name : NULL;
}

int kernel_closedir(void *dirp) {
    if (!dirp) return -1;
    return closedir((DIR *)dirp);
}
