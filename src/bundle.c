#include "bundle.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

static int path_join(char *out, size_t size, const char *a, const char *b)
{
    int n = snprintf(out, size, "%s/%s", a, b);
    return n >= 0 && (size_t)n < size ? 0 : -1;
}

static int mkdirs(const char *path)
{
    char copy[PATH_MAX];
    if (snprintf(copy, sizeof(copy), "%s", path) >= (int)sizeof(copy))
        return -1;
    for (char *p = copy + 1; *p; p++) {
        if (*p != '/')
            continue;
        *p = '\0';
        if (mkdir(copy, 0755) < 0 && errno != EEXIST)
            return -1;
        *p = '/';
    }
    if (mkdir(copy, 0755) < 0 && errno != EEXIST)
        return -1;
    struct stat st;
    return stat(copy, &st) == 0 && S_ISDIR(st.st_mode) ? 0 : -1;
}

static int copy_file(const char *source, const char *destination)
{
    int in = open(source, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (in < 0)
        return -1;
    int out = open(destination, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    if (out < 0) {
        close(in);
        return -1;
    }
    char buffer[65536];
    int result = 0;
    for (;;) {
        ssize_t n = read(in, buffer, sizeof(buffer));
        if (n == 0)
            break;
        if (n < 0) {
            if (errno == EINTR)
                continue;
            result = -1;
            break;
        }
        ssize_t offset = 0;
        while (offset < n) {
            ssize_t written = write(out, buffer + offset, (size_t)(n - offset));
            if (written < 0 && errno == EINTR)
                continue;
            if (written <= 0) {
                result = -1;
                break;
            }
            offset += written;
        }
        if (result < 0)
            break;
    }
    if (close(in) < 0)
        result = -1;
    if (close(out) < 0)
        result = -1;
    return result;
}

static int copy_tree(const char *source, const char *destination, size_t *inf_count)
{
    struct stat st;
    if (lstat(source, &st) < 0 || S_ISLNK(st.st_mode))
        return -1;
    if (S_ISREG(st.st_mode)) {
        const char *dot = strrchr(source, '.');
        if (dot && strcasecmp(dot, ".inf") == 0)
            (*inf_count)++;
        return copy_file(source, destination);
    }
    if (!S_ISDIR(st.st_mode) || mkdirs(destination) < 0)
        return -1;
    DIR *dir = opendir(source);
    if (!dir)
        return -1;
    struct dirent *entry;
    int result = 0;
    while ((entry = readdir(dir)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
            continue;
        char src[PATH_MAX], dst[PATH_MAX];
        if (path_join(src, sizeof(src), source, entry->d_name) < 0 ||
            path_join(dst, sizeof(dst), destination, entry->d_name) < 0 ||
            copy_tree(src, dst, inf_count) < 0) {
            result = -1;
            break;
        }
    }
    closedir(dir);
    return result;
}

static int remove_tree(const char *path)
{
    struct stat st;
    if (lstat(path, &st) < 0)
        return errno == ENOENT ? 0 : -1;
    if (!S_ISDIR(st.st_mode) || S_ISLNK(st.st_mode))
        return unlink(path);
    DIR *dir = opendir(path);
    if (!dir)
        return -1;
    struct dirent *entry;
    int result = 0;
    while ((entry = readdir(dir)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
            continue;
        char child[PATH_MAX];
        if (path_join(child, sizeof(child), path, entry->d_name) < 0 || remove_tree(child) < 0) {
            result = -1;
            break;
        }
    }
    closedir(dir);
    return result == 0 ? rmdir(path) : result;
}

int bundle_stage_drivers(const char *driver_dir, const char *stage_parent)
{
    struct stat st;
    if (stat(driver_dir, &st) < 0 || !S_ISDIR(st.st_mode)) {
        fprintf(stderr, "winiso-slim: driver source must be a directory\n");
        return -1;
    }
    char drivers[PATH_MAX];
    if (path_join(drivers, sizeof(drivers), stage_parent, "$WinPEDriver$") < 0 ||
        mkdirs(drivers) < 0) {
        fprintf(stderr, "winiso-slim: cannot create WinPE driver staging tree\n");
        return -1;
    }
    size_t inf_count = 0;
    if (copy_tree(driver_dir, drivers, &inf_count) < 0) {
        fprintf(stderr, "winiso-slim: failed copying driver directory: %s\n", strerror(errno));
        return -1;
    }
    if (inf_count == 0) {
        fprintf(stderr, "winiso-slim: driver directory contains no .inf files\n");
        return -1;
    }

    printf("Staged %zu driver INF file(s) under $WinPEDriver$.\n", inf_count);
    return 0;
}

int bundle_stage_cleanup(const char *stage_parent)
{
    return remove_tree(stage_parent);
}
