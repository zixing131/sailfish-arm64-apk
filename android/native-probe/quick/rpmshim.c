#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static uint32_t read_be32(const unsigned char *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static void print_formatted(const char *fmt, const char *name, const char *epoch,
                            const char *ver, const char *rel, const char *arch, const char *desktop) {
    const char *p = fmt;
    while (*p) {
        if (*p == '\\' && p[1]) {
            if (p[1] == 'n') putchar('\n');
            else if (p[1] == 't') putchar('\t');
            else putchar(p[1]);
            p += 2;
        } else if (*p == '[' && strncmp(p, "[%{FILENAMES}\\n]", 16) == 0) {
            if (desktop && desktop[0]) printf("%s\n", desktop);
            p += 16;
        } else if (strncmp(p, "%{NAME}", 7) == 0) {
            fputs(name ? name : "", stdout);
            p += 7;
        } else if (strncmp(p, "%{EPOCHNUM}", 11) == 0) {
            fputs(epoch && epoch[0] ? epoch : "0", stdout);
            p += 11;
        } else if (strncmp(p, "%{VERSION}", 10) == 0) {
            fputs(ver ? ver : "", stdout);
            p += 10;
        } else if (strncmp(p, "%{RELEASE}", 10) == 0) {
            fputs(rel ? rel : "", stdout);
            p += 10;
        } else if (strncmp(p, "%{ARCH}", 7) == 0) {
            fputs(arch ? arch : "", stdout);
            p += 7;
        } else if (strncmp(p, "%{FILENAMES}", 12) == 0) {
            if (desktop && desktop[0]) fputs(desktop, stdout);
            p += 12;
        } else {
            putchar(*p++);
        }
    }
}

static int parse_rpm_file(const char *path, const char *fmt) {
    FILE *f = fopen(path, "rb");
    if (!f) return 1;
    unsigned char lead[96];
    if (fread(lead, 1, 96, f) != 96 || read_be32(lead) != 0xedabeedbU) {
        fclose(f);
        return 1;
    }
    unsigned char hdr[16];
    if (fread(hdr, 1, 16, f) != 16 || read_be32(hdr) != 0x8eade801U) {
        fclose(f);
        return 1;
    }
    uint32_t sig_cnt = read_be32(hdr + 8), sig_sz = read_be32(hdr + 12);
    long sig_end = 96L + 16L + (long)sig_cnt * 16L + (long)sig_sz;
    long main_start = (sig_end + 7L) & ~7L;
    if (fseek(f, main_start, SEEK_SET) != 0 || fread(hdr, 1, 16, f) != 16 || read_be32(hdr) != 0x8eade801U) {
        fclose(f);
        return 1;
    }
    uint32_t cnt = read_be32(hdr + 8), sz = read_be32(hdr + 12);
    if (cnt > 4096 || sz > 4U * 1024U * 1024U) {
        fclose(f);
        return 1;
    }
    unsigned char *idx = (unsigned char *)malloc((size_t)cnt * 16U);
    unsigned char *store = (unsigned char *)malloc((size_t)sz + 1U);
    if (!idx || !store || fread(idx, 1, (size_t)cnt * 16U, f) != (size_t)cnt * 16U
            || fread(store, 1, sz, f) != sz) {
        free(idx);
        free(store);
        fclose(f);
        return 1;
    }
    store[sz] = '\0';
    fclose(f);

    const char *name = "", *ver = "", *rel = "", *arch = "";
    char epoch_buf[32] = "0";
    for (uint32_t i = 0; i < cnt; ++i) {
        const unsigned char *e = idx + (size_t)i * 16U;
        uint32_t tag = read_be32(e), type = read_be32(e + 4), off = read_be32(e + 8);
        if (type == 6 && off < sz) {
            const char *val = (const char *)(store + off);
            if (tag == 1000) name = val;
            else if (tag == 1001) ver = val;
            else if (tag == 1002) rel = val;
            else if (tag == 1022) arch = val;
        } else if (type == 4 && tag == 1003 && off + 4 <= sz) {
            snprintf(epoch_buf, sizeof(epoch_buf), "%u", read_be32(store + off));
        }
    }
    print_formatted(fmt, name, epoch_buf, ver, rel, arch, "");
    free(idx);
    free(store);
    return 0;
}

static int query_installed(const char *target_pkg, const char *fmt) {
    const char *work = getenv("XDG_RUNTIME_DIR");
    if (!work || !work[0]) work = getenv("SFOS_RUNTIME");
    char path[1024];
    if (work && work[0]) snprintf(path, sizeof(path), "%s/usr/share/sailfish-native/applications.tsv", work);
    else snprintf(path, sizeof(path), "usr/share/sailfish-native/applications.tsv");

    FILE *f = fopen(path, "r");
    if (!f) {
        f = fopen("usr/share/sailfish-native/applications.tsv", "r");
        if (!f) return target_pkg ? 1 : 0;
    }

    struct pkg_rec {
        char app[256];
        char pkg[256];
        char epoch[32];
        char ver[256];
        char rel[256];
        char arch[64];
        char desktop[512];
    };
    struct pkg_rec *recs = NULL;
    size_t count = 0, cap = 0;

    char line[1024];
    while (fgets(line, sizeof(line), f)) {
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = '\0';
        char *t1 = strchr(line, '\t');
        if (!t1) continue;
        *t1++ = '\0';
        char *t2 = strchr(t1, '\t');
        if (!t2) continue;
        *t2++ = '\0';
        char *t3 = strchr(t2, '\t');
        if (!t3) continue;
        *t3++ = '\0';

        const char *app = line, *pkg = t1, *verrel = t2, *arch = t3;
        if (target_pkg && strcmp(pkg, target_pkg) != 0) continue;

        char epoch[32] = "0";
        const char *colon = strchr(verrel, ':');
        if (colon && colon > verrel) {
            size_t el = (size_t)(colon - verrel);
            if (el >= sizeof(epoch)) el = sizeof(epoch) - 1;
            memcpy(epoch, verrel, el);
            epoch[el] = '\0';
            verrel = colon + 1;
        }
        char ver[256] = "", rel[256] = "1";
        const char *dash = strrchr(verrel, '-');
        if (dash && dash > verrel) {
            size_t vl = (size_t)(dash - verrel);
            if (vl >= sizeof(ver)) vl = sizeof(ver) - 1;
            memcpy(ver, verrel, vl);
            ver[vl] = '\0';
            snprintf(rel, sizeof(rel), "%s", dash + 1);
        } else {
            snprintf(ver, sizeof(ver), "%s", verrel);
        }

        char desktop[512] = "";
        char disk_desktop[1024];
        if (work && work[0])
            snprintf(disk_desktop, sizeof(disk_desktop), "%s/usr/share/applications/%s.desktop", work, app);
        else
            snprintf(disk_desktop, sizeof(disk_desktop), "usr/share/applications/%s.desktop", app);
        if (access(disk_desktop, F_OK) == 0) {
            snprintf(desktop, sizeof(desktop), "/usr/share/applications/%s.desktop", app);
        }

        /* Deduplicate by package name, keeping the latest/desktop-bearing entry. */
        size_t slot = count;
        for (size_t i = 0; i < count; ++i) {
            if (strcmp(recs[i].pkg, pkg) == 0) { slot = i; break; }
        }
        if (slot == count) {
            if (count == cap) {
                size_t ncap = cap ? cap * 2 : 64;
                struct pkg_rec *nrecs = (struct pkg_rec *)realloc(recs, ncap * sizeof(*recs));
                if (!nrecs) break;
                recs = nrecs;
                cap = ncap;
            }
            ++count;
        } else if (recs[slot].desktop[0] && !desktop[0]) {
            /* Keep existing desktop path if newer row is a library/metadata duplicate. */
            snprintf(desktop, sizeof(desktop), "%s", recs[slot].desktop);
        }
        snprintf(recs[slot].app, sizeof(recs[slot].app), "%s", app);
        snprintf(recs[slot].pkg, sizeof(recs[slot].pkg), "%s", pkg);
        snprintf(recs[slot].epoch, sizeof(recs[slot].epoch), "%s", epoch);
        snprintf(recs[slot].ver, sizeof(recs[slot].ver), "%s", ver);
        snprintf(recs[slot].rel, sizeof(recs[slot].rel), "%s", rel);
        snprintf(recs[slot].arch, sizeof(recs[slot].arch), "%s", arch);
        snprintf(recs[slot].desktop, sizeof(recs[slot].desktop), "%s", desktop);
    }
    fclose(f);

    for (size_t i = 0; i < count; ++i) {
        print_formatted(fmt, recs[i].pkg, recs[i].epoch, recs[i].ver, recs[i].rel, recs[i].arch, recs[i].desktop);
    }
    free(recs);
    return (target_pkg && count == 0) ? 1 : 0;
}

static int delegate_pkcon(const char *subcmd, const char **targets, int ntargets) {
    const char *rt = getenv("SFOS_RUNTIME");
    if (!rt || !rt[0]) rt = getenv("XDG_RUNTIME_DIR");
    if (!rt || !rt[0] || ntargets <= 0) return 1;
    char ld[PATH_MAX], cli[PATH_MAX];
    snprintf(ld, sizeof(ld), "%s/ld-linux-aarch64.so.1", rt);
    snprintf(cli, sizeof(cli), "%s/sfos-cli", rt);
    char **nargv = (char **)calloc((size_t)ntargets + 7, sizeof(char *));
    if (!nargv) return 1;
    nargv[0] = ld;
    nargv[1] = (char *)"--inhibit-cache";
    nargv[2] = (char *)"--argv0";
    nargv[3] = (char *)"pkcon";
    nargv[4] = cli;
    nargv[5] = (char *)subcmd;
    for (int i = 0; i < ntargets; ++i) nargv[6 + i] = (char *)targets[i];
    nargv[6 + ntargets] = NULL;
    execv(ld, nargv);
    free(nargv);
    return 127;
}

int main(int argc, char **argv) {
    int mode_all = 0, mode_pkg_file = 0, mode_query = 0, mode_install = 0, mode_erase = 0, mode_list = 0;
    const char *fmt = "%{NAME}-%{VERSION}-%{RELEASE}.%{ARCH}\\n";
    const char *targets[64];
    int ntargets = 0;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "-qa") == 0) { mode_all = 1; mode_query = 1; }
        else if (strcmp(argv[i], "-qp") == 0) { mode_pkg_file = 1; mode_query = 1; }
        else if (strcmp(argv[i], "-q") == 0) { mode_query = 1; }
        else if ((strcmp(argv[i], "--queryformat") == 0 || strcmp(argv[i], "--qf") == 0) && i + 1 < argc) {
            fmt = argv[++i];
        } else if (argv[i][0] == '-' && argv[i][1] != '-') {
            if (strchr(argv[i], 'q')) mode_query = 1;
            if (strchr(argv[i], 'a')) mode_all = 1;
            if (strchr(argv[i], 'p')) mode_pkg_file = 1;
            if (strchr(argv[i], 'l')) mode_list = 1;
            if (!mode_query && (strchr(argv[i], 'i') || strchr(argv[i], 'U'))) mode_install = 1;
            if (!mode_query && strchr(argv[i], 'e')) mode_erase = 1;
        } else if (argv[i][0] == '-') {
            continue;
        } else if (ntargets < 64) {
            targets[ntargets++] = argv[i];
        }
    }
    if (mode_install) return delegate_pkcon("install-local", targets, ntargets);
    if (mode_erase) return delegate_pkcon("remove", targets, ntargets);
    if (!mode_query) return 0;
    if (mode_list && !mode_pkg_file && ntargets > 0) return delegate_pkcon("get-files", targets, ntargets);
    if (mode_pkg_file) {
        if (ntargets == 0) return 1;
        int rc = 0;
        for (int i = 0; i < ntargets; ++i) rc |= parse_rpm_file(targets[i], fmt);
        return rc;
    }
    if (mode_all) return query_installed(NULL, fmt);
    if (ntargets == 0) return 1;
    int rc = 0;
    for (int i = 0; i < ntargets; ++i) rc |= query_installed(targets[i], fmt);
    return rc;
}
