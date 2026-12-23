// Qt 5.6 passes a wl_display to eglGetDisplay. ANGLE also needs the native window system.
#define _GNU_SOURCE
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <EGL/eglext_angle.h>
#include <GLES2/gl2.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

static EGLNativeDisplayType g_cached_wl_display = (EGLNativeDisplayType)0;

EGLDisplay eglGetDisplay(EGLNativeDisplayType display) {
    if (display) {
        g_cached_wl_display = display;
    } else if (g_cached_wl_display) {
        display = g_cached_wl_display;
    }
    const EGLAttrib attrs[] = { EGL_PLATFORM_ANGLE_TYPE_ANGLE, EGL_PLATFORM_ANGLE_TYPE_VULKAN_ANGLE,
        EGL_PLATFORM_ANGLE_NATIVE_PLATFORM_TYPE_ANGLE, EGL_PLATFORM_WAYLAND_KHR, EGL_NONE };
    return eglGetPlatformDisplay(EGL_PLATFORM_ANGLE_ANGLE, (void *)display, attrs);
}

// QtWaylandClient already throttles commits via wl_surface_frame; avoid a second FIFO wait inside ANGLE.
EGLBoolean eglSwapInterval(EGLDisplay d, EGLint interval) {
    static _Thread_local EGLBoolean (*setInterval)(EGLDisplay, EGLint);
    (void)interval;
    if (!setInterval) setInterval = (EGLBoolean (*)(EGLDisplay, EGLint))eglGetProcAddress("eglSwapInterval");
    return setInterval ? setInterval(d, 0) : EGL_TRUE;
}

static long long now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000000LL + ts.tv_nsec / 1000LL;
}

static void sleep_us(long long us) {
    if (us <= 0) return;
    struct timespec ts;
    ts.tv_sec = us / 1000000LL;
    ts.tv_nsec = (us % 1000000LL) * 1000LL;
    nanosleep(&ts, NULL);
}

EGLBoolean eglSwapBuffers(EGLDisplay d, EGLSurface s) {
    static _Thread_local PFNEGLSWAPBUFFERSPROC swap;
    static _Thread_local int (*consume_direct_skip)(void);
    static _Thread_local int checked_direct;
    static _Thread_local int reported, init_pace;
    static _Thread_local long long clamp_us, next_deadline;
    if (!checked_direct) {
        checked_direct = 1;
        consume_direct_skip = (int (*)(void))dlsym(RTLD_DEFAULT, "sfos_direct_consume_skip_swap");
    }
    if (consume_direct_skip && consume_direct_skip()) {
        return EGL_TRUE;
    }
    if (!swap) swap = (PFNEGLSWAPBUFFERSPROC)eglGetProcAddress("eglSwapBuffers");
    if (!init_pace) {
        init_pace = 1;
        const char *ref = getenv("SFOS_REFRESH_MHZ");
        long long mhz = ref ? atoll(ref) : 120000LL;
        if (mhz < 60000LL) mhz = 120000LL;
        if (mhz > 144000LL) mhz = 144000LL;
        // Let wl_surface_frame + Android Choreographer own exact 120/144 Hz VSync pacing;
        // clamp runaway clients slightly above display refresh (~128 Hz at 120 Hz) with
        // 200 us sleep-slack margin so Android timer jitter never causes 120 -> 60 FPS misses
        // while avoiding 160+ FPS wasted GPU power on flagship SoCs.
        long long target_us = 1000000000LL / mhz;
        clamp_us = target_us > 2000 ? (target_us - 500) : target_us;
    }
    if (!swap || !swap(d, s)) return EGL_FALSE;
    if (!reported && getenv("SFOS_DEVICE_TESTS")) {
        const GLubyte *renderer = glGetString(GL_RENDERER);
        if (renderer) {
            fprintf(stderr, "SFOS_GPU_SWAP pid=%ld renderer=%s\n", (long)getpid(), renderer);
            reported = 1;
        }
    }
    if (clamp_us > 0) {
        long long t1 = now_us();
        if (!next_deadline || t1 - next_deadline > clamp_us * 2) {
            next_deadline = t1 + clamp_us;
        } else {
            long long rem = next_deadline - t1;
            if (rem > 400) sleep_us(rem - 200);
            long long after = now_us();
            next_deadline += clamp_us;
            if (next_deadline < after) next_deadline = after + clamp_us;
        }
    }
    return EGL_TRUE;
}
