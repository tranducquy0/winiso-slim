#include "win10_profile.h"

#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static const char *const app_prefixes[] = {
    "Microsoft.BingNews", "Microsoft.BingSports", "Microsoft.BingWeather",
    "Microsoft.GetHelp", "Microsoft.Getstarted", "Microsoft.Microsoft3DViewer",
    "Microsoft.MicrosoftOfficeHub", "Microsoft.MicrosoftSolitaireCollection",
    "Microsoft.MixedReality.Portal", "Microsoft.Office.OneNote", "Microsoft.People",
    "Microsoft.SkypeApp", "Microsoft.WindowsFeedbackHub", "Microsoft.WindowsMaps",
    "Microsoft.XboxApp", "Microsoft.XboxGameOverlay", "Microsoft.XboxGamingOverlay",
    "Microsoft.XboxIdentityProvider", "Microsoft.YourPhone", "Microsoft.ZuneMusic",
    "Microsoft.ZuneVideo"
};

static int run(char *const argv[])
{
    pid_t pid = fork();
    if (pid < 0) {
        perror("fork");
        return -1;
    }
    if (pid == 0) {
        execvp(argv[0], argv);
        fprintf(stderr, "winiso-slim: cannot run %s: %s\n", argv[0], strerror(errno));
        _exit(127);
    }
    int status;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            perror("waitpid");
            return -1;
        }
    }
    return WIFEXITED(status) && WEXITSTATUS(status) == 0 ? 0 : -1;
}

static int join(char *out, size_t size, const char *a, const char *b)
{
    int n = snprintf(out, size, "%s/%s", a, b);
    return n >= 0 && (size_t)n < size ? 0 : -1;
}

static int is_dir(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static int child_dir_ci(const char *parent, const char *name, char *out, size_t size)
{
    DIR *dir = opendir(parent);
    if (!dir)
        return -1;
    struct dirent *entry;
    int found = -1;
    while ((entry = readdir(dir)) != NULL) {
        if (strcasecmp(entry->d_name, name) == 0) {
            if (join(out, size, parent, entry->d_name) == 0 && is_dir(out))
                found = 0;
            break;
        }
    }
    closedir(dir);
    return found;
}

static int child_file_ci(const char *parent, const char *name, char *out, size_t size)
{
    DIR *dir = opendir(parent);
    if (!dir)
        return -1;
    struct dirent *entry;
    int found = -1;
    while ((entry = readdir(dir)) != NULL) {
        if (strcasecmp(entry->d_name, name) == 0) {
            struct stat st;
            if (join(out, size, parent, entry->d_name) == 0 && stat(out, &st) == 0 && S_ISREG(st.st_mode))
                found = 0;
            break;
        }
    }
    closedir(dir);
    return found;
}

static int resolve_dir(const char *root, const char *const parts[], size_t count,
                       char *out, size_t size)
{
    char current[PATH_MAX];
    if (snprintf(current, sizeof(current), "%s", root) >= (int)sizeof(current))
        return -1;
    for (size_t i = 0; i < count; i++) {
        char next[PATH_MAX];
        if (child_dir_ci(current, parts[i], next, sizeof(next)) < 0)
            return -1;
        strcpy(current, next);
    }
    if (snprintf(out, size, "%s", current) >= (int)size)
        return -1;
    return 0;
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
        if (join(child, sizeof(child), path, entry->d_name) < 0 || remove_tree(child) < 0) {
            result = -1;
            break;
        }
    }
    closedir(dir);
    if (result == 0)
        result = rmdir(path);
    return result;
}

static int matches_prefix(const char *name)
{
    for (size_t i = 0; i < sizeof(app_prefixes) / sizeof(app_prefixes[0]); i++) {
        size_t n = strlen(app_prefixes[i]);
        if (strncasecmp(name, app_prefixes[i], n) == 0 &&
            (name[n] == '_' || name[n] == '\0'))
            return 1;
    }
    return 0;
}

static char *find_app_repository(const char *root)
{
    static const char *const candidates[][4] = {
        {"ProgramData", "Microsoft", "Windows", "AppRepository"},
        {"Windows", "System32", "AppRepository", NULL},
        {"Windows", "AppRepository", NULL, NULL}
    };
    static const size_t lengths[] = {4, 3, 2};
    for (size_t i = 0; i < sizeof(lengths) / sizeof(lengths[0]); i++) {
        char repo[PATH_MAX];
        if (resolve_dir(root, candidates[i], lengths[i], repo, sizeof(repo)) == 0) {
            char packages[PATH_MAX];
            if (child_dir_ci(repo, "Packages", packages, sizeof(packages)) == 0)
                return strdup(packages);
        }
    }
    return NULL;
}

static int write_deprovision_reg(const char *reg_path, char **names, size_t count)
{
    FILE *file = fopen(reg_path, "w");
    if (!file) {
        perror("fopen registry patch");
        return -1;
    }
    fprintf(file, "Windows Registry Editor Version 5.00\n\n");
    for (size_t i = 0; i < count; i++) {
        const char *name = names[i];
        const char *last = strrchr(name, '_');
        const char *first = strchr(name, '_');
        if (!last || !first || last == first || strchr(name, '"') || strchr(name, '\\')) {
            fprintf(stderr, "winiso-slim: unexpected AppX package identity: %s\n", name);
            fclose(file);
            return -1;
        }
        size_t base_len = (size_t)(first - name);
        fprintf(file,
            "[-HKEY_LOCAL_MACHINE\\SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Appx\\AppxAllUserStore\\InboxApplications\\%s]\n\n"
            "[-HKEY_LOCAL_MACHINE\\SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Appx\\AppxAllUserStore\\Applications\\%s]\n\n"
            "[HKEY_LOCAL_MACHINE\\SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Appx\\AppxAllUserStore\\Deprovisioned\\%.*s_%s]\n\n",
            name, name, (int)base_len, name, last + 1);
    }
    int result = ferror(file) ? -1 : 0;
    if (fclose(file) != 0)
        result = -1;
    return result;
}

static int merge_registry(const char *hive, const char *prefix, const char *reg_path)
{
    char *args[] = {"hivexregedit", "--merge", "--prefix", (char *)prefix,
                    (char *)hive, (char *)reg_path, NULL};
    return run(args);
}

static int write_basic_registry(const char *software_reg, const char *user_reg)
{
    FILE *file = fopen(software_reg, "w");
    if (!file) {
        perror("fopen basic SOFTWARE patch");
        return -1;
    }
    fputs("Windows Registry Editor Version 5.00\n\n"
          "[HKEY_LOCAL_MACHINE\\SOFTWARE\\Policies]\n\n"
          "[HKEY_LOCAL_MACHINE\\SOFTWARE\\Policies\\Microsoft]\n\n"
          "[HKEY_LOCAL_MACHINE\\SOFTWARE\\Policies\\Microsoft\\Windows]\n\n"
          "[HKEY_LOCAL_MACHINE\\SOFTWARE\\Policies\\Microsoft\\Windows\\CloudContent]\n"
          "\"DisableWindowsConsumerFeatures\"=dword:00000001\n\n"
          "[HKEY_LOCAL_MACHINE\\SOFTWARE\\Policies\\Microsoft\\Windows\\DataCollection]\n"
          "\"AllowTelemetry\"=dword:00000000\n\n"
          "[HKEY_LOCAL_MACHINE\\SOFTWARE\\Policies\\Microsoft\\Windows\\OneDrive]\n"
          "\"DisableFileSyncNGSC\"=dword:00000001\n", file);
    int result = ferror(file) ? -1 : 0;
    if (fclose(file) != 0)
        result = -1;
    if (result < 0)
        return result;

    file = fopen(user_reg, "w");
    if (!file) {
        perror("fopen basic user patch");
        return -1;
    }
    fputs("Windows Registry Editor Version 5.00\n\n"
          "[HKEY_CURRENT_USER\\Software]\n\n"
          "[HKEY_CURRENT_USER\\Software\\Microsoft]\n\n"
          "[HKEY_CURRENT_USER\\Software\\Microsoft\\Windows]\n\n"
          "[HKEY_CURRENT_USER\\Software\\Microsoft\\Windows\\CurrentVersion]\n\n"
          "[HKEY_CURRENT_USER\\Software\\Microsoft\\Windows\\CurrentVersion\\ContentDeliveryManager]\n"
          "\"ContentDeliveryAllowed\"=dword:00000000\n"
          "\"PreInstalledAppsEnabled\"=dword:00000000\n"
          "\"SilentInstalledAppsEnabled\"=dword:00000000\n"
          "\"SoftLandingEnabled\"=dword:00000000\n"
          "\"SubscribedContentEnabled\"=dword:00000000\n"
          "\"SystemPaneSuggestionsEnabled\"=dword:00000000\n\n"
          "[HKEY_CURRENT_USER\\Software\\Microsoft\\Windows\\CurrentVersion\\AdvertisingInfo]\n"
          "\"Enabled\"=dword:00000000\n\n"
          "[HKEY_CURRENT_USER\\Software\\Microsoft\\Windows\\CurrentVersion\\Privacy]\n"
          "\"TailoredExperiencesWithDiagnosticDataEnabled\"=dword:00000000\n\n"
          "[HKEY_CURRENT_USER\\Software\\Microsoft\\InputPersonalization]\n"
          "\"RestrictImplicitInkCollection\"=dword:00000001\n"
          "\"RestrictImplicitTextCollection\"=dword:00000001\n\n"
          "[HKEY_CURRENT_USER\\Software\\Microsoft\\Speech_OneCore]\n\n"
          "[HKEY_CURRENT_USER\\Software\\Microsoft\\Speech_OneCore\\Settings]\n\n"
          "[HKEY_CURRENT_USER\\Software\\Microsoft\\Speech_OneCore\\Settings\\OnlineSpeechPrivacy]\n"
          "\"HasAccepted\"=dword:00000000\n", file);
    result = ferror(file) ? -1 : 0;
    if (fclose(file) != 0)
        result = -1;
    return result;
}

int win10_profile_apply(const char *wim_path, const char *work_dir, int basic_mode,
                        const char *advanced_hive, const char *advanced_reg)
{
    char mount[PATH_MAX], reg_path[PATH_MAX], software_reg[PATH_MAX], user_reg[PATH_MAX];
    if (join(mount, sizeof(mount), work_dir, "win10-mount") < 0 ||
        join(reg_path, sizeof(reg_path), work_dir, "win10-deprovision.reg") < 0 ||
        join(software_reg, sizeof(software_reg), work_dir, "win10-basic-software.reg") < 0 ||
        join(user_reg, sizeof(user_reg), work_dir, "win10-basic-user.reg") < 0) {
        fprintf(stderr, "winiso-slim: profile working path too long\n");
        return -1;
    }
    if (mkdir(mount, 0700) < 0 && errno != EEXIST) {
        perror("mkdir profile mount");
        return -1;
    }
    char *mount_args[] = {"wimlib-imagex", "mountrw", (char *)wim_path, "1", mount, NULL};
    if (run(mount_args) < 0)
        return -1;

    int result = -1;
    char windows[PATH_MAX], config[PATH_MAX], software[PATH_MAX], default_user[PATH_MAX], ntuser[PATH_MAX];
    const char *win_parts[] = {"Windows"};
    const char *cfg_parts[] = {"Windows", "System32", "config"};
    const char *apps_parts[] = {"Program Files", "WindowsApps"};
    char apps[PATH_MAX];
    if (resolve_dir(mount, win_parts, 1, windows, sizeof(windows)) < 0 ||
        resolve_dir(mount, cfg_parts, 3, config, sizeof(config)) < 0 ||
        child_file_ci(config, "SOFTWARE", software, sizeof(software)) < 0) {
        fprintf(stderr, "winiso-slim: Windows 10 image is missing required AppX paths\n");
        goto finish;
    }
    /* SOFTWARE is a hive file, not a directory. */
    if (access(software, R_OK | W_OK) < 0) {
        fprintf(stderr, "winiso-slim: Windows SOFTWARE registry hive not found/readable\n");
        goto finish;
    }
    if (basic_mode) {
        if (resolve_dir(mount, apps_parts, 2, apps, sizeof(apps)) < 0) {
            fprintf(stderr, "winiso-slim: WindowsApps directory not found\n");
            goto finish;
        }
        const char *users_parts[] = {"Users", "Default"};
        if (resolve_dir(mount, users_parts, 2, default_user, sizeof(default_user)) < 0 ||
            child_file_ci(default_user, "NTUSER.DAT", ntuser, sizeof(ntuser)) < 0 ||
            access(ntuser, R_OK | W_OK) < 0) {
            fprintf(stderr, "winiso-slim: default-user NTUSER.DAT hive not found/readable\n");
            goto finish;
        }
    }

    char **removed = NULL;
    size_t removed_count = 0;
    if (basic_mode) {
    DIR *dir = opendir(apps);
    if (!dir) {
        perror("opendir WindowsApps");
        goto finish;
    }
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        if (entry->d_name[0] == '.' || !matches_prefix(entry->d_name))
            continue;
        char package[PATH_MAX];
        if (join(package, sizeof(package), apps, entry->d_name) < 0 || !is_dir(package))
            continue;
        char *copy = strdup(entry->d_name);
        if (!copy) {
            perror("strdup package identity");
            closedir(dir);
            goto cleanup_names;
        }
        char **next = realloc(removed, (removed_count + 1) * sizeof(*removed));
        if (!next) {
            free(copy);
            perror("realloc package list");
            closedir(dir);
            goto cleanup_names;
        }
        removed = next;
        removed[removed_count++] = copy;
    }
    closedir(dir);

    char *repository = find_app_repository(mount);
    for (size_t i = 0; i < removed_count; i++) {
        char package[PATH_MAX];
        if (join(package, sizeof(package), apps, removed[i]) < 0 || remove_tree(package) < 0) {
            fprintf(stderr, "winiso-slim: failed removing AppX payload %s: %s\n", removed[i], strerror(errno));
            free(repository);
            goto cleanup_names;
        }
        if (repository && join(package, sizeof(package), repository, removed[i]) == 0 &&
            is_dir(package) && remove_tree(package) < 0) {
            fprintf(stderr, "winiso-slim: failed removing AppRepository record %s\n", removed[i]);
            free(repository);
            goto cleanup_names;
        }
        fprintf(stdout, "Removed provisioned app: %s\n", removed[i]);
    }
    free(repository);

    if (removed_count > 0) {
        if (write_deprovision_reg(reg_path, removed, removed_count) < 0)
            goto cleanup_names;
        if (merge_registry(software, "HKEY_LOCAL_MACHINE\\SOFTWARE", reg_path) < 0)
            goto cleanup_names;
    } else {
        puts("No matching provisioned apps found in this image.");
    }
        if (write_basic_registry(software_reg, user_reg) < 0 ||
            merge_registry(software, "HKEY_LOCAL_MACHINE\\SOFTWARE", software_reg) < 0 ||
            merge_registry(ntuser, "HKEY_CURRENT_USER", user_reg) < 0)
            goto cleanup_names;
        puts("Applied Win10 basic privacy and consumer-content tweaks.");
    }
    if (advanced_hive && advanced_reg) {
        const char *prefix = NULL;
        char hive[PATH_MAX];
        const char *hive_file = NULL;
        if (strcasecmp(advanced_hive, "SOFTWARE") == 0) {
            prefix = "HKEY_LOCAL_MACHINE\\SOFTWARE";
            hive_file = software;
        } else if (strcasecmp(advanced_hive, "SYSTEM") == 0) {
            prefix = "HKEY_LOCAL_MACHINE\\SYSTEM";
            if (child_file_ci(config, "SYSTEM", hive, sizeof(hive)) == 0)
                hive_file = hive;
        } else if (strcasecmp(advanced_hive, "DEFAULT") == 0) {
            prefix = "HKEY_USERS\\.DEFAULT";
            if (child_file_ci(config, "DEFAULT", hive, sizeof(hive)) == 0)
                hive_file = hive;
        } else if (strcasecmp(advanced_hive, "NTUSER") == 0) {
            prefix = "HKEY_CURRENT_USER";
            const char *users_parts[] = {"Users", "Default"};
            if (resolve_dir(mount, users_parts, 2, default_user, sizeof(default_user)) == 0 &&
                child_file_ci(default_user, "NTUSER.DAT", hive, sizeof(hive)) == 0)
                hive_file = hive;
        }
        if (!prefix || !hive_file || access(hive_file, R_OK | W_OK) < 0) {
            fprintf(stderr, "winiso-slim: selected offline registry hive is unavailable\n");
            goto cleanup_names;
        }
        if (merge_registry(hive_file, prefix, advanced_reg) < 0) {
            fprintf(stderr, "winiso-slim: advanced registry import failed\n");
            goto cleanup_names;
        }
        puts("Applied advanced registry edits.");
    }
    result = 0;

cleanup_names:
    for (size_t i = 0; i < removed_count; i++)
        free(removed[i]);
    free(removed);
finish:
    {
        char *unmount_args[] = {"wimlib-imagex", "unmount", mount,
                                result == 0 ? "--commit" : NULL, NULL};
        if (run(unmount_args) < 0) {
            fprintf(stderr, "winiso-slim: could not %s Win10 profile WIM mount\n",
                    result == 0 ? "commit" : "discard");
            result = -1;
        }
    }
    (void)unlink(reg_path);
    (void)unlink(software_reg);
    (void)unlink(user_reg);
    (void)rmdir(mount);
    return result;
}
