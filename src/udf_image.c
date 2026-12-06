#include "udf_image.h"
#include <errno.h>

#ifdef HAVE_LIBUDFREAD
#include <udfread/udfread.h>

#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

int udf_image_available(void)
{
    return 1;
}

int udf_image_probe(const char *image)
{
    udfread *udf = udfread_init();
    if (!udf)
        return -1;
    int result = udfread_open(udf, image) == 0 ? 1 : 0;
    udfread_close(udf);
    return result;
}

static int copy_file(udfread *udf, const char *source_path, const char *destination)
{
    UDFFILE *source = udfread_file_open(udf, source_path);
    if (!source) {
        errno = ENOENT;
        return -1;
    }
    int output = open(destination, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (output < 0) {
        udfread_file_close(source);
        return -1;
    }

    unsigned char buffer[1024 * 1024];
    int result = 0;
    for (;;) {
        ssize_t count = udfread_file_read(source, buffer, sizeof(buffer));
        if (count < 0) {
            result = -1;
            errno = EIO;
            break;
        }
        if (count == 0)
            break;
        size_t offset = 0;
        while (offset < (size_t)count) {
            ssize_t written = write(output, buffer + offset, (size_t)count - offset);
            if (written < 0) {
                if (errno == EINTR)
                    continue;
                result = -1;
                break;
            }
            offset += (size_t)written;
        }
        if (result < 0)
            break;
    }

    int saved_errno = errno;
    if (close(output) < 0 && result == 0) {
        result = -1;
        saved_errno = errno;
    }
    udfread_file_close(source);
    if (result < 0)
        (void)unlink(destination);
    errno = saved_errno;
    return result;
}

int udf_image_extract_file(const char *image, const char *source_path,
                           const char *destination)
{
    udfread *udf = udfread_init();
    if (!udf)
        return -1;
    int result = udfread_open(udf, image) < 0 ? -1 : copy_file(udf, source_path, destination);
    udfread_close(udf);
    return result;
}

static int safe_name(const char *name)
{
    return name && *name && strcmp(name, ".") != 0 && strcmp(name, "..") != 0 &&
           !strchr(name, '/') && !strchr(name, '\\');
}

static int extract_directory(udfread *udf, const char *source_dir,
                             const char *target_dir, unsigned int depth)
{
    if (depth > 128) {
        errno = ELOOP;
        return -1;
    }
    UDFDIR *directory = udfread_opendir(udf, source_dir);
    if (!directory)
        return -1;
    struct udfread_dirent entry;
    int result = 0;
    while (udfread_readdir(directory, &entry)) {
        if (!safe_name(entry.d_name))
            continue;
        char source_path[PATH_MAX], target_path[PATH_MAX];
        int source_len = snprintf(source_path, sizeof(source_path), "%s/%s",
                                  strcmp(source_dir, "/") == 0 ? "" : source_dir,
                                  entry.d_name);
        int target_len = snprintf(target_path, sizeof(target_path), "%s/%s",
                                  target_dir, entry.d_name);
        if (source_len < 0 || source_len >= (int)sizeof(source_path) ||
            target_len < 0 || target_len >= (int)sizeof(target_path)) {
            errno = ENAMETOOLONG;
            result = -1;
            break;
        }
        if (entry.d_type == UDF_DT_DIR) {
            if (mkdir(target_path, 0755) < 0 ||
                extract_directory(udf, source_path, target_path, depth + 1) < 0) {
                result = -1;
                break;
            }
        } else if (entry.d_type == UDF_DT_REG) {
            if (copy_file(udf, source_path, target_path) < 0) {
                result = -1;
                break;
            }
        }
    }
    udfread_closedir(directory);
    return result;
}

int udf_image_extract_tree(const char *image, const char *destination)
{
    udfread *udf = udfread_init();
    if (!udf)
        return -1;
    int result = udfread_open(udf, image);
    if (result == 0) {
        if (mkdir(destination, 0755) < 0)
            result = -1;
        else
            result = extract_directory(udf, "/", destination, 0);
    }
    udfread_close(udf);
    return result;
}

#else

int udf_image_available(void)
{
    return 0;
}

int udf_image_probe(const char *image)
{
    (void)image;
    return 0;
}

int udf_image_extract_file(const char *image, const char *source_path,
                           const char *destination)
{
    (void)image;
    (void)source_path;
    (void)destination;
    errno = ENOTSUP;
    return -1;
}

int udf_image_extract_tree(const char *image, const char *destination)
{
    (void)image;
    (void)destination;
    errno = ENOTSUP;
    return -1;
}

#endif
