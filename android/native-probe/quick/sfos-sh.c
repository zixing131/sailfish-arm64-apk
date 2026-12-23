#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Static launcher for Sailfish virtual-rootfs shell (dynamic busybox ash + libsfosroot.so). */
int main(int argc, char **argv) {
    const char *rt = getenv("SFOS_RUNTIME");
    if (!rt || !rt[0]) rt = getenv("XDG_RUNTIME_DIR");
    if (!rt || !rt[0]) {
        /* Fallback to Android sh if runtime env is missing */
        execv("/system/bin/sh", argv);
        return 127;
    }

    char ld[PATH_MAX], bb[PATH_MAX], preload[PATH_MAX], vroot[PATH_MAX];
    snprintf(ld, sizeof(ld), "%s/ld-linux-aarch64.so.1", rt);
    snprintf(bb, sizeof(bb), "%s/busybox", rt);
    snprintf(preload, sizeof(preload), "%s/libsfosroot.so", rt);
    snprintf(vroot, sizeof(vroot), "%s/rootfs", rt);

    const char *real_home = getenv("SFOS_REAL_HOME");
    if (!real_home || !real_home[0]) {
        const char *h = getenv("HOME");
        if (h && strncmp(h, "/data/", 6) == 0) {
            setenv("SFOS_REAL_HOME", h, 1);
            real_home = h;
        }
    }

    int is_root = getenv("SFOS_ROOT_MODE") && strcmp(getenv("SFOS_ROOT_MODE"), "1") == 0;
    setenv("SFOS_VROOT", vroot, 1);
    setenv("SFOS_RUNTIME", rt, 1);
    setenv("SFOS_ROOT", vroot, 1);
    setenv("LD_LIBRARY_PATH", rt, 1);
    setenv("LD_PRELOAD", preload, 1);
    setenv("PATH", "/bin:/sbin:/usr/bin:/usr/sbin:/system/bin:/vendor/bin", 1);
    setenv("SHELL", "/bin/sh", 1);

    if (is_root) {
        setenv("USER", "root", 1);
        setenv("LOGNAME", "root", 1);
        setenv("PS1", "[root@SailfishOS \\w]# ", 1);
        if (!getenv("HOME") || strcmp(getenv("HOME"), "/home/defaultuser") != 0)
            setenv("HOME", "/root", 1);
    } else {
        setenv("USER", "defaultuser", 1);
        setenv("LOGNAME", "defaultuser", 1);
        setenv("HOME", "/home/defaultuser", 1);
        setenv("PS1", "[defaultuser@SailfishOS \\w]$ ", 1);
    }

    char **nargv = calloc((size_t)argc + 5, sizeof(char *));
    if (!nargv) return 1;
    const char *a0 = (argc > 0 && argv[0] && argv[0][0] == '-') ? "-sh" : "sh";
    nargv[0] = ld;
    nargv[1] = (char *)"--inhibit-cache";
    nargv[2] = (char *)"--argv0";
    nargv[3] = (char *)a0;
    nargv[4] = bb;
    for (int i = 1; i < argc; ++i) nargv[i + 4] = argv[i];
    nargv[argc + 4] = NULL;

    execv(ld, nargv);
    fprintf(stderr, "sfos-sh: exec %s failed: %s\n", ld, strerror(errno));
    return 126;
}
