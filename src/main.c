#include <errno.h>
#include <ctype.h>
#include <dirent.h>
#include <limits.h>
#include <stdint.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#include "win10_profile.h"
#include "bundle.h"
#include "udf_image.h"

static void usage(FILE *stream)
{
    fprintf(stream,
        "Usage:\n"
        "  winiso-slim list <input.iso>\n"
        "  winiso-slim build <input.iso> <image-index> <output.iso> [WIM-path ...]\n"
        "  winiso-slim build-win10 <input.iso> <image-index> <output.iso>\n"
        "  winiso-slim build-win10-drivers <input.iso> <image-index> <output.iso> <driver-dir>\n"
        "  winiso-slim build-win10-bundle <input.iso> <image-index> <output.iso> [--drivers DIR] [--software DIR --install-list FILE]\n"
        "  winiso-slim build-win10-advanced <input.iso> <image-index> <output.iso> <hive> <patch.reg>\n"
        "  winiso-slim tui\n\n"
        "Exports one Windows edition from sources/install.wim and writes a\n"
        "bootable ISO based on the original image.\n");
}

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
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        fprintf(stderr, "winiso-slim: %s failed\n", argv[0]);
        return -1;
    }
    return 0;
}

static struct termios tui_original_termios;
static int tui_terminal_saved;
static volatile sig_atomic_t tui_interrupt_pending;

static void restore_tui_terminal(void)
{
    if (tui_terminal_saved)
        (void)tcsetattr(STDIN_FILENO, TCSAFLUSH, &tui_original_termios);
}

static void tui_sigint_handler(int signal_number)
{
    (void)signal_number;
    tui_interrupt_pending = 1;
}

static int make_temp_dir(char *template, size_t size)
{
    const char suffix[] = "/winiso-slim.XXXXXX";
    const char *tmp = getenv("TMPDIR");
    if (!tmp || !*tmp)
        tmp = "/tmp";
    if (snprintf(template, size, "%s%s", tmp, suffix) >= (int)size) {
        fprintf(stderr, "winiso-slim: temporary path too long\n");
        return -1;
    }
    if (!mkdtemp(template)) {
        perror("mkdtemp");
        return -1;
    }
    return 0;
}

static void remove_temp(const char *dir, const char *wim)
{
    if (wim)
        (void)unlink(wim);
    if (dir)
        (void)rmdir(dir);
}

/* Extract either supported Windows install image. The returned path remains
 * inside temp; callers remove it with their other temporary files. */
static int extract_install_image(const char *iso, const char *wim_path,
                                 const char *esd_path, const char **source)
{
    char *extract_wim[] = {"xorriso", "-osirrox", "on", "-indev", (char *)iso,
                           "-extract", "/sources/install.wim", (char *)wim_path, NULL};
    if (run(extract_wim) == 0) {
        *source = wim_path;
        return 0;
    }
    (void)unlink(wim_path);
    char *extract_esd[] = {"xorriso", "-osirrox", "on", "-indev", (char *)iso,
                           "-extract", "/sources/install.esd", (char *)esd_path, NULL};
    if (run(extract_esd) == 0) {
        *source = esd_path;
        return 0;
    }
    (void)unlink(esd_path);
    fprintf(stderr,
            "winiso-slim: install.wim/esd is not visible in xorriso's ISO9660 tree.\n"
            "This ISO may store its Windows payload in a UDF-only tree (often the ISO9660 view\n"
            "contains only README.TXT); xorriso cannot read that tree. Enable libudfread\n"
            "support and mkisofs to process UDF-only Windows media.\n");
    return -1;
}

/* Return 1 if extracted from UDF, 0 if this is not a readable UDF image,
 * -1 on extraction errors, and -2 if UDF has no install WIM/ESD. */
static int extract_udf_install_image(const char *iso, const char *wim_path,
                                     const char *esd_path, const char **source)
{
    *source = NULL;
    if (!udf_image_available())
        return 0;
    int probe = udf_image_probe(iso);
    if (probe == 0)
        return 0;
    if (probe < 0) {
        errno = ENOMEM;
        perror("winiso-slim: cannot initialize UDF reader");
        return -1;
    }

    const char *iso_paths[] = {"/sources/install.wim", "/sources/install.esd"};
    const char *disk_paths[] = {wim_path, esd_path};
    for (size_t i = 0; i < 2; i++) {
        if (udf_image_extract_file(iso, iso_paths[i], disk_paths[i]) == 0) {
            *source = disk_paths[i];
            return 1;
        }
        if (errno == ENOENT)
            continue;
        if (errno == ENOSPC) {
            fprintf(stderr,
                    "winiso-slim: not enough free space under TMPDIR for UDF extraction.\n"
                    "This ISO's install.wim is about 3.9 GB; a full build also stages the\n"
                    "entire UDF tree. Set TMPDIR to a disk-backed directory with enough space.\n");
        } else {
            perror("winiso-slim: cannot extract Windows image from UDF");
        }
        fprintf(stderr,
                "UDF builds also stage a full copy of the ISO filesystem under TMPDIR.\n");
        return -1;
    }
    fprintf(stderr, "winiso-slim: UDF tree has no /sources/install.wim or install.esd\n");
    return -2;
}

static int run_list(const char *iso)
{
    char temp[PATH_MAX];
    if (make_temp_dir(temp, sizeof(temp)) < 0)
        return 1;

    char extracted[PATH_MAX], extracted_esd[PATH_MAX];
    if (snprintf(extracted, sizeof(extracted), "%s/install.wim", temp) >= (int)sizeof(extracted)) {
        remove_temp(temp, NULL);
        return 1;
    }
    if (snprintf(extracted_esd, sizeof(extracted_esd), "%s/install.esd", temp) >= (int)sizeof(extracted_esd)) {
        remove_temp(temp, NULL);
        fprintf(stderr, "winiso-slim: temporary path too long\n");
        return 1;
    }
    const char *source = NULL;
    int udf_result = extract_udf_install_image(iso, extracted, extracted_esd, &source);
    int result;
    if (udf_result == 0)
        result = extract_install_image(iso, extracted, extracted_esd, &source);
    else if (udf_result > 0)
        result = 0;
    else
        result = -1;
    if (result == 0) {
        char *info[] = {"wimlib-imagex", "info", (char *)source, NULL};
        result = run(info);
    }
    remove_temp(temp, extracted);
    (void)unlink(extracted_esd);
    return result == 0 ? 0 : 1;
}

static int valid_wim_path(const char *path)
{
    if (!path || path[0] != '/' || path[1] == '\0')
        return 0;
    if (strstr(path, "\"") || strstr(path, "\n") || strstr(path, "\r"))
        return 0;
    for (const char *part = path + 1; *part;) {
        const char *slash = strchr(part, '/');
        size_t len = slash ? (size_t)(slash - part) : strlen(part);
        if (len == 2 && part[0] == '.' && part[1] == '.')
            return 0;
        if (!slash)
            break;
        part = slash + 1;
    }
    return 1;
}

static int copy_local_file(const char *source, const char *destination)
{
    FILE *input = fopen(source, "rb");
    if (!input)
        return -1;
    FILE *output = fopen(destination, "wb");
    if (!output) {
        fclose(input);
        return -1;
    }
    char buffer[1024 * 1024];
    int result = 0;
    size_t count;
    while ((count = fread(buffer, 1, sizeof(buffer), input)) > 0) {
        if (fwrite(buffer, 1, count, output) != count) {
            result = -1;
            break;
        }
    }
    if (ferror(input))
        result = -1;
    if (fclose(input) != 0)
        result = -1;
    if (fclose(output) != 0)
        result = -1;
    return result;
}

static int copy_local_tree(const char *source, const char *destination)
{
    struct stat st;
    if (lstat(source, &st) < 0 || S_ISLNK(st.st_mode))
        return -1;
    if (S_ISREG(st.st_mode))
        return copy_local_file(source, destination);
    if (!S_ISDIR(st.st_mode)) {
        errno = EINVAL;
        return -1;
    }
    if (mkdir(destination, 0755) < 0 && errno != EEXIST)
        return -1;
    if (stat(destination, &st) < 0 || !S_ISDIR(st.st_mode)) {
        errno = ENOTDIR;
        return -1;
    }
    DIR *dir = opendir(source);
    if (!dir)
        return -1;
    int result = 0;
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
            continue;
        char from[PATH_MAX], to[PATH_MAX];
        int from_len = snprintf(from, sizeof(from), "%s/%s", source, entry->d_name);
        int to_len = snprintf(to, sizeof(to), "%s/%s", destination, entry->d_name);
        if (from_len < 0 || from_len >= (int)sizeof(from) ||
            to_len < 0 || to_len >= (int)sizeof(to) || copy_local_tree(from, to) < 0) {
            result = -1;
            break;
        }
    }
    if (closedir(dir) < 0)
        result = -1;
    return result;
}

static int rebuild_udf_iso(const char *iso, const char *output, const char *slimmed,
                           const char *temp, int is_esd, const char *driver_stage,
                           const char *oem_stage)
{
    char tree[PATH_MAX], wim_in_tree[PATH_MAX], esd_in_tree[PATH_MAX];
    char bios_boot[PATH_MAX], efi_boot[PATH_MAX];
    if (snprintf(tree, sizeof(tree), "%s/udf-tree", temp) >= (int)sizeof(tree) ||
        snprintf(wim_in_tree, sizeof(wim_in_tree), "%s/sources/install.wim", tree) >= (int)sizeof(wim_in_tree) ||
        snprintf(esd_in_tree, sizeof(esd_in_tree), "%s/sources/install.esd", tree) >= (int)sizeof(esd_in_tree) ||
        snprintf(bios_boot, sizeof(bios_boot), "%s/boot/etfsboot.com", tree) >= (int)sizeof(bios_boot) ||
        snprintf(efi_boot, sizeof(efi_boot), "%s/efi/microsoft/boot/efisys.bin", tree) >= (int)sizeof(efi_boot)) {
        fprintf(stderr, "winiso-slim: UDF staging path too long\n");
        return -1;
    }
    if (udf_image_extract_tree(iso, tree) < 0) {
        perror("winiso-slim: cannot extract UDF tree");
        (void)bundle_stage_cleanup(tree);
        return -1;
    }
    if (is_esd && unlink(esd_in_tree) < 0) {
        perror("winiso-slim: cannot replace install.esd in UDF tree");
        (void)bundle_stage_cleanup(tree);
        return -1;
    }
    if (!is_esd && unlink(wim_in_tree) < 0) {
        perror("winiso-slim: cannot replace install.wim in UDF tree");
        (void)bundle_stage_cleanup(tree);
        return -1;
    }
    if (copy_local_file(slimmed, wim_in_tree) < 0) {
        perror("winiso-slim: cannot stage slimmed install.wim");
        (void)bundle_stage_cleanup(tree);
        return -1;
    }
    if (driver_stage) {
        char target[PATH_MAX];
        if (snprintf(target, sizeof(target), "%s/$WinPEDriver$", tree) >= (int)sizeof(target) ||
            copy_local_tree(driver_stage, target) < 0) {
            perror("winiso-slim: cannot stage UDF driver bundle");
            (void)bundle_stage_cleanup(tree);
            return -1;
        }
    }
    if (oem_stage) {
        char target[PATH_MAX];
        if (snprintf(target, sizeof(target), "%s/sources/$OEM$", tree) >= (int)sizeof(target) ||
            copy_local_tree(oem_stage, target) < 0) {
            perror("winiso-slim: cannot stage UDF software bundle");
            (void)bundle_stage_cleanup(tree);
            return -1;
        }
    }
    if (access(bios_boot, R_OK) < 0 || access(efi_boot, R_OK) < 0) {
        fprintf(stderr,
                "winiso-slim: UDF rebuild needs boot/etfsboot.com and "
                "efi/microsoft/boot/efisys.bin for BIOS and UEFI boot\n");
        (void)bundle_stage_cleanup(tree);
        return -1;
    }

    char *rebuild[] = {"mkisofs", "-o", (char *)output, "-udf", "-iso-level", "3",
                       "-J", "-joliet-long", "-V", "WINISO_SLIM",
                       "-b", "boot/etfsboot.com", "-no-emul-boot", "-boot-load-size", "8",
                       "-eltorito-alt-boot", "-eltorito-platform", "efi",
                       "-eltorito-boot", "efi/microsoft/boot/efisys.bin",
                       "-no-emul-boot", tree, NULL};
    int result = run(rebuild);
    (void)bundle_stage_cleanup(tree);
    return result;
}

static int run_build(const char *iso, const char *index, const char *output,
                     int path_count, char **paths)
{
    for (int i = 0; i < path_count; i++) {
        if (!valid_wim_path(paths[i])) {
            fprintf(stderr, "winiso-slim: invalid WIM path '%s' (use /path/inside/image)\n", paths[i]);
            return 2;
        }
    }
    struct stat input_stat, output_stat;
    if (strcmp(iso, output) == 0 ||
        (stat(iso, &input_stat) == 0 && stat(output, &output_stat) == 0 &&
         input_stat.st_dev == output_stat.st_dev && input_stat.st_ino == output_stat.st_ino)) {
        fprintf(stderr, "winiso-slim: output must not be the input ISO\n");
        return 1;
    }

    char temp[PATH_MAX];
    if (make_temp_dir(temp, sizeof(temp)) < 0)
        return 1;

    char source[PATH_MAX], source_esd[PATH_MAX], slimmed[PATH_MAX];
    if (snprintf(source, sizeof(source), "%s/install.wim", temp) >= (int)sizeof(source) ||
        snprintf(source_esd, sizeof(source_esd), "%s/install.esd", temp) >= (int)sizeof(source_esd) ||
        snprintf(slimmed, sizeof(slimmed), "%s/install-slim.wim", temp) >= (int)sizeof(slimmed)) {
        remove_temp(temp, NULL);
        fprintf(stderr, "winiso-slim: temporary path too long\n");
        return 1;
    }

    const char *input_image = NULL;
    int is_esd = 0, is_udf = 0;
    int udf_result = extract_udf_install_image(iso, source, source_esd, &input_image);
    int result;
    if (udf_result == 0)
        result = extract_install_image(iso, source, source_esd, &input_image);
    else if (udf_result > 0) {
        is_udf = 1;
        result = 0;
    } else {
        result = -1;
    }
    if (result == 0)
        is_esd = is_esd || strcmp(input_image, source_esd) == 0;
    char *export_image[] = {"wimlib-imagex", "export", (char *)input_image, (char *)index,
                            slimmed, "--compress=LZX", "--check", NULL};
    if (result == 0)
        result = run(export_image);
    for (int i = 0; result == 0 && i < path_count; i++) {
        size_t command_size = strlen(paths[i]) + sizeof("delete \"\"");
        char *command = malloc(command_size);
        if (!command) {
            perror("malloc");
            result = -1;
            break;
        }
        snprintf(command, command_size, "delete \"%s\"", paths[i]);
        char *update[] = {"wimlib-imagex", "update", slimmed, "1", "--command", command, NULL};
        result = run(update);
        free(command);
    }
    if (result == 0 && is_udf)
        result = rebuild_udf_iso(iso, output, slimmed, temp, is_esd, NULL, NULL);
    char *rebuild[20];
    size_t arg = 0;
    rebuild[arg++] = "xorriso";
    rebuild[arg++] = "-indev";
    rebuild[arg++] = (char *)iso;
    rebuild[arg++] = "-outdev";
    rebuild[arg++] = (char *)output;
    rebuild[arg++] = "-overwrite";
    rebuild[arg++] = "nondir";
    rebuild[arg++] = "-mkdir";
    rebuild[arg++] = "/sources";
    if (is_esd) {
        rebuild[arg++] = "-rm";
        rebuild[arg++] = "/sources/install.esd";
    }
    rebuild[arg++] = "-map";
    rebuild[arg++] = slimmed;
    rebuild[arg++] = "/sources/install.wim";
    rebuild[arg++] = "-boot_image";
    rebuild[arg++] = "any";
    rebuild[arg++] = "replay";
    rebuild[arg++] = "-commit";
    rebuild[arg] = NULL;
    if (result == 0 && !is_udf)
        result = run(rebuild);

    remove_temp(temp, source);
    (void)unlink(source_esd);
    (void)unlink(slimmed);
    (void)rmdir(temp);
    return result == 0 ? 0 : 1;
}

static int run_build_win10(const char *iso, const char *index, const char *output, int basic_mode,
                           const char *advanced_hive, const char *advanced_reg,
                           const char *driver_dir, const char *software_dir,
                           const char *install_list)
{
    struct stat input_stat, output_stat;
    if (strcmp(iso, output) == 0 ||
        (stat(iso, &input_stat) == 0 && stat(output, &output_stat) == 0 &&
         input_stat.st_dev == output_stat.st_dev && input_stat.st_ino == output_stat.st_ino)) {
        fprintf(stderr, "winiso-slim: output must not be the input ISO\n");
        return 1;
    }

    char temp[PATH_MAX], source_wim[PATH_MAX], source_esd[PATH_MAX], slimmed[PATH_MAX], stage[PATH_MAX];
    if (make_temp_dir(temp, sizeof(temp)) < 0)
        return 1;
    if (snprintf(source_wim, sizeof(source_wim), "%s/install.wim", temp) >= (int)sizeof(source_wim) ||
        snprintf(source_esd, sizeof(source_esd), "%s/install.esd", temp) >= (int)sizeof(source_esd) ||
        snprintf(slimmed, sizeof(slimmed), "%s/install-slim.wim", temp) >= (int)sizeof(slimmed) ||
        snprintf(stage, sizeof(stage), "%s/oem-stage", temp) >= (int)sizeof(stage)) {
        fprintf(stderr, "winiso-slim: temporary path too long\n");
        remove_temp(temp, NULL);
        return 1;
    }

    const char *source = NULL;
    int is_esd = 0, is_udf = 0;
    int udf_result = extract_udf_install_image(iso, source_wim, source_esd, &source);
    if (udf_result > 0) {
        is_udf = 1;
        is_esd = strcmp(source, source_esd) == 0;
    } else if (udf_result == 0) {
        char *extract_wim[] = {"xorriso", "-osirrox", "on", "-indev", (char *)iso,
                               "-extract", "/sources/install.wim", source_wim, NULL};
        char *extract_esd[] = {"xorriso", "-osirrox", "on", "-indev", (char *)iso,
                               "-extract", "/sources/install.esd", source_esd, NULL};
        if (run(extract_wim) == 0) {
            source = source_wim;
        } else {
            (void)unlink(source_wim);
            if (run(extract_esd) == 0) {
                source = source_esd;
                is_esd = 1;
            }
        }
    }
    if (udf_result < 0) {
        (void)unlink(source_wim);
        (void)unlink(source_esd);
        (void)unlink(slimmed);
        if (driver_dir || software_dir)
            (void)bundle_stage_cleanup(stage);
        (void)rmdir(temp);
        return 1;
    }
    if (!source) {
        fprintf(stderr, "winiso-slim: install.wim/esd was not found in the ISO\n");
        remove_temp(temp, source_esd);
        return 1;
    }
    char *export_image[] = {"wimlib-imagex", "export", (char *)source, (char *)index,
                            slimmed, "--compress=LZX", "--check", NULL};
    int result = run(export_image);
    if (result == 0 && (basic_mode || advanced_hive) &&
        win10_profile_apply(slimmed, temp, basic_mode, advanced_hive, advanced_reg) < 0)
        result = -1;
    if (result == 0 && driver_dir && bundle_stage_drivers(driver_dir, stage) < 0)
        result = -1;
    if (result == 0 && software_dir && bundle_stage_software(software_dir, install_list, stage) < 0)
        result = -1;

    char driver_stage[PATH_MAX], oem_stage[PATH_MAX];
    if (driver_dir && snprintf(driver_stage, sizeof(driver_stage), "%s/$WinPEDriver$", stage) >= (int)sizeof(driver_stage)) {
        fprintf(stderr, "winiso-slim: WinPE driver staging path too long\n");
        result = -1;
    }
    if (software_dir && snprintf(oem_stage, sizeof(oem_stage), "%s/$OEM$", stage) >= (int)sizeof(oem_stage)) {
        fprintf(stderr, "winiso-slim: OEM software staging path too long\n");
        result = -1;
    }
    char *rebuild[32];
    size_t arg = 0;
    rebuild[arg++] = "xorriso";
    rebuild[arg++] = "-indev";
    rebuild[arg++] = (char *)iso;
    rebuild[arg++] = "-outdev";
    rebuild[arg++] = (char *)output;
    /* Install.wim may be absent (ESD source) or present (WIM source). */
    rebuild[arg++] = "-overwrite";
    rebuild[arg++] = "nondir";
    rebuild[arg++] = "-mkdir";
    rebuild[arg++] = "/sources";
    if (is_esd) {
        rebuild[arg++] = "-rm";
        rebuild[arg++] = "/sources/install.esd";
    }
    rebuild[arg++] = "-map";
    rebuild[arg++] = slimmed;
    rebuild[arg++] = "/sources/install.wim";
    if (driver_dir) {
        rebuild[arg++] = "-map";
        rebuild[arg++] = driver_stage;
        rebuild[arg++] = "/$WinPEDriver$";
    }
    if (software_dir) {
        rebuild[arg++] = "-map";
        rebuild[arg++] = oem_stage;
        rebuild[arg++] = "/sources/$OEM$";
    }
    rebuild[arg++] = "-boot_image";
    rebuild[arg++] = "any";
    rebuild[arg++] = "replay";
    rebuild[arg++] = "-commit";
    rebuild[arg] = NULL;
    if (result == 0 && is_udf)
        result = rebuild_udf_iso(iso, output, slimmed, temp, is_esd,
                                 driver_dir ? driver_stage : NULL,
                                 software_dir ? oem_stage : NULL);
    else if (result == 0)
        result = run(rebuild);

    (void)unlink(source_wim);
    (void)unlink(source_esd);
    (void)unlink(slimmed);
    if (driver_dir || software_dir)
        (void)bundle_stage_cleanup(stage);
    (void)rmdir(temp);
    return result == 0 ? 0 : 1;
}

static int read_line(const char *prompt, char *buffer, size_t size)
{
    printf("%s", prompt);
    fflush(stdout);
    if (!fgets(buffer, (int)size, stdin))
        return -1;
    buffer[strcspn(buffer, "\r\n")] = '\0';

    /* TUI input is literal (there is no shell to remove path quotes). Accept
     * pasted paths such as '/home/user/Windows ISO.iso' and trim outer space. */
    char *start = buffer;
    while (*start && isspace((unsigned char)*start))
        start++;
    char *end = start + strlen(start);
    while (end > start && isspace((unsigned char)end[-1]))
        end--;
    *end = '\0';
    if (end - start >= 2 && (*start == '\'' || *start == '"') && end[-1] == *start) {
        start++;
        end[-1] = '\0';
        memmove(buffer, start, strlen(start) + 1);
    } else if (start != buffer) {
        memmove(buffer, start, strlen(start) + 1);
    }
    return 0;
}

static int safe_reg_path(const char *path)
{
    if (!path || !*path || path[0] == '\\' || path[strlen(path) - 1] == '\\')
        return 0;
    const char *segment = path;
    for (const char *p = path;; p++) {
        unsigned char ch = (unsigned char)*p;
        if (ch == '\\' || ch == '\0') {
            size_t len = (size_t)(p - segment);
            if (len == 0 || (len == 1 && segment[0] == '.') ||
                (len == 2 && segment[0] == '.' && segment[1] == '.'))
                return 0;
            if (ch == '\0')
                break;
            segment = p + 1;
        } else if (ch < 0x20 || strchr("[]", ch)) {
            return 0;
        }
    }
    return 1;
}

static int reg_escape(FILE *file, const char *value)
{
    for (const unsigned char *p = (const unsigned char *)value; *p; p++) {
        if (*p == '\\' || *p == '"')
            fputc('\\', file);
        if (*p < 0x20)
            return -1;
        fputc(*p, file);
    }
    return ferror(file) ? -1 : 0;
}

static int write_reg_key(FILE *file, const char *root, const char *key)
{
    char full[PATH_MAX];
    if (snprintf(full, sizeof(full), "%s", root) >= (int)sizeof(full))
        return -1;
    const char *part = key;
    for (const char *p = key;; p++) {
        if (*p == '\\' || *p == '\0') {
            size_t used = strlen(full);
            size_t len = (size_t)(p - part);
            if (used + len + 2 > sizeof(full))
                return -1;
            full[used] = '\\';
            memcpy(full + used + 1, part, len);
            full[used + 1 + len] = '\0';
            fprintf(file, "[%s]\n\n", full);
            if (*p == '\0')
                break;
            part = p + 1;
        }
    }
    return ferror(file) ? -1 : 0;
}

static int collect_advanced_patch(char *hive, size_t hive_size, char *patch, size_t patch_size)
{
    puts("Choose hive: 1 SOFTWARE, 2 SYSTEM, 3 DEFAULT, 4 default-user NTUSER.DAT");
    char choice[16];
    if (read_line("hive> ", choice, sizeof(choice)) < 0)
        return -1;
    const char *hive_name = NULL, *root = NULL;
    if (strcmp(choice, "1") == 0) { hive_name = "SOFTWARE"; root = "HKEY_LOCAL_MACHINE\\SOFTWARE"; }
    if (strcmp(choice, "2") == 0) { hive_name = "SYSTEM"; root = "HKEY_LOCAL_MACHINE\\SYSTEM"; }
    if (strcmp(choice, "3") == 0) { hive_name = "DEFAULT"; root = "HKEY_USERS\\.DEFAULT"; }
    if (strcmp(choice, "4") == 0) { hive_name = "NTUSER"; root = "HKEY_CURRENT_USER"; }
    if (!hive_name) {
        fprintf(stderr, "winiso-slim: invalid hive selection\n");
        return -1;
    }
    if (snprintf(hive, hive_size, "%s", hive_name) >= (int)hive_size)
        return -1;

    char template[] = "/tmp/winiso-advanced.XXXXXX";
    int fd = mkstemp(template);
    if (fd < 0) {
        perror("mkstemp registry patch");
        return -1;
    }
    if (snprintf(patch, patch_size, "%s", template) >= (int)patch_size) {
        close(fd);
        unlink(template);
        return -1;
    }
    FILE *file = fdopen(fd, "w");
    if (!file) {
        perror("fdopen registry patch");
        close(fd);
        unlink(template);
        return -1;
    }
    fputs("Windows Registry Editor Version 5.00\n\n", file);
    puts("Enter key paths relative to the selected hive; blank path finishes.");
    puts("Actions: set, delete-value, delete-key. Set types: string, dword, qword, binary, hex:<type-id>.");
    char key[PATH_MAX], action[32], value[PATH_MAX], type[32], data[PATH_MAX];
    int edits = 0, failed = 0;
    while (read_line("key> ", key, sizeof(key)) == 0 && key[0]) {
        if (!safe_reg_path(key)) {
            fprintf(stderr, "winiso-slim: invalid key path\n");
            failed = 1;
            break;
        }
        if (read_line("action> ", action, sizeof(action)) < 0) { failed = 1; break; }
        if (strcmp(action, "delete-key") == 0) {
            fprintf(file, "[-%s\\%s]\n\n", root, key);
            edits++;
            continue;
        }
        if (strcmp(action, "set") != 0 && strcmp(action, "delete-value") != 0) {
            fprintf(stderr, "winiso-slim: action must be set, delete-value, or delete-key\n");
            failed = 1;
            break;
        }
        if (read_line("value name (blank = default value): ", value, sizeof(value)) < 0) { failed = 1; break; }
        if (strchr(value, '\n') || strchr(value, '\r')) { failed = 1; break; }
        if (write_reg_key(file, root, key) < 0) { failed = 1; break; }
        if (value[0]) {
            fputc('"', file);
            if (reg_escape(file, value) < 0) { failed = 1; break; }
            fputs("\"=", file);
        } else {
            fputs("@=", file);
        }
        if (strcmp(action, "delete-value") == 0) {
            fputs("-\n\n", file);
            edits++;
            continue;
        }
        if (read_line("type> ", type, sizeof(type)) < 0 ||
            read_line("data> ", data, sizeof(data)) < 0) { failed = 1; break; }
        if (strcmp(type, "string") == 0) {
            fputc('"', file);
            if (reg_escape(file, data) < 0) { failed = 1; break; }
            fputs("\"", file);
        } else if (strcmp(type, "dword") == 0) {
            char *end = NULL;
            errno = 0;
            unsigned long v = strtoul(data, &end, 0);
            if (errno || !*data || *end || v > UINT32_MAX) { failed = 1; break; }
            fprintf(file, "dword:%08lx", v);
        } else if (strcmp(type, "qword") == 0) {
            char *end = NULL;
            errno = 0;
            unsigned long long v = strtoull(data, &end, 0);
            if (errno || !*data || *end) { failed = 1; break; }
            fprintf(file, "qword:%016llx", v);
        } else {
            const char *digits = data;
            unsigned int type_id = 3;
            if (strncmp(type, "hex:", 4) == 0) {
                char *end = NULL;
                unsigned long parsed = strtoul(type + 4, &end, 10);
                if (!*(type + 4) || *end || parsed > 0xffff) { failed = 1; break; }
                type_id = (unsigned int)parsed;
            } else if (strcmp(type, "binary") != 0) {
                fprintf(stderr, "winiso-slim: unknown registry type\n");
                failed = 1;
                break;
            }
            if (!*digits || strlen(digits) % 2 != 0) { failed = 1; break; }
            if (type_id == 3)
                fputs("hex:", file);
            else
                fprintf(file, "hex(%u):", type_id);
            for (size_t i = 0; digits[i]; i += 2) {
                if (!((digits[i] >= '0' && digits[i] <= '9') ||
                      (digits[i] >= 'a' && digits[i] <= 'f') ||
                      (digits[i] >= 'A' && digits[i] <= 'F')) ||
                    !((digits[i + 1] >= '0' && digits[i + 1] <= '9') ||
                      (digits[i + 1] >= 'a' && digits[i + 1] <= 'f') ||
                      (digits[i + 1] >= 'A' && digits[i + 1] <= 'F'))) {
                    failed = 1;
                    break;
                }
                fprintf(file, "%s%c%c", i ? "," : "", digits[i], digits[i + 1]);
            }
        }
        fputs("\n\n", file);
        edits++;
        if (failed)
            break;
    }
    if (ferror(file))
        failed = 1;
    if (fclose(file) != 0)
        failed = 1;
    if (failed || edits == 0) {
        if (!edits && !failed)
            fprintf(stderr, "winiso-slim: no advanced registry edits entered\n");
        unlink(patch);
        return -1;
    }
    return 0;
}

static int tui(void)
{
#define TUI_INPUT_FAILURE() do { if (tui_interrupt_pending) goto cancelled_input; return 1; } while (0)
    int selected = 0;
    const char *items[] = {"List Windows editions", "Build ISO / remove WIM paths",
                           "Remove things [CAREFUL]", "Add drivers / software", "Quit"};
    const int item_count = (int)(sizeof(items) / sizeof(items[0]));
    struct termios original, raw;
    int raw_enabled = isatty(STDIN_FILENO) && tcgetattr(STDIN_FILENO, &original) == 0;
    if (raw_enabled) {
        tui_original_termios = original;
        tui_terminal_saved = 1;
        (void)atexit(restore_tui_terminal);
    }
    struct sigaction interrupt_action;
    memset(&interrupt_action, 0, sizeof(interrupt_action));
    interrupt_action.sa_handler = tui_sigint_handler;
    sigemptyset(&interrupt_action.sa_mask);
    if (sigaction(SIGINT, &interrupt_action, NULL) < 0) {
        perror("sigaction");
        return 1;
    }
    if (raw_enabled) {
        raw = original;
        raw.c_lflag &= (tcflag_t)~(ICANON | ECHO);
        raw.c_cc[VMIN] = 1;
        raw.c_cc[VTIME] = 0;
        (void)tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw);
    }

    for (;;) {
        printf("\033[2J\033[Hwiniso-slim\n\nUse ↑/↓ or j/k, Enter to select, q to quit.\n\n");
        for (int i = 0; i < 5; i++)
            printf("%s %s\n", i == selected ? ">" : " ", items[i]);
        fflush(stdout);
        int key = getchar();
        if (tui_interrupt_pending) {
            tui_interrupt_pending = 0;
            clearerr(stdin);
            printf("\nCancelled; returning to menu.\n");
            continue;
        }
        if (key == EOF) {
            restore_tui_terminal();
            return 1;
        }
        if (key == 27) {
            int bracket = getchar();
            int arrow = bracket == '[' ? getchar() : EOF;
            if (arrow == 'B') selected = (selected + 1) % item_count;
            if (arrow == 'A') selected = (selected + item_count - 1) % item_count;
        }
        if (key == 'q' || key == 'Q') {
            restore_tui_terminal();
            return 0;
        }
        else if (key == 'j' || key == 'J' || key == 'B')
            selected = (selected + 1) % item_count;
        else if (key == 'k' || key == 'K' || key == 'A')
            selected = (selected + item_count - 1) % item_count;
        else if (key == '\n' || key == '\r') {
            if (raw_enabled)
                (void)tcsetattr(STDIN_FILENO, TCSAFLUSH, &original);
            if (selected == 4)
                return 0;
            char iso[PATH_MAX], index[64], output[PATH_MAX];
            if (selected == 0) {
                if (read_line("Input ISO: ", iso, sizeof(iso)) == 0)
                    (void)run_list(iso);
            } else if (selected == 1) {
                if (read_line("Input ISO: ", iso, sizeof(iso)) < 0 ||
                    read_line("Image index: ", index, sizeof(index)) < 0 ||
                    read_line("Output ISO: ", output, sizeof(output)) < 0)
                    TUI_INPUT_FAILURE();
                puts("Enter image paths to remove (example: /Windows/example). Empty line finishes.");
                char **paths = NULL;
                int count = 0;
                char path[PATH_MAX];
                while (read_line("remove> ", path, sizeof(path)) == 0 && path[0]) {
                    char **next = realloc(paths, (size_t)(count + 1) * sizeof(*paths));
                    if (!next) { perror("realloc"); free(paths); return 1; }
                    paths = next;
                    paths[count] = strdup(path);
                    if (!paths[count]) { perror("strdup"); break; }
                    count++;
                }
                if (tui_interrupt_pending) {
                    for (int i = 0; i < count; i++) free(paths[i]);
                    free(paths);
                    goto cancelled_input;
                }
                (void)run_build(iso, index, output, count, paths);
                for (int i = 0; i < count; i++) free(paths[i]);
                free(paths);
            } else if (selected == 2) {
                char mode[32];
                if (read_line("Mode [basic/advanced]: ", mode, sizeof(mode)) < 0)
                    TUI_INPUT_FAILURE();
                int basic_mode = strcmp(mode, "basic") == 0;
                if (!basic_mode && strcmp(mode, "advanced") != 0) {
                    fprintf(stderr, "winiso-slim: mode must be basic or advanced\n");
                    puts("Press Enter to return to menu.");
                    (void)getchar();
                    if (tui_interrupt_pending)
                        goto cancelled_input;
                    if (raw_enabled)
                        (void)tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw);
                    continue;
                }
                if (read_line("Input Windows 10 ISO: ", iso, sizeof(iso)) < 0 ||
                    read_line("Image index: ", index, sizeof(index)) < 0 ||
                    read_line("Output ISO: ", output, sizeof(output)) < 0)
                    TUI_INPUT_FAILURE();
                if (basic_mode) {
                    (void)run_build_win10(iso, index, output, 1, NULL, NULL, NULL, NULL, NULL);
                } else {
                    char hive[32], patch[PATH_MAX];
                    if (collect_advanced_patch(hive, sizeof(hive), patch, sizeof(patch)) < 0) {
                        if (tui_interrupt_pending)
                            goto cancelled_input;
                        puts("Press Enter to return to menu.");
                        (void)getchar();
                        if (tui_interrupt_pending)
                            goto cancelled_input;
                        if (raw_enabled)
                            (void)tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw);
                        continue;
                    }
                    (void)run_build_win10(iso, index, output, 0, hive, patch, NULL, NULL, NULL);
                    (void)unlink(patch);
                }
            } else {
                char drivers[PATH_MAX], software[PATH_MAX], install_list[PATH_MAX];
                if (read_line("Input Windows ISO: ", iso, sizeof(iso)) < 0 ||
                    read_line("Image index: ", index, sizeof(index)) < 0 ||
                    read_line("Output ISO: ", output, sizeof(output)) < 0 ||
                    read_line("Driver directory (blank to skip): ", drivers, sizeof(drivers)) < 0 ||
                    read_line("Software directory (blank to skip): ", software, sizeof(software)) < 0)
                    TUI_INPUT_FAILURE();
                if (software[0] && read_line("Installer list (filename<TAB>silent args): ",
                                             install_list, sizeof(install_list)) < 0)
                    TUI_INPUT_FAILURE();
                if (!drivers[0] && !software[0]) {
                    fprintf(stderr, "winiso-slim: choose a driver or software directory\n");
                } else {
                    (void)run_build_win10(iso, index, output, 0, NULL, NULL,
                                          drivers[0] ? drivers : NULL,
                                          software[0] ? software : NULL,
                                          software[0] ? install_list : NULL);
                }
            }
            if (tui_interrupt_pending)
                goto cancelled_input;
            puts("\nPress Enter to return to menu.");
            (void)getchar();
            if (tui_interrupt_pending)
                goto cancelled_input;
            if (raw_enabled)
                (void)tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw);
        }
        continue;

cancelled_input:
        tui_interrupt_pending = 0;
        clearerr(stdin);
        if (raw_enabled)
            (void)tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw);
        puts("\nCancelled; returning to menu.");
    }
#undef TUI_INPUT_FAILURE
}

int main(int argc, char **argv)
{
    if (argc == 3 && strcmp(argv[1], "list") == 0)
        return run_list(argv[2]);
    if (argc >= 5 && strcmp(argv[1], "build") == 0)
        return run_build(argv[2], argv[3], argv[4], argc - 5, &argv[5]);
    if (argc == 5 && strcmp(argv[1], "build-win10") == 0)
        return run_build_win10(argv[2], argv[3], argv[4], 1, NULL, NULL, NULL, NULL, NULL);
    if (argc == 7 && strcmp(argv[1], "build-win10-advanced") == 0)
        return run_build_win10(argv[2], argv[3], argv[4], 0, argv[5], argv[6], NULL, NULL, NULL);
    if (argc == 6 && strcmp(argv[1], "build-win10-drivers") == 0)
        return run_build_win10(argv[2], argv[3], argv[4], 0, NULL, NULL, argv[5], NULL, NULL);
    if (argc >= 5 && strcmp(argv[1], "build-win10-bundle") == 0) {
        const char *drivers = NULL, *software = NULL, *list = NULL;
        for (int i = 5; i < argc;) {
            if (i + 1 >= argc) {
                fprintf(stderr, "winiso-slim: option %s needs a value\n", argv[i]);
                return 2;
            }
            if (strcmp(argv[i], "--drivers") == 0)
                drivers = argv[i + 1];
            else if (strcmp(argv[i], "--software") == 0)
                software = argv[i + 1];
            else if (strcmp(argv[i], "--install-list") == 0)
                list = argv[i + 1];
            else {
                fprintf(stderr, "winiso-slim: unknown bundle option %s\n", argv[i]);
                return 2;
            }
            i += 2;
        }
        if ((!drivers && !software) || (!!software != !!list)) {
            fprintf(stderr, "winiso-slim: specify --drivers and/or both --software and --install-list\n");
            return 2;
        }
        return run_build_win10(argv[2], argv[3], argv[4], 0, NULL, NULL,
                               drivers, software, list);
    }
    if (argc == 2 && strcmp(argv[1], "tui") == 0)
        return tui();
    usage(argc == 1 ? stdout : stderr);
    return argc == 1 ? 0 : 2;
}
