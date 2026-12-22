#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(int argc, char **argv) {
    const char *work = getenv("XDG_RUNTIME_DIR");
    if (!work || !work[0]) return 1;

    const char *app_id = NULL;
    int cmd_start = -1;
    for (int i = 1; i < argc; ++i) {
        if (strncmp(argv[i], "--id=", 5) == 0 && argv[i][5]) {
            app_id = argv[i] + 5;
        } else if (strcmp(argv[i], "--id") == 0 && i + 1 < argc) {
            app_id = argv[++i];
        } else if (strncmp(argv[i], "--type=", 7) == 0 || strcmp(argv[i], "--single-instance") == 0
                   || strcmp(argv[i], "-s") == 0 || strcmp(argv[i], "-A") == 0 || strcmp(argv[i], "-n") == 0) {
            continue;
        } else if ((strcmp(argv[i], "--type") == 0 || strcmp(argv[i], "-d") == 0) && i + 1 < argc) {
            ++i;
        } else if (strcmp(argv[i], "--") == 0) {
            if (i + 1 < argc) cmd_start = i + 1;
            break;
        } else if (argv[i][0] != '-') {
            cmd_start = i;
            break;
        }
    }

    char loader[1024], quick[1024];
    snprintf(loader, sizeof(loader), "%s/ld-linux-aarch64.so.1", work);
    snprintf(quick, sizeof(quick), "%s/quick", work);

    if (app_id && app_id[0]) {
        const char *slash = strrchr(app_id, '/');
        const char *base = slash ? slash + 1 : app_id;
        char desktop[512];
        size_t len = strlen(base);
        if (len > 8 && strcmp(base + len - 8, ".desktop") == 0)
            snprintf(desktop, sizeof(desktop), "%s", base);
        else
            snprintf(desktop, sizeof(desktop), "%s.desktop", base);
        char *args[] = {loader, (char *)"--inhibit-cache", quick, (char *)"--xdg-open", desktop, NULL};
        execv(loader, args);
        return 127;
    }

    if (cmd_start > 0 && cmd_start < argc) {
        execvp(argv[cmd_start], &argv[cmd_start]);
        return 127;
    }
    return 1;
}
