#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

static void usage(FILE *stream)
{
    fprintf(stream,
        "Usage:\n"
        "  winiso-slim list <input.iso>\n"
        "  winiso-slim build <input.iso> <image-index> <output.iso>\n\n"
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

static int run_build(const char *iso, const char *index, const char *output)
{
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
    if (result == 0)
        result = run(rebuild);

    remove_temp(temp, source);
    (void)unlink(slimmed);
    (void)rmdir(temp);
    return result == 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
    if (argc == 3 && strcmp(argv[1], "list") == 0)
        return run_list(argv[2]);
    if (argc == 5 && strcmp(argv[1], "build") == 0)
        return run_build(argv[2], argv[3], argv[4]);
    usage(argc == 1 ? stdout : stderr);
    return argc == 1 ? 0 : 2;
}
