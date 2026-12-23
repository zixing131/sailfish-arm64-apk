#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

static int const_time_eq(const char *a, size_t alen, const char *b, size_t blen) {
    unsigned char diff = (alen != blen) ? 1 : 0;
    size_t n = alen < blen ? alen : blen;
    for (size_t i = 0; i < n; ++i) diff |= (unsigned char)(a[i] ^ b[i]);
    return diff == 0;
}

static size_t trim_eol(char *s) {
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == '\n' || s[len - 1] == '\r')) s[--len] = '\0';
    return len;
}

static int read_expected_password(char *buf, size_t cap) {
    const char *home = getenv("HOME");
    if (!home || !home[0]) return 0;
    char path[512];
    snprintf(path, sizeof(path), "%s/.local/share/sailfish-native/ssh-password", home);
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    if (!fgets(buf, (int)cap, f)) {
        fclose(f);
        return 0;
    }
    fclose(f);
    return trim_eol(buf) > 0;
}

static int prompt_and_verify(void) {
    char expected[256] = {};
    if (!read_expected_password(expected, sizeof(expected))) {
        fprintf(stderr, "devel-su: SSH/root password is not set in Developer tools\n");
        return 0;
    }
    int fd = open("/dev/tty", O_RDWR);
    int close_fd = 1;
    if (fd < 0) {
        fd = STDIN_FILENO;
        close_fd = 0;
    }
    struct termios oldt, newt;
    int have_tty = isatty(fd) && tcgetattr(fd, &oldt) == 0;
    if (have_tty) {
        newt = oldt;
        newt.c_lflag &= ~(tcflag_t)ECHO;
        tcsetattr(fd, TCSANOW, &newt);
        const char *prompt = "Password: ";
        (void)write(fd, prompt, strlen(prompt));
    }
    char entered[256] = {};
    size_t pos = 0;
    while (pos + 1 < sizeof(entered)) {
        char c = 0;
        ssize_t r = read(fd, &c, 1);
        if (r <= 0 || c == '\n') break;
        if (c != '\r') entered[pos++] = c;
    }
    entered[pos] = '\0';
    if (have_tty) {
        tcsetattr(fd, TCSANOW, &oldt);
        (void)write(fd, "\n", 1);
    }
    if (close_fd) close(fd);
    int ok = const_time_eq(entered, pos, expected, strlen(expected));
    memset(entered, 0, sizeof(entered));
    memset(expected, 0, sizeof(expected));
    if (!ok) fprintf(stderr, "Auth failed\n");
    return ok;
}

int main(int argc, char **argv) {
    int already_root = getenv("SFOS_ROOT_MODE") && strcmp(getenv("SFOS_ROOT_MODE"), "1") == 0;
    int idx = 1;
    const char *cmd = NULL;

    while (idx < argc) {
        if (strcmp(argv[idx], "-p") == 0 || strcmp(argv[idx], "-") == 0 || strcmp(argv[idx], "-l") == 0) {
            idx++;
        } else if (strcmp(argv[idx], "-c") == 0 && idx + 1 < argc) {
            cmd = argv[idx + 1];
            idx += 2;
            break;
        } else if (strcmp(argv[idx], "root") == 0 && idx == 1) {
            idx++;
        } else if (strcmp(argv[idx], "--") == 0) {
            idx++;
            break;
        } else {
            break;
        }
    }

    if (!already_root && !prompt_and_verify()) return 1;

    setenv("USER", "root", 1);
    setenv("LOGNAME", "root", 1);
    setenv("SFOS_ROOT_MODE", "1", 1);
    setenv("PS1", "[root@SailfishNative \\W]# ", 1);
    const char *rt = getenv("SFOS_RUNTIME");
    if (rt && rt[0]) {
        const char *oldpath = getenv("PATH");
        char rootbin[512];
        snprintf(rootbin, sizeof(rootbin), "%s/root-bin", rt);
        if (!oldpath || strstr(oldpath, rootbin) == NULL) {
            char newpath[1024];
            snprintf(newpath, sizeof(newpath), "%s:%s", rootbin, oldpath ? oldpath : "/system/bin:/vendor/bin");
            setenv("PATH", newpath, 1);
        }
        setenv("SFOS_ROOT", rt, 1);
    }

    const char *shell = "/system/bin/sh";
    if (cmd) {
        char *args[] = { (char *)"sh", (char *)"-c", (char *)cmd, NULL };
        execv(shell, args);
    } else if (idx < argc) {
        char **args = calloc((size_t)(argc - idx + 1), sizeof(char *));
        if (!args) return 1;
        for (int i = idx; i < argc; ++i) args[i - idx] = argv[i];
        execvp(args[0], args);
        /* Fallback via shell if not directly executable */
        size_t total = 1;
        for (int i = idx; i < argc; ++i) total += strlen(argv[i]) + 1;
        char *joined = calloc(total, 1);
        if (joined) {
            for (int i = idx; i < argc; ++i) {
                if (i > idx) strcat(joined, " ");
                strcat(joined, argv[i]);
            }
            char *shargs[] = { (char *)"sh", (char *)"-c", joined, NULL };
            execv(shell, shargs);
        }
        return 127;
    } else {
        char *args[] = { (char *)"-sh", NULL };
        execv(shell, args);
    }
    fprintf(stderr, "devel-su: exec failed: %s\n", strerror(errno));
    return 126;
}
