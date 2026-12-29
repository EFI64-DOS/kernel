#ifndef FREESTANDING_DIRENT_H
#define FREESTANDING_DIRENT_H

#include <sys/types.h>
#ifdef __cplusplus
extern "C" {
#endif

#define DT_UNKNOWN 0
#define DT_DIR     4
#define DT_REG     8

struct dirent {
    unsigned char d_type;
    char d_name[256];
};

typedef struct _DIR DIR;

DIR *opendir(const char *name);
struct dirent *readdir(DIR *dir);
int closedir(DIR *dir);
int alphasort(const struct dirent **a, const struct dirent **b);
int scandir(const char *path, struct dirent ***list,
            int (*filter)(const struct dirent *),
            int (*compare)(const struct dirent **, const struct dirent **));

// The caller keeps an opaque handle and consumes only the entry name.
void *kernel_opendir(const char *name);
const char *kernel_readdir_name(void *dirp);
int kernel_closedir(void *dirp);

#ifdef __cplusplus
}
#endif

#endif
