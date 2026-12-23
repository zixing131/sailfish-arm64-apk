#define _GNU_SOURCE
#include <dirent.h>
#include <dlfcn.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <pwd.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <unistd.h>

static char g_vroot[PATH_MAX];
static size_t g_vroot_len = 0;
static char g_runtime[PATH_MAX];
static size_t g_runtime_len = 0;
static char g_real_home[PATH_MAX];
static size_t g_real_home_len = 0;
static uid_t g_real_uid = (uid_t)-1;
static int g_inited = 0;

static void init_vroot(void) {
    if (g_inited) return;
    g_inited = 1;
    g_real_uid = (uid_t)syscall(SYS_getuid);
    const char *vr = getenv("SFOS_VROOT");
    if (vr && vr[0] == '/') {
        size_t n = strlen(vr);
        while (n > 1 && vr[n - 1] == '/') --n;
        if (n < sizeof(g_vroot)) {
            memcpy(g_vroot, vr, n);
            g_vroot[n] = '\0';
            g_vroot_len = n;
        }
    }
    const char *rt = getenv("SFOS_RUNTIME");
    if (!rt || !rt[0]) rt = getenv("XDG_RUNTIME_DIR");
    if (rt && rt[0] == '/') {
        size_t n = strlen(rt);
        while (n > 1 && rt[n - 1] == '/') --n;
        if (n < sizeof(g_runtime)) {
            memcpy(g_runtime, rt, n);
            g_runtime[n] = '\0';
            g_runtime_len = n;
        }
    }
    const char *rh = getenv("SFOS_REAL_HOME");
    if (rh && rh[0] == '/') {
        size_t n = strlen(rh);
        while (n > 1 && rh[n - 1] == '/') --n;
        if (n < sizeof(g_real_home)) {
            memcpy(g_real_home, rh, n);
            g_real_home[n] = '\0';
            g_real_home_len = n;
        }
    }
}

__attribute__((constructor))
static void sfosroot_ctor(void) {
    init_vroot();
}

static int is_root_mode(void) {
    const char *m = getenv("SFOS_ROOT_MODE");
    if (!m) return 1; /* When used via sfos-exec/rpm without SFOS_ROOT_MODE, behave as root */
    return strcmp(m, "1") == 0;
}

static int has_prefix(const char *path, const char *prefix) {
    size_t n = strlen(prefix);
    return strncmp(path, prefix, n) == 0 && (path[n] == '\0' || path[n] == '/');
}

static int is_passthrough(const char *path) {
    if (g_vroot_len && has_prefix(path, g_vroot)) return 1;
    if (g_runtime_len && has_prefix(path, g_runtime)) return 1;
    if (g_real_home_len && has_prefix(path, g_real_home)) return 1;
    return has_prefix(path, "/proc")
        || has_prefix(path, "/sys")
        || has_prefix(path, "/dev")
        || has_prefix(path, "/data")
        || has_prefix(path, "/system")
        || has_prefix(path, "/vendor")
        || has_prefix(path, "/apex")
        || has_prefix(path, "/sdcard")
        || has_prefix(path, "/storage");
}

static const char *vmap_path(const char *path, char *buf, size_t sz) {
    if (!path || path[0] != '/') return path;
    if (!g_inited) init_vroot();
    if (!g_vroot_len) return path;
    if (is_passthrough(path)) return path;
    if (strcmp(path, "/") == 0) {
        if (g_vroot_len + 1 <= sz) {
            memcpy(buf, g_vroot, g_vroot_len + 1);
            return buf;
        }
        return path;
    }
    /* Map /home/defaultuser directly to persistent Android files dir */
    if (g_real_home_len && has_prefix(path, "/home/defaultuser")) {
        const char *rest = path + 17; /* strlen("/home/defaultuser") */
        size_t rlen = strlen(rest);
        if (g_real_home_len + rlen + 1 <= sz) {
            memcpy(buf, g_real_home, g_real_home_len);
            memcpy(buf + g_real_home_len, rest, rlen + 1);
            return buf;
        }
    }
    size_t plen = strlen(path);
    if (g_vroot_len + plen + 1 > sz) return path;
    memcpy(buf, g_vroot, g_vroot_len);
    memcpy(buf + g_vroot_len, path, plen + 1);
    return buf;
}

static void vmap_reverse(char *buf, size_t sz) {
    if (!buf || !g_vroot_len) return;
    if (g_real_home_len) {
        char root_home[PATH_MAX], opt_dir[PATH_MAX];
        snprintf(root_home, sizeof(root_home), "%s/.local/share/sailfish-native/root-home", g_real_home);
        if (has_prefix(buf, root_home)) {
            const char *rest = buf + strlen(root_home);
            char tmp[PATH_MAX];
            snprintf(tmp, sizeof(tmp), "/root%s", rest);
            if (strlen(tmp) + 1 <= sz) strcpy(buf, tmp);
            return;
        }
        snprintf(opt_dir, sizeof(opt_dir), "%s/local-apps", g_real_home);
        if (has_prefix(buf, opt_dir)) {
            const char *rest = buf + strlen(opt_dir);
            char tmp[PATH_MAX];
            snprintf(tmp, sizeof(tmp), "/opt%s", rest);
            if (strlen(tmp) + 1 <= sz) strcpy(buf, tmp);
            return;
        }
        if (has_prefix(buf, g_real_home)) {
            const char *rest = buf + g_real_home_len;
            char tmp[PATH_MAX];
            snprintf(tmp, sizeof(tmp), "/home/defaultuser%s", rest);
            if (strlen(tmp) + 1 <= sz) strcpy(buf, tmp);
            return;
        }
    }
    if (has_prefix(buf, g_vroot)) {
        const char *rest = buf + g_vroot_len;
        if (rest[0] == '\0') {
            if (sz >= 2) strcpy(buf, "/");
        } else {
            memmove(buf, rest, strlen(rest) + 1);
        }
        return;
    }
    if (g_runtime_len && has_prefix(buf, g_runtime)) {
        const char *rest = buf + g_runtime_len;
        if (rest[0] == '\0') {
            if (sz >= 2) strcpy(buf, "/");
        } else {
            memmove(buf, rest, strlen(rest) + 1);
        }
    }
}

static void fix_stat_owner(struct stat *st, const char *orig_path) {
    if (!st || !g_inited) return;
    if (st->st_uid == g_real_uid) {
        if (orig_path && has_prefix(orig_path, "/home/defaultuser")) {
            st->st_uid = 100000;
            st->st_gid = 100000;
        } else {
            st->st_uid = 0;
            st->st_gid = 0;
        }
    }
}

static void fix_stat64_owner(struct stat64 *st, const char *orig_path) {
    if (!st || !g_inited) return;
    if (st->st_uid == g_real_uid) {
        if (orig_path && has_prefix(orig_path, "/home/defaultuser")) {
            st->st_uid = 100000;
            st->st_gid = 100000;
        } else {
            st->st_uid = 0;
            st->st_gid = 0;
        }
    }
}

/* --- Identity (root when SFOS_ROOT_MODE=1, defaultuser 100000 otherwise) --- */
uid_t getuid(void) { return is_root_mode() ? 0 : 100000; }
uid_t geteuid(void) { return is_root_mode() ? 0 : 100000; }
gid_t getgid(void) { return is_root_mode() ? 0 : 100000; }
gid_t getegid(void) { return is_root_mode() ? 0 : 100000; }

int getresuid(uid_t *ruid, uid_t *euid, uid_t *suid) {
    uid_t u = is_root_mode() ? 0 : 100000;
    if (ruid) *ruid = u;
    if (euid) *euid = u;
    if (suid) *suid = u;
    return 0;
}

int getresgid(gid_t *rgid, gid_t *egid, gid_t *sgid) {
    gid_t g = is_root_mode() ? 0 : 100000;
    if (rgid) *rgid = g;
    if (egid) *egid = g;
    if (sgid) *sgid = g;
    return 0;
}

int getgroups(int size, gid_t list[]) {
    gid_t g = is_root_mode() ? 0 : 100000;
    if (size == 0) return 1;
    if (size < 1) { errno = EINVAL; return -1; }
    list[0] = g;
    return 1;
}

static struct passwd pw_root = {
    (char *)"root", (char *)"x", 0, 0, (char *)"root", (char *)"/root", (char *)"/bin/sh"
};
static struct passwd pw_user = {
    (char *)"defaultuser", (char *)"x", 100000, 100000, (char *)"Default User",
    (char *)"/home/defaultuser", (char *)"/bin/sh"
};
static char *gr_root_mem[] = { (char *)"root", NULL };
static char *gr_user_mem[] = { (char *)"defaultuser", NULL };
static struct group gr_root = { (char *)"root", (char *)"x", 0, gr_root_mem };
static struct group gr_user = { (char *)"defaultuser", (char *)"x", 100000, gr_user_mem };

struct passwd *getpwuid(uid_t uid) {
    if (uid == 0) return &pw_root;
    if (uid == 100000) return &pw_user;
    return is_root_mode() ? &pw_root : &pw_user;
}

struct passwd *getpwnam(const char *name) {
    if (strcmp(name, "root") == 0) return &pw_root;
    if (strcmp(name, "defaultuser") == 0 || strcmp(name, "nemo") == 0) return &pw_user;
    return NULL;
}

struct group *getgrgid(gid_t gid) {
    if (gid == 0) return &gr_root;
    if (gid == 100000) return &gr_user;
    return is_root_mode() ? &gr_root : &gr_user;
}

struct group *getgrnam(const char *name) {
    if (strcmp(name, "root") == 0) return &gr_root;
    if (strcmp(name, "defaultuser") == 0 || strcmp(name, "nemo") == 0) return &gr_user;
    return NULL;
}

int setuid(uid_t uid) { (void)uid; return 0; }
int seteuid(uid_t uid) { (void)uid; return 0; }
int setreuid(uid_t r, uid_t e) { (void)r; (void)e; return 0; }
int setresuid(uid_t r, uid_t e, uid_t s) { (void)r; (void)e; (void)s; return 0; }
int setgid(gid_t gid) { (void)gid; return 0; }
int setegid(gid_t gid) { (void)gid; return 0; }
int setregid(gid_t r, gid_t e) { (void)r; (void)e; return 0; }
int setresgid(gid_t r, gid_t e, gid_t s) { (void)r; (void)e; (void)s; return 0; }
int setgroups(size_t size, const gid_t *list) { (void)size; (void)list; return 0; }
int initgroups(const char *user, gid_t group) { (void)user; (void)group; return 0; }
int chown(const char *path, uid_t owner, gid_t group) { (void)path; (void)owner; (void)group; return 0; }
int lchown(const char *path, uid_t owner, gid_t group) { (void)path; (void)owner; (void)group; return 0; }
int fchown(int fd, uid_t owner, gid_t group) { (void)fd; (void)owner; (void)group; return 0; }
int fchownat(int dirfd, const char *path, uid_t owner, gid_t group, int flags) {
    (void)dirfd; (void)path; (void)owner; (void)group; (void)flags; return 0;
}

/* --- Filesystem virtualization --- */
int chdir(const char *path) {
    static int (*real_fn)(const char *) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "chdir");
    char buf[PATH_MAX];
    return real_fn(vmap_path(path, buf, sizeof(buf)));
}

char *getcwd(char *buf, size_t size) {
    static char *(*real_fn)(char *, size_t) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "getcwd");
    if (!buf) {
        char *res = real_fn(NULL, size);
        if (res) {
            char tmp[PATH_MAX];
            if (strlen(res) < sizeof(tmp)) {
                strcpy(tmp, res);
                vmap_reverse(tmp, sizeof(tmp));
                free(res);
                return strdup(tmp);
            }
        }
        return res;
    }
    char tmp[PATH_MAX];
    if (!real_fn(tmp, sizeof(tmp))) return NULL;
    vmap_reverse(tmp, sizeof(tmp));
    if (strlen(tmp) + 1 > size) {
        errno = ERANGE;
        return NULL;
    }
    strcpy(buf, tmp);
    return buf;
}

FILE *fopen(const char *path, const char *mode) {
    static FILE *(*real_fn)(const char *, const char *) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "fopen");
    char buf[PATH_MAX];
    return real_fn(vmap_path(path, buf, sizeof(buf)), mode);
}

FILE *fopen64(const char *path, const char *mode) {
    static FILE *(*real_fn)(const char *, const char *) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "fopen64");
    char buf[PATH_MAX];
    return real_fn(vmap_path(path, buf, sizeof(buf)), mode);
}

int open(const char *path, int flags, ...) {
    static int (*real_fn)(const char *, int, ...) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "open");
    char buf[PATH_MAX];
    const char *p = vmap_path(path, buf, sizeof(buf));
    if (flags & (O_CREAT | O_TMPFILE)) {
        va_list ap; va_start(ap, flags);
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
    const char *p = vmap_path(path, buf, sizeof(buf));
    if (flags & (O_CREAT | O_TMPFILE)) {
        va_list ap; va_start(ap, flags);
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
    const char *p = vmap_path(path, buf, sizeof(buf));
    if (flags & (O_CREAT | O_TMPFILE)) {
        va_list ap; va_start(ap, flags);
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
    const char *p = vmap_path(path, buf, sizeof(buf));
    if (flags & (O_CREAT | O_TMPFILE)) {
        va_list ap; va_start(ap, flags);
        mode_t mode = (mode_t)va_arg(ap, int);
        va_end(ap);
        return real_fn(dirfd, p, flags, mode);
    }
    return real_fn(dirfd, p, flags);
}

DIR *opendir(const char *path) {
    static DIR *(*real_fn)(const char *) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "opendir");
    char buf[PATH_MAX];
    return real_fn(vmap_path(path, buf, sizeof(buf)));
}

int access(const char *path, int mode) {
    static int (*real_fn)(const char *, int) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "access");
    char buf[PATH_MAX];
    return real_fn(vmap_path(path, buf, sizeof(buf)), mode);
}

int faccessat(int dirfd, const char *path, int mode, int flags) {
    static int (*real_fn)(int, const char *, int, int) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "faccessat");
    char buf[PATH_MAX];
    return real_fn(dirfd, vmap_path(path, buf, sizeof(buf)), mode, flags);
}

int stat(const char *path, struct stat *st) {
    static int (*real_fn)(const char *, struct stat *) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "stat");
    char buf[PATH_MAX];
    int r = real_fn(vmap_path(path, buf, sizeof(buf)), st);
    if (r == 0) fix_stat_owner(st, path);
    return r;
}

int stat64(const char *path, struct stat64 *st) {
    static int (*real_fn)(const char *, struct stat64 *) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "stat64");
    char buf[PATH_MAX];
    int r = real_fn(vmap_path(path, buf, sizeof(buf)), st);
    if (r == 0) fix_stat64_owner(st, path);
    return r;
}

int lstat(const char *path, struct stat *st) {
    static int (*real_fn)(const char *, struct stat *) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "lstat");
    char buf[PATH_MAX];
    int r = real_fn(vmap_path(path, buf, sizeof(buf)), st);
    if (r == 0) fix_stat_owner(st, path);
    return r;
}

int lstat64(const char *path, struct stat64 *st) {
    static int (*real_fn)(const char *, struct stat64 *) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "lstat64");
    char buf[PATH_MAX];
    int r = real_fn(vmap_path(path, buf, sizeof(buf)), st);
    if (r == 0) fix_stat64_owner(st, path);
    return r;
}

int fstatat(int dirfd, const char *path, struct stat *st, int flags) {
    static int (*real_fn)(int, const char *, struct stat *, int) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "fstatat");
    char buf[PATH_MAX];
    int r = real_fn(dirfd, vmap_path(path, buf, sizeof(buf)), st, flags);
    if (r == 0) fix_stat_owner(st, path);
    return r;
}

int fstatat64(int dirfd, const char *path, struct stat64 *st, int flags) {
    static int (*real_fn)(int, const char *, struct stat64 *, int) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "fstatat64");
    char buf[PATH_MAX];
    int r = real_fn(dirfd, vmap_path(path, buf, sizeof(buf)), st, flags);
    if (r == 0) fix_stat64_owner(st, path);
    return r;
}

int __xstat(int ver, const char *path, struct stat *st) {
    static int (*real_fn)(int, const char *, struct stat *) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "__xstat");
    char buf[PATH_MAX];
    int r = real_fn(ver, vmap_path(path, buf, sizeof(buf)), st);
    if (r == 0) fix_stat_owner(st, path);
    return r;
}

int __lxstat(int ver, const char *path, struct stat *st) {
    static int (*real_fn)(int, const char *, struct stat *) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "__lxstat");
    char buf[PATH_MAX];
    int r = real_fn(ver, vmap_path(path, buf, sizeof(buf)), st);
    if (r == 0) fix_stat_owner(st, path);
    return r;
}

int __xstat64(int ver, const char *path, struct stat64 *st) {
    static int (*real_fn)(int, const char *, struct stat64 *) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "__xstat64");
    char buf[PATH_MAX];
    int r = real_fn(ver, vmap_path(path, buf, sizeof(buf)), st);
    if (r == 0) fix_stat64_owner(st, path);
    return r;
}

int __lxstat64(int ver, const char *path, struct stat64 *st) {
    static int (*real_fn)(int, const char *, struct stat64 *) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "__lxstat64");
    char buf[PATH_MAX];
    int r = real_fn(ver, vmap_path(path, buf, sizeof(buf)), st);
    if (r == 0) fix_stat64_owner(st, path);
    return r;
}

int mkdir(const char *path, mode_t mode) {
    static int (*real_fn)(const char *, mode_t) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "mkdir");
    char buf[PATH_MAX];
    return real_fn(vmap_path(path, buf, sizeof(buf)), mode);
}

int mkdirat(int dirfd, const char *path, mode_t mode) {
    static int (*real_fn)(int, const char *, mode_t) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "mkdirat");
    char buf[PATH_MAX];
    return real_fn(dirfd, vmap_path(path, buf, sizeof(buf)), mode);
}

int rmdir(const char *path) {
    static int (*real_fn)(const char *) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "rmdir");
    char buf[PATH_MAX];
    return real_fn(vmap_path(path, buf, sizeof(buf)));
}

int unlink(const char *path) {
    static int (*real_fn)(const char *) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "unlink");
    char buf[PATH_MAX];
    return real_fn(vmap_path(path, buf, sizeof(buf)));
}

int unlinkat(int dirfd, const char *path, int flags) {
    static int (*real_fn)(int, const char *, int) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "unlinkat");
    char buf[PATH_MAX];
    return real_fn(dirfd, vmap_path(path, buf, sizeof(buf)), flags);
}

int rename(const char *oldpath, const char *newpath) {
    static int (*real_fn)(const char *, const char *) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "rename");
    char b1[PATH_MAX], b2[PATH_MAX];
    return real_fn(vmap_path(oldpath, b1, sizeof(b1)), vmap_path(newpath, b2, sizeof(b2)));
}

int renameat(int odir, const char *oldpath, int ndir, const char *newpath) {
    static int (*real_fn)(int, const char *, int, const char *) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "renameat");
    char b1[PATH_MAX], b2[PATH_MAX];
    return real_fn(odir, vmap_path(oldpath, b1, sizeof(b1)), ndir, vmap_path(newpath, b2, sizeof(b2)));
}

int chmod(const char *path, mode_t mode) {
    static int (*real_fn)(const char *, mode_t) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "chmod");
    char buf[PATH_MAX];
    return real_fn(vmap_path(path, buf, sizeof(buf)), mode);
}

int symlink(const char *target, const char *linkpath) {
    static int (*real_fn)(const char *, const char *) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "symlink");
    char buf[PATH_MAX];
    return real_fn(target, vmap_path(linkpath, buf, sizeof(buf)));
}

int link(const char *oldpath, const char *newpath) {
    static int (*real_fn)(const char *, const char *) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "link");
    char b1[PATH_MAX], b2[PATH_MAX];
    return real_fn(vmap_path(oldpath, b1, sizeof(b1)), vmap_path(newpath, b2, sizeof(b2)));
}

ssize_t readlink(const char *path, char *out, size_t bufsiz) {
    static ssize_t (*real_fn)(const char *, char *, size_t) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "readlink");
    char buf[PATH_MAX];
    return real_fn(vmap_path(path, buf, sizeof(buf)), out, bufsiz);
}

ssize_t readlinkat(int dirfd, const char *path, char *out, size_t bufsiz) {
    static ssize_t (*real_fn)(int, const char *, char *, size_t) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "readlinkat");
    char buf[PATH_MAX];
    return real_fn(dirfd, vmap_path(path, buf, sizeof(buf)), out, bufsiz);
}

/* Check whether an executable file is a dynamic glibc ELF (needs ld-linux-aarch64.so.1) */
static int is_glibc_dynamic_elf(const char *real_path) {
    int fd = (int)syscall(SYS_openat, AT_FDCWD, real_path, O_RDONLY, 0);
    if (fd < 0) return 0;
    unsigned char hdr[512];
    ssize_t n = read(fd, hdr, sizeof(hdr));
    if (n < (ssize_t)sizeof(Elf64_Ehdr) || memcmp(hdr, ELFMAG, SELFMAG) != 0) {
        close(fd);
        return 0;
    }
    const Elf64_Ehdr *eh = (const Elf64_Ehdr *)hdr;
    if (eh->e_ident[EI_CLASS] != ELFCLASS64 || eh->e_phentsize != sizeof(Elf64_Phdr)) {
        close(fd);
        return 0;
    }
    int is_glibc = 0;
    for (int i = 0; i < eh->e_phnum && i < 16; ++i) {
        off_t off = (off_t)(eh->e_phoff + (size_t)i * sizeof(Elf64_Phdr));
        Elf64_Phdr ph;
        if (pread(fd, &ph, sizeof(ph), off) != (ssize_t)sizeof(ph)) break;
        if (ph.p_type == PT_INTERP && ph.p_filesz > 0 && ph.p_filesz < 256) {
            char interp[256] = {};
            if (pread(fd, interp, ph.p_filesz, (off_t)ph.p_offset) > 0) {
                if (strstr(interp, "ld-linux-aarch64") != NULL) is_glibc = 1;
            }
            break;
        }
    }
    close(fd);
    return is_glibc;
}

static int resolve_in_path(const char *file, char *out, size_t sz) {
    if (strchr(file, '/')) {
        const char *p = vmap_path(file, out, sz);
        if (p != out) snprintf(out, sz, "%s", p);
        return 1;
    }
    const char *path_env = getenv("PATH");
    if (!path_env) path_env = "/bin:/usr/bin:/system/bin";
    char copy[1024];
    snprintf(copy, sizeof(copy), "%s", path_env);
    char *save = NULL;
    for (char *dir = strtok_r(copy, ":", &save); dir; dir = strtok_r(NULL, ":", &save)) {
        char cand[PATH_MAX], mapped[PATH_MAX];
        snprintf(cand, sizeof(cand), "%s/%s", dir, file);
        const char *mp = vmap_path(cand, mapped, sizeof(mapped));
        if (syscall(SYS_faccessat, AT_FDCWD, mp, X_OK, 0) == 0) {
            snprintf(out, sz, "%s", mp);
            return 1;
        }
    }
    return 0;
}

static int run_vexec(const char *path, char *const argv[], char *const envp[], int use_path) {
    static int (*real_execve)(const char *, char *const [], char *const []) = NULL;
    if (!real_execve) real_execve = dlsym(RTLD_NEXT, "execve");
    if (!g_inited) init_vroot();

    char resolved[PATH_MAX];
    if (use_path) {
        if (!resolve_in_path(path, resolved, sizeof(resolved))) {
            errno = ENOENT;
            return -1;
        }
    } else {
        const char *mp = vmap_path(path, resolved, sizeof(resolved));
        if (mp != resolved) snprintf(resolved, sizeof(resolved), "%s", mp);
    }

    char *const *use_env = envp ? envp : environ;

    if (g_runtime_len && is_glibc_dynamic_elf(resolved)) {
        char ld[PATH_MAX], canon[PATH_MAX];
        snprintf(ld, sizeof(ld), "%s/ld-linux-aarch64.so.1", g_runtime);
        const char *check_path = resolved;
        if (realpath(resolved, canon) != NULL) check_path = canon;
        int strip_preload = (strstr(check_path, "/sfos-cli") != NULL
                             || strstr(check_path, "/dconf-cli") != NULL
                             || strstr(check_path, "/dconf") != NULL
                             || strstr(check_path, "libsf_sfos-cli.so") != NULL
                             || strstr(check_path, "libsf_dconf.so") != NULL);
        char **clean_env = NULL;
        char *const *exec_env = use_env;
        if (strip_preload) {
            size_t ne = 0;
            while (use_env && use_env[ne]) ++ne;
            clean_env = calloc(ne + 1, sizeof(char *));
            if (clean_env) {
                size_t j = 0;
                for (size_t i = 0; i < ne; ++i) {
                    if (strncmp(use_env[i], "LD_PRELOAD=", 11) == 0) continue;
                    clean_env[j++] = use_env[i];
                }
                clean_env[j] = NULL;
                exec_env = clean_env;
            }
        }
        size_t argc = 0;
        while (argv && argv[argc]) ++argc;
        char **nargv = calloc(argc + 5, sizeof(char *));
        if (nargv) {
            const char *a0 = (argc > 0 && argv[0]) ? argv[0] : path;
            nargv[0] = ld;
            nargv[1] = (char *)"--inhibit-cache";
            nargv[2] = (char *)"--argv0";
            nargv[3] = (char *)a0;
            nargv[4] = resolved;
            for (size_t i = 1; i < argc; ++i) nargv[i + 4] = argv[i];
            nargv[argc + 4] = NULL;
            int rc = real_execve(ld, nargv, exec_env);
            free(nargv);
            free(clean_env);
            return rc;
        }
        free(clean_env);
    }

    /* Handle #! scripts pointing to /bin/sh or /usr/bin/env */
    int fd = (int)syscall(SYS_openat, AT_FDCWD, resolved, O_RDONLY, 0);
    if (fd >= 0) {
        char shebang[128] = {};
        ssize_t n = read(fd, shebang, sizeof(shebang) - 1);
        close(fd);
        if (n > 2 && shebang[0] == '#' && shebang[1] == '!') {
            char *nl = strchr(shebang, '\n');
            if (nl) *nl = '\0';
            char *interp = shebang + 2;
            while (*interp == ' ' || *interp == '\t') ++interp;
            if (g_runtime_len && (strcmp(interp, "/bin/sh") == 0 || strcmp(interp, "/bin/ash") == 0)) {
                char ld[PATH_MAX], bb[PATH_MAX];
                snprintf(ld, sizeof(ld), "%s/ld-linux-aarch64.so.1", g_runtime);
                snprintf(bb, sizeof(bb), "%s/busybox", g_runtime);
                size_t argc = 0;
                while (argv && argv[argc]) ++argc;
                char **nargv = calloc(argc + 6, sizeof(char *));
                if (nargv) {
                    nargv[0] = ld;
                    nargv[1] = (char *)"--inhibit-cache";
                    nargv[2] = (char *)"--argv0";
                    nargv[3] = (char *)"sh";
                    nargv[4] = bb;
                    nargv[5] = resolved;
                    for (size_t i = 1; i < argc; ++i) nargv[i + 5] = argv[i];
                    nargv[argc + 5] = NULL;
                    int rc = real_execve(ld, nargv, use_env);
                    free(nargv);
                    return rc;
                }
            }
        }
    }

    /* Strip glibc LD_PRELOAD/LD_LIBRARY_PATH when invoking Android Bionic binaries (/system, /vendor) */
    if (has_prefix(resolved, "/system") || has_prefix(resolved, "/vendor") || has_prefix(resolved, "/apex")) {
        size_t n = 0;
        while (use_env && use_env[n]) ++n;
        char **clean = calloc(n + 1, sizeof(char *));
        if (clean) {
            size_t j = 0;
            for (size_t i = 0; i < n; ++i) {
                if (strncmp(use_env[i], "LD_PRELOAD=", 11) == 0) continue;
                if (strncmp(use_env[i], "LD_LIBRARY_PATH=", 16) == 0) continue;
                clean[j++] = use_env[i];
            }
            clean[j] = NULL;
            int rc = real_execve(resolved, argv, clean);
            free(clean);
            return rc;
        }
    }

    return real_execve(resolved, argv, use_env);
}

int execve(const char *path, char *const argv[], char *const envp[]) {
    return run_vexec(path, argv, envp, 0);
}

int execv(const char *path, char *const argv[]) {
    return run_vexec(path, argv, NULL, 0);
}

int execvp(const char *file, char *const argv[]) {
    return run_vexec(file, argv, NULL, 1);
}

int execvpe(const char *file, char *const argv[], char *const envp[]) {
    return run_vexec(file, argv, envp, 1);
}
