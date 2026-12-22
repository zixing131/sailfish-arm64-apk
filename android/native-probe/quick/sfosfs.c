#define _GNU_SOURCE
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static char g_root[PATH_MAX];
static size_t g_root_len = 0;
static int g_root_inited = 0;
static int g_fs_disabled = 0;
static int g_shm_alpha = 0;

static void init_root(void) {
    if (g_root_inited) return;
    g_root_inited = 1;
    const char *no_map = getenv("SFOS_FS_NO_MAP");
    if (no_map && no_map[0] == '1') g_fs_disabled = 1;
    const char *shm_alpha = getenv("SFOS_SHM_ALPHA");
    if (shm_alpha && shm_alpha[0] == '1') g_shm_alpha = 1;
    const char *env = getenv("XDG_RUNTIME_DIR");
    if (env && env[0]) {
        size_t len = strlen(env);
        if (len < sizeof(g_root)) {
            memcpy(g_root, env, len + 1);
            g_root_len = len;
        }
    }
}

__attribute__((constructor))
static void sfosfs_ctor(void) {
    init_root();
}

static int raw_access(const char *path, int mode) {
    static int (*real_fn)(const char *, int) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "access");
    return real_fn ? real_fn(path, mode) : -1;
}

static const char *map_path(const char *path, char *buf, size_t sz) {
    if (!g_root_inited) init_root();
    if (g_fs_disabled || !path || path[0] != '/' || (path[1] != 'u' && path[1] != 'e')) return path;
    if (!g_root_len) return path;
    if (path[1] == 'u') {
        if (strncmp(path, "/usr/libexec/", 13) == 0) {
            if (strcmp(path + 13, "ambience-wallpaper-tool") == 0) {
                static const char suffix[] = "/ambience-wallpaper-tool";
                if (g_root_len + sizeof(suffix) <= sz) {
                    memcpy(buf, g_root, g_root_len);
                    memcpy(buf + g_root_len, suffix, sizeof(suffix));
                    return buf;
                }
                return path;
            }
        } else if (strncmp(path, "/usr/local/bin/", 15) == 0) {
            const char *name = path + 15;
            if (name[0] && !strchr(name, '/')) {
                int n = snprintf(buf, sz, "%s/usr/libexec/%s", g_root, name);
                if (n > 0 && (size_t)n < sz && raw_access(buf, F_OK) == 0) return buf;
            }
            return path;
        } else if (strncmp(path, "/usr/share/", 11) != 0
                && strncmp(path, "/usr/lib64/", 11) != 0
                && strncmp(path, "/usr/lib/", 9) != 0) {
            return path;
        }
    } else {
        if (strncmp(path, "/etc/ssu/", 9) != 0
                && strncmp(path, "/etc/zypp/", 10) != 0
                && strcmp(path, "/etc/locale.conf") != 0
                && strcmp(path, "/etc/hw-release") != 0
                && strcmp(path, "/etc/os-release") != 0) {
            return path;
        }
    }
    size_t plen = strlen(path);
    if (g_root_len + plen + 1 > sz) return path;
    memcpy(buf, g_root, g_root_len);
    memcpy(buf + g_root_len, path, plen + 1);
    return buf;
}

FILE *fopen(const char *path, const char *mode) {
    static FILE *(*real_fn)(const char *, const char *) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "fopen");
    char buf[PATH_MAX];
    return real_fn(map_path(path, buf, sizeof(buf)), mode);
}

FILE *fopen64(const char *path, const char *mode) {
    static FILE *(*real_fn)(const char *, const char *) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "fopen64");
    char buf[PATH_MAX];
    return real_fn(map_path(path, buf, sizeof(buf)), mode);
}

int open(const char *path, int flags, ...) {
    static int (*real_fn)(const char *, int, ...) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "open");
    char buf[PATH_MAX];
    const char *p = map_path(path, buf, sizeof(buf));
    if (flags & (O_CREAT | O_TMPFILE)) {
        va_list ap;
        va_start(ap, flags);
        mode_t mode = (mode_t)va_arg(ap, int);
        va_end(ap);
        return real_fn(p, flags, mode);
    }
    return real_fn(p, flags);
}

int open64(const char *path, int flags, ...) {
    static int (*real_fn)(const char *, int, ...) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "open64");
    char buf[PATH_MAX];
    const char *p = map_path(path, buf, sizeof(buf));
    if (flags & (O_CREAT | O_TMPFILE)) {
        va_list ap;
        va_start(ap, flags);
        mode_t mode = (mode_t)va_arg(ap, int);
        va_end(ap);
        return real_fn(p, flags, mode);
    }
    return real_fn(p, flags);
}

int openat(int dirfd, const char *path, int flags, ...) {
    static int (*real_fn)(int, const char *, int, ...) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "openat");
    char buf[PATH_MAX];
    const char *p = map_path(path, buf, sizeof(buf));
    if (flags & (O_CREAT | O_TMPFILE)) {
        va_list ap;
        va_start(ap, flags);
        mode_t mode = (mode_t)va_arg(ap, int);
        va_end(ap);
        return real_fn(dirfd, p, flags, mode);
    }
    return real_fn(dirfd, p, flags);
}

int openat64(int dirfd, const char *path, int flags, ...) {
    static int (*real_fn)(int, const char *, int, ...) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "openat64");
    char buf[PATH_MAX];
    const char *p = map_path(path, buf, sizeof(buf));
    if (flags & (O_CREAT | O_TMPFILE)) {
        va_list ap;
        va_start(ap, flags);
        mode_t mode = (mode_t)va_arg(ap, int);
        va_end(ap);
        return real_fn(dirfd, p, flags, mode);
    }
    return real_fn(dirfd, p, flags);
}

int access(const char *path, int mode) {
    char buf[PATH_MAX];
    return raw_access(map_path(path, buf, sizeof(buf)), mode);
}

int faccessat(int dirfd, const char *path, int mode, int flags) {
    static int (*real_fn)(int, const char *, int, int) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "faccessat");
    char buf[PATH_MAX];
    return real_fn(dirfd, map_path(path, buf, sizeof(buf)), mode, flags);
}

DIR *opendir(const char *path) {
    static DIR *(*real_fn)(const char *) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "opendir");
    char buf[PATH_MAX];
    return real_fn(map_path(path, buf, sizeof(buf)));
}

int stat(const char *path, struct stat *st) {
    static int (*real_fn)(const char *, struct stat *) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "stat");
    char buf[PATH_MAX];
    return real_fn(map_path(path, buf, sizeof(buf)), st);
}

int stat64(const char *path, struct stat64 *st) {
    static int (*real_fn)(const char *, struct stat64 *) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "stat64");
    char buf[PATH_MAX];
    return real_fn(map_path(path, buf, sizeof(buf)), st);
}

int lstat(const char *path, struct stat *st) {
    static int (*real_fn)(const char *, struct stat *) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "lstat");
    char buf[PATH_MAX];
    return real_fn(map_path(path, buf, sizeof(buf)), st);
}

int lstat64(const char *path, struct stat64 *st) {
    static int (*real_fn)(const char *, struct stat64 *) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "lstat64");
    char buf[PATH_MAX];
    return real_fn(map_path(path, buf, sizeof(buf)), st);
}

int fstatat(int dirfd, const char *path, struct stat *st, int flags) {
    static int (*real_fn)(int, const char *, struct stat *, int) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "fstatat");
    char buf[PATH_MAX];
    return real_fn(dirfd, map_path(path, buf, sizeof(buf)), st, flags);
}

int fstatat64(int dirfd, const char *path, struct stat64 *st, int flags) {
    static int (*real_fn)(int, const char *, struct stat64 *, int) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "fstatat64");
    char buf[PATH_MAX];
    return real_fn(dirfd, map_path(path, buf, sizeof(buf)), st, flags);
}

int __xstat(int ver, const char *path, struct stat *st) {
    static int (*real_fn)(int, const char *, struct stat *) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "__xstat");
    char buf[PATH_MAX];
    return real_fn(ver, map_path(path, buf, sizeof(buf)), st);
}

int __lxstat(int ver, const char *path, struct stat *st) {
    static int (*real_fn)(int, const char *, struct stat *) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "__lxstat");
    char buf[PATH_MAX];
    return real_fn(ver, map_path(path, buf, sizeof(buf)), st);
}

int __xstat64(int ver, const char *path, struct stat64 *st) {
    static int (*real_fn)(int, const char *, struct stat64 *) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "__xstat64");
    char buf[PATH_MAX];
    return real_fn(ver, map_path(path, buf, sizeof(buf)), st);
}

int __lxstat64(int ver, const char *path, struct stat64 *st) {
    static int (*real_fn)(int, const char *, struct stat64 *) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "__lxstat64");
    char buf[PATH_MAX];
    return real_fn(ver, map_path(path, buf, sizeof(buf)), st);
}

int inotify_add_watch(int fd, const char *path, uint32_t mask) {
    static int (*real_fn)(int, const char *, uint32_t) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "inotify_add_watch");
    char buf[PATH_MAX];
    return real_fn(fd, map_path(path, buf, sizeof(buf)), mask);
}

static int run_mapped_exec(const char *path, char *const argv[], char *const envp[], int use_path) {
    static int (*real_execve)(const char *, char *const [], char *const []) = NULL;
    static int (*real_execv)(const char *, char *const []) = NULL;
    static int (*real_execvp)(const char *, char *const []) = NULL;
    static int (*real_execvpe)(const char *, char *const [], char *const []) = NULL;
    if (!real_execve) real_execve = dlsym(RTLD_NEXT, "execve");
    if (!real_execv) real_execv = dlsym(RTLD_NEXT, "execv");
    if (!real_execvp) real_execvp = dlsym(RTLD_NEXT, "execvp");
    if (!real_execvpe) real_execvpe = dlsym(RTLD_NEXT, "execvpe");
    char buf[PATH_MAX];
    const char *p = map_path(path, buf, sizeof(buf));
    const char *root = getenv("XDG_RUNTIME_DIR");
    if (root && root[0] && p && strstr(p, "/ambience-wallpaper-tool")) {
        char ld[PATH_MAX];
        int n = snprintf(ld, sizeof(ld), "%s/ld-linux-aarch64.so.1", root);
        if (n > 0 && (size_t)n < sizeof(ld)) {
            size_t argc = 0;
            while (argv[argc]) ++argc;
            char **nargv = calloc(argc + 3, sizeof(char *));
            if (nargv) {
                nargv[0] = ld;
                nargv[1] = "--inhibit-cache";
                nargv[2] = (char *)p;
                for (size_t i = 1; i < argc; ++i) nargv[i + 2] = argv[i];
                nargv[argc + 2] = NULL;
                int rc = envp ? real_execve(ld, nargv, envp) : real_execv(ld, nargv);
                free(nargv);
                return rc;
            }
        }
    }
    if (envp) return use_path ? real_execvpe(p, argv, envp) : real_execve(p, argv, envp);
    return use_path ? real_execvp(p, argv) : real_execv(p, argv);
}

int execve(const char *path, char *const argv[], char *const envp[]) {
    return run_mapped_exec(path, argv, envp, 0);
}

int execv(const char *path, char *const argv[]) {
    return run_mapped_exec(path, argv, NULL, 0);
}

int execvp(const char *path, char *const argv[]) {
    return run_mapped_exec(path, argv, NULL, 1);
}

int execvpe(const char *path, char *const argv[], char *const envp[]) {
    return run_mapped_exec(path, argv, envp, 1);
}

// Turnip's Wayland WSI tags ANGLE's alpha-bearing wl_shm buffers as XRGB8888 (1).
// Reporting ARGB8888 (0) in Lipstick enables Qt SceneGraph blending over ApplicationBackground.
uint32_t wl_shm_buffer_get_format(void *buffer) {
    static uint32_t (*real_fn)(void *) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "wl_shm_buffer_get_format");
    uint32_t fmt = real_fn ? real_fn(buffer) : 0;
    if (!g_root_inited) init_root();
    if (g_shm_alpha && fmt == 1) return 0;
    return fmt;
}
