#define _GNU_SOURCE
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static const char *map_path(const char *path, char *buf, size_t sz) {
    if (!path || path[0] != '/') return path;
    const char *root = getenv("XDG_RUNTIME_DIR");
    if (!root || !root[0]) return path;
    if (strcmp(path, "/usr/libexec/ambience-wallpaper-tool") == 0) {
        int n = snprintf(buf, sz, "%s/ambience-wallpaper-tool", root);
        return (n > 0 && (size_t)n < sz) ? buf : path;
    }
    if (strncmp(path, "/usr/share/", 11) != 0
            && strncmp(path, "/usr/lib64/", 11) != 0
            && strncmp(path, "/usr/lib/", 9) != 0
            && strncmp(path, "/etc/ssu/", 9) != 0
            && strncmp(path, "/etc/zypp/", 10) != 0
            && strcmp(path, "/etc/locale.conf") != 0
            && strcmp(path, "/etc/hw-release") != 0
            && strcmp(path, "/etc/os-release") != 0)
        return path;
    int n = snprintf(buf, sz, "%s%s", root, path);
    if (n <= 0 || (size_t)n >= sz) return path;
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

int access(const char *path, int mode) {
    static int (*real_fn)(const char *, int) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "access");
    char buf[PATH_MAX];
    return real_fn(map_path(path, buf, sizeof(buf)), mode);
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

int lstat(const char *path, struct stat *st) {
    static int (*real_fn)(const char *, struct stat *) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "lstat");
    char buf[PATH_MAX];
    return real_fn(map_path(path, buf, sizeof(buf)), st);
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
