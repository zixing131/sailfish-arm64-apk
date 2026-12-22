/* Static ARM64 trampoline invoked by signond via PATH to launch glibc signonpluginprocess. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(int argc, char **argv) {
    const char *work = getenv("XDG_RUNTIME_DIR");
    if (!work || !work[0] || strlen(work) > 1024) return 120;
    char loader[1280], target[1280], preload[2560], cafile[1280], resolver[1280];
    if (snprintf(loader, sizeof(loader), "%s/ld-linux-aarch64.so.1", work) >= (int)sizeof(loader)
            || snprintf(target, sizeof(target), "%s/signonpluginprocess", work) >= (int)sizeof(target)
            || snprintf(preload, sizeof(preload), "%s/libnss_sfos.so.2:%s/libsfosnet.so", work, work) >= (int)sizeof(preload)
            || snprintf(cafile, sizeof(cafile), "%s/ca.pem", work) >= (int)sizeof(cafile)
            || snprintf(resolver, sizeof(resolver), "%s/resolver", work) >= (int)sizeof(resolver))
        return 121;
    setenv("LD_PRELOAD", preload, 1);
    setenv("SSL_CERT_FILE", cafile, 0);
    setenv("SFOS_RESOLVER", resolver, 0);
    setenv("SSL_CERT_DIR", "/system/etc/security/cacerts", 0);
    char **next = (char **)calloc((size_t)argc + 4, sizeof(char *));
    if (!next) return 122;
    int out = 0;
    next[out++] = loader;
    next[out++] = "--inhibit-cache";
    next[out++] = target;
    for (int i = 1; i < argc; ++i) next[out++] = argv[i];
    next[out] = NULL;
    execv(loader, next);
    return 127;
}
