#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dirent.h>
#include <dlfcn.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <ifaddrs.h>
#include <limits.h>
#include <net/if.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <ucontext.h>
#include <unistd.h>

static char g_root[PATH_MAX];
static size_t g_root_len = 0;
static char g_home[PATH_MAX];
static size_t g_home_len = 0;
static char g_parent_share[PATH_MAX];
static size_t g_parent_share_len = 0;
static int g_root_inited = 0;

static void init_root(void) {
    if (g_root_inited) return;
    g_root_inited = 1;
    const char *home = getenv("HOME");
    if (home && home[0] == '/') {
        size_t hlen = strlen(home);
        if (hlen < sizeof(g_home)) {
            memcpy(g_home, home, hlen + 1);
            g_home_len = hlen;
        }
    }
    const char *env = getenv("XDG_RUNTIME_DIR");
    if (env && env[0]) {
        size_t len = strlen(env);
        if (len < sizeof(g_root)) {
            memcpy(g_root, env, len + 1);
            g_root_len = len;
            /* libsailfishapp resolves SailfishApp::pathTo(...) as <dirname(argv[0])>/../share/<app>/...
             * Since argv[0] is <g_root>/<app>, POSIX callers see <dirname(g_root)>/share/... */
            const char *slash = strrchr(g_root, '/');
            if (slash && slash > g_root) {
                size_t parent_len = (size_t)(slash - g_root);
                if (parent_len + 6 < sizeof(g_parent_share)) {
                    memcpy(g_parent_share, g_root, parent_len);
                    memcpy(g_parent_share + parent_len, "/share", 7);
                    g_parent_share_len = parent_len + 6;
                }
            }
        }
    }
}

static void sfos_crash_handler(int sig, siginfo_t *si, void *uctx) {
    ucontext_t *uc = (ucontext_t *)uctx;
    unsigned long pc = uc ? (unsigned long)uc->uc_mcontext.pc : 0;
    unsigned long lr = uc ? (unsigned long)uc->uc_mcontext.regs[30] : 0;
    unsigned long fp = uc ? (unsigned long)uc->uc_mcontext.regs[29] : 0;
    unsigned long addr = si ? (unsigned long)si->si_addr : 0;
    Dl_info ip = {0}, il = {0};
    dladdr((void *)pc, &ip);
    dladdr((void *)lr, &il);
    fprintf(stderr, "SFOS_APP_CRASH sig=%d addr=0x%lx pc=0x%lx(%s+0x%lx %s) lr=0x%lx(%s+0x%lx %s)\n",
            sig, addr,
            pc, ip.dli_fname ? ip.dli_fname : "?", ip.dli_fbase ? (pc - (unsigned long)ip.dli_fbase) : 0UL, ip.dli_sname ? ip.dli_sname : "",
            lr, il.dli_fname ? il.dli_fname : "?", il.dli_fbase ? (lr - (unsigned long)il.dli_fbase) : 0UL, il.dli_sname ? il.dli_sname : "");
    for (int depth = 0; depth < 8 && fp && (fp & 7UL) == 0; ++depth) {
        unsigned long *frame = (unsigned long *)fp;
        unsigned long next_fp = frame[0];
        unsigned long ret_pc = frame[1];
        if (!ret_pc) break;
        Dl_info di = {0};
        dladdr((void *)ret_pc, &di);
        fprintf(stderr, "SFOS_APP_BT#%d pc=0x%lx(%s+0x%lx %s)\n", depth, ret_pc,
                di.dli_fname ? di.dli_fname : "?", di.dli_fbase ? (ret_pc - (unsigned long)di.dli_fbase) : 0UL,
                di.dli_sname ? di.dli_sname : "");
        if (next_fp <= fp || next_fp - fp > (1UL << 20)) break;
        fp = next_fp;
    }
    fflush(stderr);
    signal(sig, SIG_DFL);
    raise(sig);
}

__attribute__((constructor))
static void sfosfs_ctor(void) {
    init_root();
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = sfos_crash_handler;
    sa.sa_flags = SA_SIGINFO | SA_RESETHAND;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGABRT, &sa, NULL);
}

static int raw_access(const char *path, int mode) {
    static int (*real_fn)(const char *, int) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "access");
    return real_fn ? real_fn(path, mode) : -1;
}

static int raw_open_ro(const char *path) {
    static int (*real_fn)(const char *, int, ...) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "open");
    return real_fn ? real_fn(path, O_RDONLY | O_CLOEXEC) : -1;
}

static const char *map_path(const char *path, char *buf, size_t sz) {
    if (!path || path[0] != '/') return path;
    if (!g_root_inited) init_root();
    if (!g_root_len) return path;
    if (g_parent_share_len > 0 && strncmp(path, g_parent_share, g_parent_share_len) == 0
            && (path[g_parent_share_len] == '/' || path[g_parent_share_len] == '\0')) {
        int n = snprintf(buf, sz, "%s/usr/share%s", g_root, path + g_parent_share_len);
        return (n > 0 && (size_t)n < sz) ? buf : path;
    }
    if (g_home_len > 0 && path[1] == 'h') {
        if (strncmp(path, "/home/defaultuser", 17) == 0 && (path[17] == '/' || path[17] == '\0')) {
            int n = snprintf(buf, sz, "%s%s", g_home, path + 17);
            return (n > 0 && (size_t)n < sz) ? buf : path;
        }
        if (strncmp(path, "/home/nemo", 10) == 0 && (path[10] == '/' || path[10] == '\0')) {
            int n = snprintf(buf, sz, "%s%s", g_home, path + 10);
            return (n > 0 && (size_t)n < sz) ? buf : path;
        }
    }
    if (path[1] != 'u' && path[1] != 'e' && path[1] != 'd' && path[1] != 'v' && path[1] != 'o' && path[1] != 't') return path;
    if (path[1] == 't') {
        if (strcmp(path, "/tmp") != 0 && strncmp(path, "/tmp/", 5) != 0) return path;
    } else if (path[1] == 'o') {
        if (strcmp(path, "/opt") != 0 && strncmp(path, "/opt/", 5) != 0) return path;
    } else if (path[1] == 'v') {
        if (strncmp(path, "/var/cache/ssu/", 15) != 0
                && strcmp(path, "/var/cache/ssu") != 0
                && strcmp(path, "/var/lib/dbus/machine-id") != 0) {
            return path;
        }
    } else if (path[1] == 'd') {
        if (strcmp(path, "/dev/shm") == 0) {
            int n = snprintf(buf, sz, "%s/tmp", g_root);
            return (n > 0 && (size_t)n < sz) ? buf : path;
        }
        if (strncmp(path, "/dev/shm/", 9) == 0) {
            int n = snprintf(buf, sz, "%s/tmp/%s", g_root, path + 9);
            return (n > 0 && (size_t)n < sz) ? buf : path;
        }
        return path;
    } else if (path[1] == 'u') {
        if (strncmp(path, "/usr/bin/", 9) == 0) {
            const char *name = path + 9;
            if (name[0] && !strchr(name, '/')) {
                int n = snprintf(buf, sz, "%s/bin/%s", g_root, name);
                if (n > 0 && (size_t)n < sz && raw_access(buf, F_OK) == 0) return buf;
            }
            return path;
        } else if (strncmp(path, "/usr/libexec/", 13) == 0) {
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
        if (strcmp(path, "/etc/sailfish-release") == 0) {
            int n = snprintf(buf, sz, "%s/etc/os-release", g_root);
            return (n > 0 && (size_t)n < sz) ? buf : path;
        }
        if (strncmp(path, "/etc/ssu/", 9) != 0
                && strncmp(path, "/etc/zypp/", 10) != 0
                && strncmp(path, "/etc/dbus-1/", 12) != 0
                && strncmp(path, "/etc/location/", 14) != 0
                && strncmp(path, "/etc/pki/", 9) != 0
                && strncmp(path, "/etc/ssl/", 9) != 0
                && strcmp(path, "/etc/locale.conf") != 0
                && strcmp(path, "/etc/hw-release") != 0
                && strcmp(path, "/etc/os-release") != 0
                && strcmp(path, "/etc/unique-id") != 0
                && strcmp(path, "/etc/machine-id") != 0
                && strcmp(path, "/etc/signond.conf") != 0) {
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

int glob(const char *pattern, int flags, int (*errfunc)(const char *, int), glob_t *pglob) {
    static int (*real_fn)(const char *, int, int (*)(const char *, int), glob_t *) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "glob");
    char buf[PATH_MAX];
    return real_fn(map_path(pattern, buf, sizeof(buf)), flags, errfunc, pglob);
}

int glob64(const char *pattern, int flags, int (*errfunc)(const char *, int), glob64_t *pglob) {
    static int (*real_fn)(const char *, int, int (*)(const char *, int), glob64_t *) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "glob64");
    char buf[PATH_MAX];
    return real_fn(map_path(pattern, buf, sizeof(buf)), flags, errfunc, pglob);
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

int statx(int dirfd, const char *path, int flags, unsigned int mask, struct statx *stxbuf) {
    static int (*real_fn)(int, const char *, int, unsigned int, struct statx *) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "statx");
    if (!real_fn) { errno = ENOSYS; return -1; }
    char buf[PATH_MAX];
    return real_fn(dirfd, map_path(path, buf, sizeof(buf)), flags, mask, stxbuf);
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

int unlink(const char *path) {
    static int (*real_fn)(const char *) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "unlink");
    char buf[PATH_MAX];
    return real_fn(map_path(path, buf, sizeof(buf)));
}

int unlinkat(int dirfd, const char *path, int flags) {
    static int (*real_fn)(int, const char *, int) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "unlinkat");
    char buf[PATH_MAX];
    return real_fn(dirfd, map_path(path, buf, sizeof(buf)), flags);
}

int mkdir(const char *path, mode_t mode) {
    static int (*real_fn)(const char *, mode_t) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "mkdir");
    char buf[PATH_MAX];
    return real_fn(map_path(path, buf, sizeof(buf)), mode);
}

int rename(const char *oldpath, const char *newpath) {
    static int (*real_fn)(const char *, const char *) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "rename");
    char buf1[PATH_MAX], buf2[PATH_MAX];
    return real_fn(map_path(oldpath, buf1, sizeof(buf1)), map_path(newpath, buf2, sizeof(buf2)));
}

int link(const char *oldpath, const char *newpath) {
    static int (*real_fn)(const char *, const char *) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "link");
    char buf1[PATH_MAX], buf2[PATH_MAX];
    return real_fn(map_path(oldpath, buf1, sizeof(buf1)), map_path(newpath, buf2, sizeof(buf2)));
}

int chmod(const char *path, mode_t mode) {
    static int (*real_fn)(const char *, mode_t) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "chmod");
    char buf[PATH_MAX];
    return real_fn(map_path(path, buf, sizeof(buf)), mode);
}

static int format_shm_path(const char *name, char *buf, size_t sz) {
    if (!name) { errno = EINVAL; return -1; }
    while (*name == '/') ++name;
    if (!*name || strcmp(name, ".") == 0 || strcmp(name, "..") == 0 || strchr(name, '/') != NULL) {
        errno = EINVAL;
        return -1;
    }
    if (!g_root_inited) init_root();
    const char *base = g_root_len ? g_root : getenv("TMPDIR");
    if (!base || !base[0]) { errno = ENOENT; return -1; }
    int n = g_root_len
            ? snprintf(buf, sz, "%s/tmp/sfos-shm-%s", g_root, name)
            : snprintf(buf, sz, "%s/sfos-shm-%s", base, name);
    if (n <= 0 || (size_t)n >= sz) { errno = ENAMETOOLONG; return -1; }
    return 0;
}

int shm_open(const char *name, int oflag, mode_t mode) {
    static int (*real_open)(const char *, int, ...) = NULL;
    if (!real_open) real_open = dlsym(RTLD_NEXT, "open");
    char buf[PATH_MAX];
    if (format_shm_path(name, buf, sizeof(buf)) != 0) return -1;
    int flags = oflag | O_NOFOLLOW | O_CLOEXEC;
    return real_open(buf, flags, mode);
}

int shm_unlink(const char *name) {
    static int (*real_unlink)(const char *) = NULL;
    if (!real_unlink) real_unlink = dlsym(RTLD_NEXT, "unlink");
    char buf[PATH_MAX];
    if (format_shm_path(name, buf, sizeof(buf)) != 0) return -1;
    return real_unlink(buf);
}

char *realpath(const char *path, char *resolved_path) {
    static char *(*real_fn)(const char *, char *) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "realpath");
    char buf[PATH_MAX];
    return real_fn(map_path(path, buf, sizeof(buf)), resolved_path);
}

char *canonicalize_file_name(const char *path) {
    return realpath(path, NULL);
}

ssize_t readlink(const char *path, char *out, size_t bufsiz) {
    static ssize_t (*real_fn)(const char *, char *, size_t) = NULL;
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "readlink");
    char buf[PATH_MAX];
    return real_fn(map_path(path, buf, sizeof(buf)), out, bufsiz);
}

static int is_glibc_dynamic_elf(const char *path) {
    if (!path || strstr(path, "ld-linux-aarch64.so.1")) return 0;
    int fd = raw_open_ro(path);
    if (fd < 0) return 0;
    Elf64_Ehdr eh;
    int is_dyn = 0;
    if (read(fd, &eh, sizeof(eh)) == (ssize_t)sizeof(eh)
            && memcmp(eh.e_ident, ELFMAG, SELFMAG) == 0
            && eh.e_ident[EI_CLASS] == ELFCLASS64
            && eh.e_machine == EM_AARCH64
            && eh.e_phnum > 0 && eh.e_phnum <= 64
            && eh.e_phentsize >= sizeof(Elf64_Phdr)) {
        for (uint16_t i = 0; i < eh.e_phnum; ++i) {
            Elf64_Phdr ph;
            if (pread(fd, &ph, sizeof(ph), (off_t)(eh.e_phoff + (uint64_t)i * eh.e_phentsize)) != (ssize_t)sizeof(ph))
                break;
            if (ph.p_type == PT_INTERP && ph.p_filesz > 0 && ph.p_filesz < 256) {
                char interp[256] = {};
                if (pread(fd, interp, ph.p_filesz, (off_t)ph.p_offset) == (ssize_t)ph.p_filesz) {
                    interp[sizeof(interp) - 1] = '\0';
                    if (strstr(interp, "ld-linux-aarch64") != NULL) is_dyn = 1;
                }
                break;
            }
        }
    }
    close(fd);
    return is_dyn;
}

static int detect_shebang_interp(const char *path, const char *root, char *out, size_t outsz) {
    int fd = raw_open_ro(path);
    if (fd < 0) return 0;
    char hdr[160] = {};
    ssize_t n = read(fd, hdr, sizeof(hdr) - 1);
    close(fd);
    if (n < 3 || hdr[0] != '#' || hdr[1] != '!') return 0;
    char *nl = strpbrk(hdr, "\r\n");
    if (nl) *nl = '\0';
    if (strstr(hdr, "python") != NULL) {
        int m = snprintf(out, outsz, "%s/bin/python3", root);
        return (m > 0 && (size_t)m < outsz && raw_access(out, F_OK) == 0);
    }
    if (strstr(hdr, "/sh") != NULL || strstr(hdr, "bash") != NULL) {
        int m = snprintf(out, outsz, "%s/bin/sh", root);
        if (m > 0 && (size_t)m < outsz && raw_access(out, F_OK) == 0) return 1;
        snprintf(out, outsz, "/system/bin/sh");
        return 1;
    }
    return 0;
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
    if (!g_root_inited) init_root();
    const char *root = g_root_len ? g_root : getenv("XDG_RUNTIME_DIR");
    char buf[PATH_MAX];
    const char *p = map_path(path, buf, sizeof(buf));
    if (use_path && root && root[0] && p && !strchr(p, '/')) {
        int n = snprintf(buf, sizeof(buf), "%s/bin/%s", root, p);
        if (n > 0 && (size_t)n < sizeof(buf) && raw_access(buf, F_OK) == 0) {
            p = buf;
            use_path = 0;
        }
    }
    if (root && root[0] && p && strncmp(p, root, strlen(root)) == 0) {
        char interp[PATH_MAX];
        if (detect_shebang_interp(p, root, interp, sizeof(interp))) {
            size_t argc = 0;
            while (argv[argc]) ++argc;
            char **nargv = calloc(argc + 2, sizeof(char *));
            if (nargv) {
                nargv[0] = interp;
                nargv[1] = (char *)p;
                for (size_t i = 1; i < argc; ++i) nargv[i + 1] = argv[i];
                nargv[argc + 1] = NULL;
                int rc = envp ? real_execve(interp, nargv, envp) : real_execv(interp, nargv);
                free(nargv);
                return rc;
            }
        }
        if (is_glibc_dynamic_elf(p)) {
            char ld[PATH_MAX];
            char preload_so[PATH_MAX];
            int n = snprintf(ld, sizeof(ld), "%s/ld-linux-aarch64.so.1", root);
            int m = snprintf(preload_so, sizeof(preload_so), "%s/libsfosfs.so", root);
            if (n > 0 && (size_t)n < sizeof(ld)) {
                size_t argc = 0;
                while (argv[argc]) ++argc;
                int has_ld_path = 0;
                int has_preload = 0;
                if (envp) {
                    for (size_t i = 0; envp[i]; ++i) {
                        if (strncmp(envp[i], "LD_LIBRARY_PATH=", 16) == 0) has_ld_path = 1;
                        if (strncmp(envp[i], "LD_PRELOAD=", 11) == 0 && strstr(envp[i], "libsfosfs.so")) has_preload = 1;
                    }
                } else {
                    const char *lp = getenv("LD_LIBRARY_PATH");
                    const char *pr = getenv("LD_PRELOAD");
                    has_ld_path = (lp && lp[0]);
                    has_preload = (pr && strstr(pr, "libsfosfs.so"));
                }
                int add_preload = !has_preload && m > 0 && (size_t)m < sizeof(preload_so) && raw_access(preload_so, R_OK) == 0;
                char **nargv = calloc(argc + 7, sizeof(char *));
                if (nargv) {
                    size_t k = 0;
                    nargv[k++] = ld;
                    nargv[k++] = "--inhibit-cache";
                    if (!has_ld_path) {
                        nargv[k++] = "--library-path";
                        nargv[k++] = (char *)root;
                    }
                    if (add_preload) {
                        nargv[k++] = "--preload";
                        nargv[k++] = preload_so;
                    }
                    nargv[k++] = (char *)p;
                    for (size_t i = 1; i < argc; ++i) nargv[k++] = argv[i];
                    nargv[k] = NULL;
                    int rc = envp ? real_execve(ld, nargv, envp) : real_execv(ld, nargv);
                    free(nargv);
                    return rc;
                }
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

/* Android 11+ SELinux blocks AF_NETLINK getifaddrs() for untrusted apps; fall back to
 * QuickActivity's connectivity/wlan-ip bridge so Zeroconf / ifaddr / Python LAN discovery work. */
typedef struct sfos_ifnode {
    struct ifaddrs ifa;
    char name[16];
    struct sockaddr_in addr;
    struct sockaddr_in mask;
} sfos_ifnode_t;

static pthread_mutex_t g_if_mu = PTHREAD_MUTEX_INITIALIZER;
static struct ifaddrs *g_synth_heads[64];

static void track_synth_if(struct ifaddrs *head) {
    pthread_mutex_lock(&g_if_mu);
    for (size_t i = 0; i < sizeof(g_synth_heads) / sizeof(g_synth_heads[0]); ++i) {
        if (!g_synth_heads[i]) { g_synth_heads[i] = head; break; }
    }
    pthread_mutex_unlock(&g_if_mu);
}

static int untrack_synth_if(struct ifaddrs *head) {
    int found = 0;
    pthread_mutex_lock(&g_if_mu);
    for (size_t i = 0; i < sizeof(g_synth_heads) / sizeof(g_synth_heads[0]); ++i) {
        if (g_synth_heads[i] == head) { g_synth_heads[i] = NULL; found = 1; break; }
    }
    pthread_mutex_unlock(&g_if_mu);
    return found;
}

static int read_host_wlan_ipv4(struct in_addr *out) {
    if (!g_root_inited) init_root();
    if (!g_root_len) return 0;
    char p[PATH_MAX];
    int n = snprintf(p, sizeof(p), "%s/connectivity/wlan-ip", g_root);
    if (n <= 0 || (size_t)n >= sizeof(p)) return 0;
    int fd = raw_open_ro(p);
    if (fd < 0) return 0;
    char buf[64] = {};
    ssize_t r = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (r <= 0) return 0;
    while (r > 0 && (buf[r - 1] == '\n' || buf[r - 1] == '\r' || buf[r - 1] == ' ' || buf[r - 1] == '\t'))
        buf[--r] = '\0';
    return inet_pton(AF_INET, buf, out) == 1;
}

static sfos_ifnode_t *make_ifnode(const char *name, unsigned flags, struct in_addr ip, struct in_addr mask) {
    sfos_ifnode_t *node = calloc(1, sizeof(sfos_ifnode_t));
    if (!node) return NULL;
    snprintf(node->name, sizeof(node->name), "%s", name);
    node->addr.sin_family = AF_INET;
    node->addr.sin_addr = ip;
    node->mask.sin_family = AF_INET;
    node->mask.sin_addr = mask;
    node->ifa.ifa_name = node->name;
    node->ifa.ifa_flags = flags;
    node->ifa.ifa_addr = (struct sockaddr *)&node->addr;
    node->ifa.ifa_netmask = (struct sockaddr *)&node->mask;
    return node;
}

int getifaddrs(struct ifaddrs **ifap) {
    static int (*real_get)(struct ifaddrs **) = NULL;
    static void (*real_free)(struct ifaddrs *) = NULL;
    if (!real_get) real_get = dlsym(RTLD_NEXT, "getifaddrs");
    if (!real_free) real_free = dlsym(RTLD_NEXT, "freeifaddrs");
    if (!ifap) { errno = EINVAL; return -1; }

    int rc = real_get ? real_get(ifap) : -1;
    if (rc == 0 && *ifap) {
        int has_lan_v4 = 0;
        for (struct ifaddrs *c = *ifap; c; c = c->ifa_next) {
            if (c->ifa_addr && c->ifa_addr->sa_family == AF_INET
                    && (c->ifa_flags & IFF_UP) && !(c->ifa_flags & IFF_LOOPBACK)) {
                has_lan_v4 = 1;
                break;
            }
        }
        if (has_lan_v4) return 0;
    }

    struct in_addr wlan_ip = {};
    int has_wlan = read_host_wlan_ipv4(&wlan_ip);
    if (rc == 0 && !has_wlan) return 0;
    if (rc == 0 && *ifap && real_free) { real_free(*ifap); *ifap = NULL; }

    struct in_addr lo_ip = {}, lo_mask = {}, wlan_mask = {};
    inet_pton(AF_INET, "127.0.0.1", &lo_ip);
    inet_pton(AF_INET, "255.0.0.0", &lo_mask);
    inet_pton(AF_INET, "255.255.255.0", &wlan_mask);

    sfos_ifnode_t *lo = make_ifnode("lo", IFF_UP | IFF_LOOPBACK | IFF_RUNNING, lo_ip, lo_mask);
    if (!lo) { errno = ENOMEM; return -1; }
    if (has_wlan) {
        sfos_ifnode_t *wl = make_ifnode("wlan0", IFF_UP | IFF_BROADCAST | IFF_MULTICAST | IFF_RUNNING, wlan_ip, wlan_mask);
        if (wl) lo->ifa.ifa_next = &wl->ifa;
    }
    track_synth_if(&lo->ifa);
    *ifap = &lo->ifa;
    return 0;
}

void freeifaddrs(struct ifaddrs *ifa) {
    static void (*real_free)(struct ifaddrs *) = NULL;
    if (!real_free) real_free = dlsym(RTLD_NEXT, "freeifaddrs");
    if (!ifa) return;
    if (untrack_synth_if(ifa)) {
        while (ifa) {
            struct ifaddrs *next = ifa->ifa_next;
            free(ifa);
            ifa = next;
        }
        return;
    }
    if (real_free) real_free(ifa);
}
