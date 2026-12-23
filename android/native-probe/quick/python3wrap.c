#define _GNU_SOURCE
#include <errno.h>
#include <libgen.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void set_if_unset(const char *key, const char *val) {
    const char *cur = getenv(key);
    if (!cur || !cur[0]) setenv(key, val, 1);
}

static void prepend_path_env(const char *key, const char *prefix) {
    const char *cur = getenv(key);
    if (!cur || !cur[0]) {
        setenv(key, prefix, 1);
        return;
    }
    if (strstr(cur, prefix) != NULL) return;
    size_t len = strlen(prefix) + 1 + strlen(cur) + 1;
    char *buf = malloc(len);
    if (!buf) return;
    snprintf(buf, len, "%s:%s", prefix, cur);
    setenv(key, buf, 1);
    free(buf);
}

int main(int argc, char **argv) {
    char root[PATH_MAX] = {};
    const char *env_rt = getenv("XDG_RUNTIME_DIR");
    if (!env_rt || !env_rt[0]) env_rt = getenv("SFOS_RUNTIME");
    if (env_rt && env_rt[0] && strlen(env_rt) < sizeof(root)) {
        strcpy(root, env_rt);
    } else if (argc > 0 && argv[0] && argv[0][0] == '/') {
        char tmp[PATH_MAX];
        snprintf(tmp, sizeof(tmp), "%s", argv[0]);
        char *d1 = dirname(tmp);
        if (d1 && strcmp(d1, "/") != 0) {
            char tmp2[PATH_MAX];
            snprintf(tmp2, sizeof(tmp2), "%s", d1);
            char *base = strrchr(tmp2, '/');
            if (base && strcmp(base, "/bin") == 0) *base = '\0';
            snprintf(root, sizeof(root), "%s", tmp2[0] ? tmp2 : ".");
        }
    }
    if (!root[0]) {
        if (!getcwd(root, sizeof(root))) strcpy(root, ".");
    }

    char ld[PATH_MAX], pybin[PATH_MAX], sfosfs[PATH_MAX], pyhome[PATH_MAX], pypath[PATH_MAX * 2],
         gipath[PATH_MAX], bindir[PATH_MAX], sesbus[PATH_MAX + 16], sysbus[PATH_MAX + 16];
    snprintf(ld, sizeof(ld), "%s/ld-linux-aarch64.so.1", root);
    snprintf(pybin, sizeof(pybin), "%s/python3.11", root);
    snprintf(sfosfs, sizeof(sfosfs), "%s/libsfosfs.so", root);
    snprintf(pyhome, sizeof(pyhome), "%s/usr", root);
    snprintf(pypath, sizeof(pypath),
             "%s/usr/lib64/python3.11:%s/usr/lib64/python3.11/lib-dynload:"
             "%s/usr/lib64/python3.11/site-packages:%s/usr/lib/python3.11/site-packages",
             root, root, root, root);
    snprintf(gipath, sizeof(gipath), "%s/usr/lib64/girepository-1.0", root);
    snprintf(bindir, sizeof(bindir), "%s/bin", root);
    snprintf(sesbus, sizeof(sesbus), "unix:path=%s/user-bus", root);
    snprintf(sysbus, sizeof(sysbus), "unix:path=%s/device-bus", root);

    set_if_unset("XDG_RUNTIME_DIR", root);
    set_if_unset("DBUS_SESSION_BUS_ADDRESS", sesbus);
    set_if_unset("DBUS_SYSTEM_BUS_ADDRESS", sysbus);
    set_if_unset("PYTHONHOME", pyhome);
    prepend_path_env("PYTHONPATH", pypath);
    set_if_unset("PYTHONDONTWRITEBYTECODE", "1");
    prepend_path_env("GI_TYPELIB_PATH", gipath);
    prepend_path_env("LD_LIBRARY_PATH", root);
    prepend_path_env("PATH", bindir);

    const char *cur_preload = getenv("LD_PRELOAD");
    int add_preload = (access(sfosfs, R_OK) == 0) && (!cur_preload || !strstr(cur_preload, "libsfosfs.so"));
    if (add_preload) prepend_path_env("LD_PRELOAD", sfosfs);

    char **nargv = calloc((size_t)argc + 6, sizeof(char *));
    if (!nargv) return 127;
    size_t k = 0;
    nargv[k++] = ld;
    nargv[k++] = "--inhibit-cache";
    if (add_preload) {
        nargv[k++] = "--preload";
        nargv[k++] = sfosfs;
    }
    nargv[k++] = pybin;
    for (int i = 1; i < argc; ++i) nargv[k++] = argv[i];
    nargv[k] = NULL;

    execv(ld, nargv);
    fprintf(stderr, "python3wrap: exec %s failed: %s\n", ld, strerror(errno));
    return 127;
}
