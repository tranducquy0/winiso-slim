#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#include "win10_profile.h"

static void usage(FILE *stream)
{
    fprintf(stream,
        "Usage:\n"
        "  winiso-slim list <input.iso>\n"
        "  winiso-slim build <input.iso> <image-index> <output.iso> [WIM-path ...]\n"
        "  winiso-slim build-win10 <input.iso> <image-index> <output.iso>\n"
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

static int run_list(const char *iso)
{
    char temp[PATH_MAX];
    if (make_temp_dir(temp, sizeof(temp)) < 0)
        return 1;

    char extracted[PATH_MAX];
    if (snprintf(extracted, sizeof(extracted), "%s/install.wim", temp) >= (int)sizeof(extracted)) {
        remove_temp(temp, NULL);
        return 1;
    }

    char *extract[] = {"xorriso", "-osirrox", "on", "-indev", (char *)iso,
                       "-extract", "/sources/install.wim", extracted, NULL};
    int result = run(extract);
    if (result == 0) {
        char *info[] = {"wimlib-imagex", "info", extracted, NULL};
        result = run(info);
    }
    remove_temp(temp, extracted);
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

    char source[PATH_MAX], slimmed[PATH_MAX];
    if (snprintf(source, sizeof(source), "%s/install.wim", temp) >= (int)sizeof(source) ||
        snprintf(slimmed, sizeof(slimmed), "%s/install-slim.wim", temp) >= (int)sizeof(slimmed)) {
        remove_temp(temp, NULL);
        fprintf(stderr, "winiso-slim: temporary path too long\n");
        return 1;
    }

    char *extract[] = {"xorriso", "-osirrox", "on", "-indev", (char *)iso,
                       "-extract", "/sources/install.wim", source, NULL};
    char *export_image[] = {"wimlib-imagex", "export", source, (char *)index,
                            slimmed, "--compress=LZX", "--check", NULL};
    char *rebuild[] = {"xorriso", "-indev", (char *)iso, "-outdev", (char *)output,
                       "-map", slimmed, "/sources/install.wim",
                       "-boot_image", "any", "replay", "-commit", NULL};

    int result = run(extract);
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
    if (result == 0)
        result = run(rebuild);

    remove_temp(temp, source);
    (void)unlink(slimmed);
    (void)rmdir(temp);
    return result == 0 ? 0 : 1;
}

static int run_build_win10(const char *iso, const char *index, const char *output, int basic_mode)
{
    struct stat input_stat, output_stat;
    if (strcmp(iso, output) == 0 ||
        (stat(iso, &input_stat) == 0 && stat(output, &output_stat) == 0 &&
         input_stat.st_dev == output_stat.st_dev && input_stat.st_ino == output_stat.st_ino)) {
        fprintf(stderr, "winiso-slim: output must not be the input ISO\n");
        return 1;
    }

    char temp[PATH_MAX], source_wim[PATH_MAX], source_esd[PATH_MAX], slimmed[PATH_MAX];
    if (make_temp_dir(temp, sizeof(temp)) < 0)
        return 1;
    if (snprintf(source_wim, sizeof(source_wim), "%s/install.wim", temp) >= (int)sizeof(source_wim) ||
        snprintf(source_esd, sizeof(source_esd), "%s/install.esd", temp) >= (int)sizeof(source_esd) ||
        snprintf(slimmed, sizeof(slimmed), "%s/install-slim.wim", temp) >= (int)sizeof(slimmed)) {
        fprintf(stderr, "winiso-slim: temporary path too long\n");
        remove_temp(temp, NULL);
        return 1;
    }

    char *extract_wim[] = {"xorriso", "-osirrox", "on", "-indev", (char *)iso,
                           "-extract", "/sources/install.wim", source_wim, NULL};
    char *extract_esd[] = {"xorriso", "-osirrox", "on", "-indev", (char *)iso,
                           "-extract", "/sources/install.esd", source_esd, NULL};
    int is_esd = 0;
    if (run(extract_wim) < 0) {
        (void)unlink(source_wim);
        if (run(extract_esd) < 0) {
            fprintf(stderr, "winiso-slim: ISO must contain sources/install.wim or install.esd\n");
            remove_temp(temp, source_esd);
            return 1;
        }
        is_esd = 1;
    }
    const char *source = is_esd ? source_esd : source_wim;
    char *export_image[] = {"wimlib-imagex", "export", (char *)source, (char *)index,
                            slimmed, "--compress=LZX", "--check", NULL};
    int result = run(export_image);
    if (result == 0 && win10_profile_apply(slimmed, temp, basic_mode) < 0)
        result = -1;

    char *rebuild_wim[] = {"xorriso", "-indev", (char *)iso, "-outdev", (char *)output,
                           "-map", slimmed, "/sources/install.wim",
                           "-boot_image", "any", "replay", "-commit", NULL};
    char *rebuild_esd[] = {"xorriso", "-indev", (char *)iso, "-outdev", (char *)output,
                           "-rm", "/sources/install.esd",
                           "-map", slimmed, "/sources/install.wim",
                           "-boot_image", "any", "replay", "-commit", NULL};
    if (result == 0)
        result = run(is_esd ? rebuild_esd : rebuild_wim);

    (void)unlink(source_wim);
    (void)unlink(source_esd);
    (void)unlink(slimmed);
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
    return 0;
}

static int tui(void)
{
    int selected = 0;
    const char *items[] = {"List Windows editions", "Build ISO / remove WIM paths",
                           "Remove things [CAREFUL]", "Quit"};
    struct termios original, raw;
    int raw_enabled = isatty(STDIN_FILENO) && tcgetattr(STDIN_FILENO, &original) == 0;
    if (raw_enabled) {
        raw = original;
        raw.c_lflag &= (tcflag_t)~(ICANON | ECHO);
        raw.c_cc[VMIN] = 1;
        raw.c_cc[VTIME] = 0;
        (void)tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw);
    }

    for (;;) {
        printf("\033[2J\033[Hwiniso-slim\n\nUse ↑/↓ or j/k, Enter to select, q to quit.\n\n");
        for (int i = 0; i < 4; i++)
            printf("%s %s\n", i == selected ? ">" : " ", items[i]);
        fflush(stdout);
        int key = getchar();
        if (key == 27) {
            int bracket = getchar();
            int arrow = bracket == '[' ? getchar() : EOF;
            if (arrow == 'B') selected = (selected + 1) % 3;
            if (arrow == 'A') selected = (selected + 2) % 3;
        }
        if (key == 'q' || key == 'Q')
            selected = 2;
        else if (key == 'j' || key == 'J' || key == 'B')
            selected = (selected + 1) % 4;
        else if (key == 'k' || key == 'K' || key == 'A')
            selected = (selected + 3) % 4;
        else if (key == '\n' || key == '\r') {
            if (raw_enabled)
                (void)tcsetattr(STDIN_FILENO, TCSAFLUSH, &original);
            if (selected == 3)
                return 0;
            char iso[PATH_MAX], index[64], output[PATH_MAX];
            if (selected == 0) {
                if (read_line("Input ISO: ", iso, sizeof(iso)) == 0)
                    (void)run_list(iso);
            } else if (selected == 1) {
                if (read_line("Input ISO: ", iso, sizeof(iso)) < 0 ||
                    read_line("Image index: ", index, sizeof(index)) < 0 ||
                    read_line("Output ISO: ", output, sizeof(output)) < 0)
                    return 1;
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
                (void)run_build(iso, index, output, count, paths);
                for (int i = 0; i < count; i++) free(paths[i]);
                free(paths);
            } else {
                if (read_line("Input Windows 10 ISO: ", iso, sizeof(iso)) < 0 ||
                    read_line("Image index: ", index, sizeof(index)) < 0 ||
                    read_line("Output ISO: ", output, sizeof(output)) < 0)
                    return 1;
                (void)run_build_win10(iso, index, output, 1);
            }
            puts("\nPress Enter to return to menu.");
            (void)getchar();
            if (raw_enabled)
                (void)tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw);
        }
    }
}

int main(int argc, char **argv)
{
    if (argc == 3 && strcmp(argv[1], "list") == 0)
        return run_list(argv[2]);
    if (argc >= 5 && strcmp(argv[1], "build") == 0)
        return run_build(argv[2], argv[3], argv[4], argc - 5, &argv[5]);
    if (argc == 5 && strcmp(argv[1], "build-win10") == 0)
        return run_build_win10(argv[2], argv[3], argv[4], 1);
    if (argc == 2 && strcmp(argv[1], "tui") == 0)
        return tui();
    usage(argc == 1 ? stdout : stderr);
    return argc == 1 ? 0 : 2;
}
