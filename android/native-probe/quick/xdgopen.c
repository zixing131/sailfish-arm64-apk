#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(int argc, char **argv) {
    if (argc < 2 || !argv[1] || !argv[1][0]) return 1;
    const char *work = getenv("XDG_RUNTIME_DIR");
    if (!work || !work[0]) return 1;
    char loader[1024], quick[1024];
    snprintf(loader, sizeof(loader), "%s/ld-linux-aarch64.so.1", work);
    snprintf(quick, sizeof(quick), "%s/quick", work);
    char *args[] = {loader, (char *)"--inhibit-cache", quick, (char *)"--xdg-open", argv[1], NULL};
    execv(loader, args);
    return 127;
}
