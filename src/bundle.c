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

static int safe_package_path(const char *path)
{
    if (!*path || path[0] == '/' || path[strlen(path) - 1] == '/')
        return 0;
    const char *part = path;
    for (const char *p = path;; p++) {
        unsigned char c = (unsigned char)*p;
        if (c == '/' || c == '\0') {
            size_t len = (size_t)(p - part);
            if (!len || (len == 1 && part[0] == '.') || (len == 2 && part[0] == '.' && part[1] == '.'))
                return 0;
            if (c == '\0')
                break;
            part = p + 1;
        } else if (!( (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                      (c >= '0' && c <= '9') || strchr(" _.-+", c))) {
            return 0;
        }
    }
    return 1;
}

static int safe_installer_args(const char *args)
{
    unsigned int quotes = 0;
    for (const unsigned char *p = (const unsigned char *)args; *p; p++) {
        if (*p == '"') {
            quotes++;
            continue;
        }
        if (!( (*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
               (*p >= '0' && *p <= '9') || strchr(" _.-+/:=\\,", *p)))
            return 0;
    }
    return quotes % 2 == 0;
}

static int write_software_commands(FILE *list, FILE *script,
                                   const char *software_dir, char *software_dest)
{
    char *line = NULL;
    size_t capacity = 0;
    ssize_t length;
    size_t entries = 0;
    while ((length = getline(&line, &capacity, list)) >= 0) {
        while (length > 0 && (line[length - 1] == '\n' || line[length - 1] == '\r'))
            line[--length] = '\0';
        if (!length || line[0] == '#')
            continue;
        char *tab = strchr(line, '\t');
        if (!tab) {
            fprintf(stderr, "winiso-slim: install list needs filename<TAB>silent-args lines\n");
            free(line);
            return -1;
        }
        *tab++ = '\0';
        if (!safe_package_path(line) || !safe_installer_args(tab)) {
            fprintf(stderr, "winiso-slim: unsafe installer filename or arguments in install list\n");
            free(line);
            return -1;
        }
        char source_file[PATH_MAX], dest_file[PATH_MAX], win_rel[PATH_MAX];
        if (path_join(source_file, sizeof(source_file), software_dir, line) < 0 ||
            path_join(dest_file, sizeof(dest_file), software_dest, line) < 0 ||
            snprintf(win_rel, sizeof(win_rel), "%s", line) >= (int)sizeof(win_rel)) {
            free(line);
            return -1;
        }
        struct stat st;
        if (lstat(source_file, &st) < 0 || S_ISLNK(st.st_mode) || !S_ISREG(st.st_mode)) {
            fprintf(stderr, "winiso-slim: installer file not found: %s\n", line);
            free(line);
            return -1;
        }
        for (char *p = win_rel; *p; p++)
            if (*p == '/')
                *p = '\\';
        const char *dot = strrchr(line, '.');
        if (!dot || (strcasecmp(dot, ".msi") != 0 && strcasecmp(dot, ".exe") != 0)) {
            fprintf(stderr, "winiso-slim: only .msi and .exe installers are supported: %s\n", line);
            free(line);
            return -1;
        }
        if (strcasecmp(dot, ".exe") == 0 && !*tab) {
            fprintf(stderr, "winiso-slim: EXE installers need explicit silent arguments: %s\n", line);
            free(line);
            return -1;
        }
        if (lstat(dest_file, &st) < 0 || S_ISLNK(st.st_mode) || !S_ISREG(st.st_mode)) {
            fprintf(stderr, "winiso-slim: installer wasn't copied into bundle: %s\n", line);
            free(line);
            return -1;
        }
        fprintf(script, "echo Installing %s >> \"%%LOG%%\"\r\n", line);
        if (strcasecmp(dot, ".msi") == 0) {
            fprintf(script,
                "msiexec.exe /i \"%%BUNDLE%%\\Software\\%s\" /qn /norestart %s >> \"%%LOG%%\" 2>&1\r\n"
                "if errorlevel 1 echo Installer failed: %s >> \"%%LOG%%\"\r\n",
                win_rel, tab, line);
        } else {
            fprintf(script,
                "start /wait \"\" \"%%BUNDLE%%\\Software\\%s\" %s >> \"%%LOG%%\" 2>&1\r\n"
                "if errorlevel 1 echo Installer failed: %s >> \"%%LOG%%\"\r\n",
                win_rel, tab, line);
        }
        if (ferror(script)) {
            free(line);
            return -1;
        }
        entries++;
    }
    free(line);
    if (ferror(list) || entries == 0) {
        fprintf(stderr, "winiso-slim: install list is empty or unreadable\n");
        return -1;
    }
    return 0;
}

int bundle_stage_software(const char *software_dir, const char *install_list,
                          const char *stage_parent)
{
    struct stat st;
    if (stat(software_dir, &st) < 0 || !S_ISDIR(st.st_mode)) {
        fprintf(stderr, "winiso-slim: software source must be a directory\n");
        return -1;
    }
    FILE *list = fopen(install_list, "r");
    if (!list) {
        perror("fopen software install list");
        return -1;
    }
    char oem[PATH_MAX], software_dest[PATH_MAX], script_dir[PATH_MAX], script_path[PATH_MAX];
    int failed = path_join(oem, sizeof(oem), stage_parent, "$OEM$") < 0 ||
        path_join(software_dest, sizeof(software_dest), oem, "$1/WinIsoBundle/Software") < 0 ||
        path_join(script_dir, sizeof(script_dir), oem, "$$/Setup/Scripts") < 0 ||
        mkdirs(software_dest) < 0 || mkdirs(script_dir) < 0 ||
        path_join(script_path, sizeof(script_path), script_dir, "SetupComplete.cmd") < 0;
    if (failed) {
        fclose(list);
        fprintf(stderr, "winiso-slim: cannot create software bundle staging tree\n");
        return -1;
    }
    size_t ignored_inf_count = 0;
    if (copy_tree(software_dir, software_dest, &ignored_inf_count) < 0) {
        fclose(list);
        fprintf(stderr, "winiso-slim: failed copying software directory: %s\n", strerror(errno));
        return -1;
    }
    FILE *script = fopen(script_path, "w");
    if (!script) {
        fclose(list);
        perror("fopen SetupComplete.cmd");
        return -1;
    }
    fputs("@echo off\r\n"
          "setlocal\r\n"
          "set \"BUNDLE=%SystemDrive%\\WinIsoBundle\"\r\n"
          "set \"LOG=%WINDIR%\\Setup\\Scripts\\WinIsoBundle.log\"\r\n",
          script);
    int result = write_software_commands(list, script, software_dir, software_dest);
    fclose(list);
    fputs("exit /b 0\r\n", script);
    if (ferror(script))
        result = -1;
    if (fclose(script) != 0)
        result = -1;
    if (result == 0)
        puts("Staged software installers and generated SetupComplete.cmd.");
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
