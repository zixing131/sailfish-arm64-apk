#include <stdint.h>
#include <stdio.h>
#include <string.h>

/*
 * Safe libhybris-common.so.1 replacement for the Android native Sailfish sandbox.
 *
 * Sailfish's stock libhybris-common.so.1 calls exit(1) inside android_dlopen() when
 * /usr/lib64/libhybris/linker/ is absent. Apps that bundle Sailfish droidmedia's
 * hybris.c wrapper (e.g. silisili-native, hongguo-native) call:
 *   dlopen("libhybris-common.so.1") -> android_dlopen("libdroidmedia.so") -> android_dlsym(...)
 * and call abort() if android_dlopen() or android_dlsym() returns NULL.
 *
 * Returning a sentinel handle for libdroidmedia.so and a no-op 0/false/NULL stub from
 * android_dlsym() causes _droid_media_init() and droid_media_codec_*() to fail cleanly
 * so apps fall back to their built-in libmpv/FFmpeg software video pipeline without crashing.
 */

static int g_droidmedia_sentinel = 1;

static uintptr_t sfos_droidmedia_noop(void) {
    return 0;
}

static int is_droidmedia_lib(const char *filename) {
    return filename && strstr(filename, "libdroidmedia") != NULL;
}

void *android_dlopen(const char *filename, int flag) {
    (void)flag;
    if (is_droidmedia_lib(filename)) {
        static int logged = 0;
        if (!logged) {
            logged = 1;
            fprintf(stderr, "SFOS_HYBRIS_STUB=droidmedia-unavailable (%s)\n", filename);
        }
        return &g_droidmedia_sentinel;
    }
    return NULL;
}

void *_android_dlopen(const char *filename, int flag) {
    return android_dlopen(filename, flag);
}

void *hybris_dlopen(const char *filename, int flag) {
    return android_dlopen(filename, flag);
}

void *android_dlopen_ext(const char *filename, int flag, const void *extinfo) {
    (void)extinfo;
    return android_dlopen(filename, flag);
}

void *_android_dlopen_ext(const char *filename, int flag, const void *extinfo) {
    return android_dlopen_ext(filename, flag, extinfo);
}

void *hybris_dlopen_ext(const char *filename, int flag, const void *extinfo) {
    return android_dlopen_ext(filename, flag, extinfo);
}

void *android_dlsym(void *handle, const char *symbol) {
    if (handle == &g_droidmedia_sentinel && symbol && symbol[0]) {
        return (void *)&sfos_droidmedia_noop;
    }
    return NULL;
}

void *_android_dlsym(void *handle, const char *symbol) {
    return android_dlsym(handle, symbol);
}

void *hybris_dlsym(void *handle, const char *symbol) {
    return android_dlsym(handle, symbol);
}

void *android_dlvsym(void *handle, const char *symbol, const char *version) {
    (void)version;
    return android_dlsym(handle, symbol);
}

void *_android_dlvsym(void *handle, const char *symbol, const char *version) {
    return android_dlvsym(handle, symbol, version);
}

void *hybris_dlvsym(void *handle, const char *symbol, const char *version) {
    return android_dlvsym(handle, symbol, version);
}

int android_dlclose(void *handle) {
    (void)handle;
    return 0;
}

int _android_dlclose(void *handle) {
    return android_dlclose(handle);
}

int hybris_dlclose(void *handle) {
    return android_dlclose(handle);
}

const char *android_dlerror(void) {
    return "libhybris unavailable in Android native sandbox";
}

const char *_android_dlerror(void) {
    return android_dlerror();
}

const char *hybris_dlerror(void) {
    return android_dlerror();
}

int android_dladdr(const void *addr, void *info) {
    (void)addr;
    (void)info;
    return 0;
}

int _android_dladdr(const void *addr, void *info) {
    return android_dladdr(addr, info);
}

int hybris_dladdr(const void *addr, void *info) {
    return android_dladdr(addr, info);
}

int android_get_application_target_sdk_version(void) {
    return 28;
}

int _android_get_application_target_sdk_version(void) {
    return 28;
}

int hybris_get_application_target_sdk_version(void) {
    return 28;
}

void android_set_application_target_sdk_version(int target) {
    (void)target;
}

void _android_set_application_target_sdk_version(int target) {
    (void)target;
}

void hybris_set_application_target_sdk_version(int target) {
    (void)target;
}
